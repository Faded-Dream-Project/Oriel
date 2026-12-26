/* test_comp — Oriel compositor unit tests (v0.4).
 *
 * A real libwayland-client connects to the compositor through a
 * socketpair (no filesystem socket needed), performs the registry
 * dance, creates an xdg toplevel with a wl_shm buffer, and the test
 * asserts the session model sees the window exactly like X11 E2E
 * does: managed surface, layout tiling, focus, close.
 *
 * Everything runs in-process on one oriel_loop: the compositor's
 * bridge pumps libwayland's event loop from the oriel loop, so the
 * client needs its own manual dispatch steps.
 */
#define _GNU_SOURCE
#include "oriel/compositor.h"
#include "oriel/session.h"
#include "oriel/event.h"
#include "oriel/render.h"
#include "oriel/log.h"
#include "oriel/util.h"

#include <dlfcn.h>
#include <wayland-client.h>
#include "xdg_shell_protocol.h"    /* Oriel's checked-in client bindings */

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "wm/session_priv.h"       /* oriel_surface internals (test-only) */
#include "backend/wayland/server_int.h"  /* comp_display() (test-only) */

/* ---- tiny test framework (same shape as the other suites) ------------------ */

static int n_checks, n_fail;

#define CHECK(cond) do { \
    n_checks++; \
    if (!(cond)) { \
        n_fail++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

/* Forward declarations: the listeners are defined below their first
 * use inside the registry callback. */
static const struct wl_registry_listener client_registry_listener;
static const struct wl_seat_listener client_seat_listener;
static const struct xdg_wm_base_listener client_wm_base_listener;
static const struct wl_keyboard_listener client_kb_listener;

/* ---- client connection -------------------------------------------------------- */

/* The compositor's display socket is a unix socket under
 * XDG_RUNTIME_DIR; libwayland resolves the name.  Tests connect the
 * raw client through the filesystem path the normal way. */

/* The test client state. */
static struct {
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct xdg_wm_base *wm_base;
    struct wl_output *output;
    struct wl_subcompositor *subcompositor;
    struct wl_surface *surface;
    struct xdg_surface *xdg_surface;
    struct xdg_toplevel *toplevel;
    int32_t configured_w, configured_h;
    bool configured;
    int configure_count;
    uint32_t cfg_states[16];
    int cfg_nstates;
    bool closed;
    bool keymap_received;
    bool seat_caps;
    uint32_t keymap_fmt;
    int keymap_fd;
    uint32_t keymap_size;
    /* frame callback tracking */
    int frame_done_count;
    /* touch tracking (surface-local coordinate tests) */
    bool touch_down;
    int touch_x, touch_y;
    int touch_id;
    /* keyboard enter/leave/key tracking (focus tests) */
    bool kb_entered;
    bool kb_left;
    uint32_t kb_enter_surface;
    int kb_key;            /* last keycode, -1 = none */
    bool kb_key_down;
    /* pointer tracking (scroll/button e2e) */
    int ptr_axis;          /* WL_POINTER_AXIS_* of the last axis event */
    int ptr_axis_value;    /* wl_fixed value, for 15/notch scaling */
    int ptr_button;        /* evdev button code of the last button event */
    bool ptr_button_down;
    /* touch tracking: sequence of down/motion/up (the scalars above
     * keep the LAST event for the surface-local coordinate tests) */
    int      tseq_n;
    int      tseq[8];          /* 0=down 1=motion 2=up */
    int32_t  tseq_slot[8];
    int32_t  tseq_x[8], tseq_y[8];
} cl;

/* ---- client-side listeners ---------------------------------------------------- */

static void client_ptr_enter(void *data, struct wl_pointer *p,
                              uint32_t serial, struct wl_surface *s,
                              wl_fixed_t x, wl_fixed_t y)
{
    ORIEL_UNUSED(data); ORIEL_UNUSED(p); ORIEL_UNUSED(serial);
    ORIEL_UNUSED(s); ORIEL_UNUSED(x); ORIEL_UNUSED(y);
}
static void client_ptr_leave(void *data, struct wl_pointer *p,
                             uint32_t serial, struct wl_surface *s)
{
    ORIEL_UNUSED(data); ORIEL_UNUSED(p); ORIEL_UNUSED(serial);
    ORIEL_UNUSED(s);
}
static void client_ptr_motion(void *data, struct wl_pointer *p,
                              uint32_t t, wl_fixed_t x, wl_fixed_t y)
{
    ORIEL_UNUSED(data); ORIEL_UNUSED(p); ORIEL_UNUSED(t);
    ORIEL_UNUSED(x); ORIEL_UNUSED(y);
}
static void client_ptr_button(void *data, struct wl_pointer *p,
                              uint32_t serial, uint32_t t, uint32_t button,
                              uint32_t state)
{
    ORIEL_UNUSED(data); ORIEL_UNUSED(p); ORIEL_UNUSED(serial); ORIEL_UNUSED(t);
    cl.ptr_button = (int)button;
    cl.ptr_button_down = state == WL_POINTER_BUTTON_STATE_PRESSED;
}
static void client_ptr_axis(void *data, struct wl_pointer *p,
                            uint32_t t, uint32_t axis, wl_fixed_t value)
{
    ORIEL_UNUSED(data); ORIEL_UNUSED(p); ORIEL_UNUSED(t);
    cl.ptr_axis = (int)axis;
    cl.ptr_axis_value = (int)wl_fixed_to_int(value);
}
static void client_ptr_frame(void *data, struct wl_pointer *p)
{
    ORIEL_UNUSED(data); ORIEL_UNUSED(p);
}
static const struct wl_pointer_listener client_ptr_listener = {
    .enter = client_ptr_enter,
    .leave = client_ptr_leave,
    .motion = client_ptr_motion,
    .button = client_ptr_button,
    .axis = client_ptr_axis,
    .frame = client_ptr_frame,
};

static void client_registry_global(void *data, struct wl_registry *r,
                                    uint32_t name, const char *iface,
                                    uint32_t version)
{
    ORIEL_UNUSED(data); ORIEL_UNUSED(name); ORIEL_UNUSED(version);
    if (strcmp(iface, "wl_compositor") == 0)
        cl.compositor = wl_registry_bind(r, name, &wl_compositor_interface, 1);
    else if (strcmp(iface, "wl_shm") == 0)
        cl.shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (strcmp(iface, "wl_seat") == 0) {
        cl.seat = wl_registry_bind(r, name, &wl_seat_interface, 1);
        /* Capabilities are posted at bind time: the listener must be
         * in place before the events are dispatched. */
        wl_seat_add_listener(cl.seat, &client_seat_listener, NULL);
    }
    else if (strcmp(iface, "xdg_wm_base") == 0) {
        cl.wm_base = wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
        xdg_wm_base_add_listener(cl.wm_base, &client_wm_base_listener, NULL);
    }
    else if (strcmp(iface, "wl_subcompositor") == 0)
        cl.subcompositor = wl_registry_bind(r, name,
                                           &wl_subcompositor_interface, 1);
    else if (strcmp(iface, "wl_output") == 0)
        cl.output = wl_registry_bind(r, name, &wl_output_interface, 2);
}

static void client_registry_global_remove(void *data, struct wl_registry *r,
                                         uint32_t name)
{
    ORIEL_UNUSED(data); ORIEL_UNUSED(r); ORIEL_UNUSED(name);
}

static const struct wl_registry_listener client_registry_listener = {
    .global = client_registry_global,
    .global_remove = client_registry_global_remove,
};

static void client_xdg_ping(void *data, struct xdg_wm_base *b, uint32_t serial)
{
    ORIEL_UNUSED(data);
    xdg_wm_base_pong(b, serial);
}

static const struct xdg_wm_base_listener client_wm_base_listener = {
    .ping = client_xdg_ping,
};

static void client_xdg_configure(void *data, struct xdg_surface *s,
                                 uint32_t serial)
{
    ORIEL_UNUSED(data);
    xdg_surface_ack_configure(s, serial);
    cl.configured = true;
}

static const struct xdg_surface_listener client_xdg_surface_listener = {
    .configure = client_xdg_configure,
};

static void client_toplevel_configure(void *data, struct xdg_toplevel *t,
                                      int32_t w, int32_t h,
                                      struct wl_array *states)
{
    ORIEL_UNUSED(data); ORIEL_UNUSED(t);
    cl.configured_w = w;
    cl.configured_h = h;
    cl.configure_count++;
    cl.cfg_nstates = 0;
    if (states && states->data) {
        size_t n = states->size / sizeof(uint32_t);
        uint32_t *a = states->data;
        for (size_t i = 0; i < n && cl.cfg_nstates < 16; i++)
            cl.cfg_states[cl.cfg_nstates++] = a[i];
    }
}

static bool client_has_state(uint32_t state)
{
    for (int i = 0; i < cl.cfg_nstates; i++)
        if (cl.cfg_states[i] == state)
            return true;
    return false;
}

static void client_toplevel_close(void *data, struct xdg_toplevel *t)
{
    ORIEL_UNUSED(data); ORIEL_UNUSED(t);
    cl.closed = true;
}

static const struct xdg_toplevel_listener client_toplevel_listener = {
    .configure = client_toplevel_configure,
    .close = client_toplevel_close,
};

static void client_seat_caps(void *data, struct wl_seat *s,
                             uint32_t caps)
{
    ORIEL_UNUSED(data); ORIEL_UNUSED(s);
    cl.seat_caps = true;
    (void)caps;
}

static void client_seat_name(void *data, struct wl_seat *s, const char *name)
{
    ORIEL_UNUSED(data); ORIEL_UNUSED(s); ORIEL_UNUSED(name);
}

static const struct wl_seat_listener client_seat_listener = {
    .capabilities = client_seat_caps,
    .name = client_seat_name,
};

static void client_kb_keymap(void *data, struct wl_keyboard *kb,
                             uint32_t format, int32_t fd, uint32_t size)
{
    ORIEL_UNUSED(data); ORIEL_UNUSED(kb);
    cl.keymap_received = true;
    cl.keymap_fmt = format;
    if (cl.keymap_fd >= 0)
        close(cl.keymap_fd);   /* the previous comp's keymap: ours now */
    cl.keymap_fd = fd;
    cl.keymap_size = size;
}

static void client_kb_enter(void *data, struct wl_keyboard *kb,
                            uint32_t serial, struct wl_surface *surface,
                            struct wl_array *keys)
{
    ORIEL_UNUSED(data); ORIEL_UNUSED(kb); ORIEL_UNUSED(serial);
    ORIEL_UNUSED(keys);
    cl.kb_entered = true;
    cl.kb_enter_surface = surface ? wl_proxy_get_id((struct wl_proxy *)surface) : 0;
}

static void client_kb_leave(void *data, struct wl_keyboard *kb,
                            uint32_t serial, struct wl_surface *surface)
{
    ORIEL_UNUSED(data); ORIEL_UNUSED(kb); ORIEL_UNUSED(serial);
    ORIEL_UNUSED(surface);
    cl.kb_left = true;
    cl.kb_entered = false;
}

static void client_kb_key(void *data, struct wl_keyboard *kb,
                          uint32_t serial, uint32_t time, uint32_t key,
                          uint32_t state)
{
    ORIEL_UNUSED(data); ORIEL_UNUSED(kb); ORIEL_UNUSED(serial);
    ORIEL_UNUSED(time);
    cl.kb_key = (int)key;
    cl.kb_key_down = state == WL_KEYBOARD_KEY_STATE_PRESSED;
}

static void client_kb_mods(void *data, struct wl_keyboard *kb,
                           uint32_t serial, uint32_t depressed,
                           uint32_t latched, uint32_t locked, uint32_t group)
{
    ORIEL_UNUSED(data); ORIEL_UNUSED(kb); ORIEL_UNUSED(serial);
    ORIEL_UNUSED(depressed); ORIEL_UNUSED(latched);
    ORIEL_UNUSED(locked); ORIEL_UNUSED(group);
}

static const struct wl_keyboard_listener client_kb_listener = {
    .keymap = client_kb_keymap,
    .enter = client_kb_enter,
    .leave = client_kb_leave,
    .key = client_kb_key,
    .modifiers = client_kb_mods,
    .repeat_info = NULL,
};

/* ---- helpers ---------------------------------------------------------------- */

/* One non-blocking exchange pass: pump the server (processes client
 * requests, flushes replies), then the client (send requests, read and
 * dispatch whatever replies arrived).  Both ends live in this process,
 * so nothing may block on the other's progress. */
static void pump_once(oriel_comp *comp)
{
    oriel_loop_poll_once(oriel_comp_loop(comp));   /* server pass */
    wl_display_flush_clients(comp_display(comp)); /* server: send events */
    wl_display_flush(cl.display);                 /* client: send requests */

    if (wl_display_prepare_read(cl.display) != 0) {
        wl_display_dispatch_pending(cl.display);  /* queued events */
        return;
    }
    struct pollfd pfd = {
        .fd = wl_display_get_fd(cl.display),
        .events = POLLIN,
    };
    if (poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLIN))
        wl_display_read_events(cl.display);
    else
        wl_display_cancel_read(cl.display);
    wl_display_dispatch_pending(cl.display);
}

/* Pump until 'cond' is true (NULL: fixed count).  Returns final state. */
static bool pump_until(oriel_comp *comp, bool *cond, int max_iters)
{
    for (int i = 0; i < max_iters; i++) {
        if (cond && *cond)
            return true;
        pump_once(comp);
    }
    return cond ? *cond : false;
}

/* ---- tests -------------------------------------------------------------------- */

static void test_globals(void)
{
    oriel_comp_config cfg = {0};
    cfg.mode = ORIEL_COMP_MODE_HEADLESS;
    cfg.width = 320;
    cfg.height = 240;
    cfg.socket_name = "oriel-test";
    oriel_comp *comp = oriel_comp_new(&cfg);
    CHECK(comp != NULL);
    if (!comp) return;

    CHECK(oriel_comp_socket(comp) != NULL);
    CHECK(strcmp(oriel_comp_socket(comp), "oriel-test") == 0);
    oriel_session *s = oriel_comp_session(comp);
    CHECK(s != NULL);
    CHECK(oriel_session_output_count(s) == 1);

    /* Connect a real client.  libwayland resolves the name under
     * XDG_RUNTIME_DIR itself. */
    cl.display = wl_display_connect(oriel_comp_socket(comp));
    CHECK(cl.display != NULL);
    if (!cl.display) { oriel_comp_destroy(comp); return; }

    cl.registry = wl_display_get_registry(cl.display);
    wl_registry_add_listener(cl.registry, &client_registry_listener, NULL);
    pump_until(comp, NULL, 20);

    CHECK(cl.compositor != NULL);
    CHECK(cl.shm != NULL);
    CHECK(cl.seat != NULL);
    CHECK(cl.wm_base != NULL);
    CHECK(cl.output != NULL);
    CHECK(oriel_comp_client_count(comp) == 1);

    /* Seat listener is installed at bind time (registry callback).
     * The keyboard resource arrives now: bind + keymap event. */
    struct wl_keyboard *kb = wl_seat_get_keyboard(cl.seat);
    wl_keyboard_add_listener(kb, &client_kb_listener, NULL);
    struct wl_pointer *ptr = wl_seat_get_pointer(cl.seat);
    if (ptr)
        wl_pointer_add_listener(ptr, &client_ptr_listener, NULL);
    pump_until(comp, NULL, 20);

    CHECK(cl.seat_caps);
    CHECK(cl.keymap_received);
    CHECK(cl.keymap_fd >= 0);
    CHECK(cl.keymap_size > 0);
    CHECK(cl.keymap_size < 32768);

    /* Keymap contents are a real xkb keymap string. */
    char *km = malloc(cl.keymap_size + 1);
    lseek(cl.keymap_fd, 0, SEEK_SET);
    ssize_t rd = read(cl.keymap_fd, km, cl.keymap_size);
    CHECK(rd == (ssize_t)cl.keymap_size);
    km[rd > 0 ? rd : 0] = '\0';
    CHECK(strncmp(km, "xkb_keymap", 10) == 0);
    free(km);
    close(cl.keymap_fd);

    wl_display_disconnect(cl.display);
    if (cl.keymap_fd >= 0) close(cl.keymap_fd);
    memset(&cl, 0, sizeof(cl));
    cl.keymap_fd = -1;
    oriel_comp_destroy(comp);
}

/* WM-side handler used by the request tests: grant every request so
 * the client's wire-visible answer (configure, close, drag) is what is
 * under test. */
static bool state_wm_handler(oriel_session *s, const oriel_event *ev,
                             void *ud)
{
    ORIEL_UNUSED(ud);
    if (ev->type != ORIEL_EV_SURFACE_REQUEST)
        return false;
    oriel_surface *sf = oriel_session_find_surface(s, ev->surface);
    if (!sf)
        return false;
    const oriel_request *rq = &ev->u.request;
    switch (rq->kind) {
    case ORIEL_REQUEST_FULLSCREEN:
        oriel_surface_set_fullscreen(sf, NULL, rq->action);
        break;
    case ORIEL_REQUEST_MAXIMIZE:
        oriel_surface_set_maximized(sf, rq->action);
        break;
    case ORIEL_REQUEST_MINIMIZE:
        oriel_surface_set_minimized(sf, true);
        break;
    case ORIEL_REQUEST_ACTIVATE:
        oriel_surface_set_minimized(sf, false);
        oriel_session_focus_surface(s, sf);
        break;
    case ORIEL_REQUEST_CLOSE:
        oriel_surface_close(s, sf);
        break;
    case ORIEL_REQUEST_MOVE:
        oriel_surface_begin_move(sf, rq->serial);
        break;
    case ORIEL_REQUEST_RESIZE:
        oriel_surface_begin_resize(sf, rq->serial, rq->edges);
        break;
    default:
        break;
    }
    return true;
}

/* xdg-shell fullscreen/maximize: a granted request must produce a
 * configure carrying the state and the output-sized geometry; a
 * granted unset must configure the previous geometry back and drop
 * the state.  The client attaches a buffer of each configured size so
 * composition proves the real window covers the screen / shrinks back. */
static void test_toplevel_state_requests(void)
{
    const uint32_t SMALL = 0xff11aa44;
    const uint32_t FULL  = 0xff2255cc;
    unlink("/tmp/oriel-test-state");
    oriel_comp_config cfg = {0};
    cfg.mode = ORIEL_COMP_MODE_HEADLESS;
    cfg.width = 800;
    cfg.height = 600;
    cfg.socket_name = "oriel-test-state";
    oriel_comp *comp = oriel_comp_new(&cfg);
    if (!comp) { CHECK(false); return; }
    oriel_session *s = oriel_comp_session(comp);

    cl.display = wl_display_connect(oriel_comp_socket(comp));
    if (!cl.display) { CHECK(false); oriel_comp_destroy(comp); return; }
    cl.registry = wl_display_get_registry(cl.display);
    wl_registry_add_listener(cl.registry, &client_registry_listener, NULL);
    pump_until(comp, NULL, 20);

    cl.surface = wl_compositor_create_surface(cl.compositor);
    cl.xdg_surface = xdg_wm_base_get_xdg_surface(cl.wm_base, cl.surface);
    cl.toplevel = xdg_surface_get_toplevel(cl.xdg_surface);
    xdg_toplevel_add_listener(cl.toplevel, &client_toplevel_listener, NULL);
    xdg_surface_add_listener(cl.xdg_surface, &client_xdg_surface_listener,
                             NULL);
    xdg_toplevel_set_title(cl.toplevel, "state test");
    xdg_toplevel_set_app_id(cl.toplevel, "org.oriel.state");
    wl_surface_commit(cl.surface);
    pump_until(comp, &cl.configured, 200);
    CHECK(cl.configured);

    /* Map with a 100x80 buffer. */
    char mtmpl[] = "/tmp/oriel-state-map-XXXXXX";
    int mfd = mkstemp(mtmpl);
    unlink(mtmpl);
    CHECK(ftruncate(mfd, 100 * 80 * 4) == 0);
    struct wl_shm_pool *mpool =
        wl_shm_create_pool(cl.shm, mfd, 100 * 80 * 4);
    struct wl_buffer *mbuf =
        wl_shm_pool_create_buffer(mpool, 0, 100, 80, 100 * 4,
                                  WL_SHM_FORMAT_XRGB8888);
    wl_surface_attach(cl.surface, mbuf, 0, 0);
    wl_surface_commit(cl.surface);
    pump_until(comp, NULL, 20);
    CHECK(oriel_session_surface_count(s) == 1);
    oriel_surface *sf = oriel_session_first_surface(s);
    CHECK(sf != NULL);
    if (!sf) {
        wl_buffer_destroy(mbuf);
        wl_shm_pool_destroy(mpool);
        close(mfd);
        wl_display_disconnect(cl.display);
        if (cl.keymap_fd >= 0) close(cl.keymap_fd);
        memset(&cl, 0, sizeof(cl));
        cl.keymap_fd = -1;
        oriel_comp_destroy(comp);
        return;
    }

    oriel_session_add_listener(s, state_wm_handler, NULL);

    /* A floating 320x240 window at (40,30) gives fullscreen/maximize a
     * different "previous" geometry to change from and restore to. */
    sf->info.floating = true;
    oriel_surface_set_geometry(s, sf, 40, 30, 320, 240);
    oriel_session_commit(s);
    int prev = cl.configure_count;
    for (int i = 0; i < 200; i++) {
        pump_once(comp);
        if (cl.configure_count > prev &&
            cl.configured_w == 320 && cl.configured_h == 240)
            break;
    }
    CHECK(cl.configured_w == 320 && cl.configured_h == 240);

    /* Small buffer 320x240 (floating geometry) and full buffer 800x600. */
    char stmpl[] = "/tmp/oriel-state-small-XXXXXX";
    int sfd = mkstemp(stmpl);
    unlink(stmpl);
    size_t ssz = (size_t)320 * 240 * 4;
    CHECK(ftruncate(sfd, (off_t)ssz) == 0);
    uint32_t *spx = mmap(NULL, ssz, PROT_READ | PROT_WRITE, MAP_SHARED,
                         sfd, 0);
    for (size_t i = 0; i < (size_t)320 * 240; i++) spx[i] = SMALL;
    struct wl_shm_pool *spool = wl_shm_create_pool(cl.shm, sfd, (int32_t)ssz);
    struct wl_buffer *sbuf =
        wl_shm_pool_create_buffer(spool, 0, 320, 240, 320 * 4,
                                  WL_SHM_FORMAT_XRGB8888);

    char ftmpl[] = "/tmp/oriel-state-full-XXXXXX";
    int ffd = mkstemp(ftmpl);
    unlink(ftmpl);
    size_t fsz = (size_t)800 * 600 * 4;
    CHECK(ftruncate(ffd, (off_t)fsz) == 0);
    uint32_t *fpx = mmap(NULL, fsz, PROT_READ | PROT_WRITE, MAP_SHARED,
                         ffd, 0);
    for (size_t i = 0; i < (size_t)800 * 600; i++) fpx[i] = FULL;
    struct wl_shm_pool *fpool = wl_shm_create_pool(cl.shm, ffd, (int32_t)fsz);
    struct wl_buffer *fbuf =
        wl_shm_pool_create_buffer(fpool, 0, 800, 600, 800 * 4,
                                  WL_SHM_FORMAT_XRGB8888);

    /* Commit the small buffer at the floating geometry. */
    wl_surface_attach(cl.surface, sbuf, 0, 0);
    wl_surface_commit(cl.surface);
    pump_until(comp, NULL, 20);
    oriel_comp_frame(comp);
    oriel_pixel_buffer *fb = oriel_comp_framebuffer(comp);
    CHECK(fb != NULL);
    uint32_t px_inside = *(uint32_t *)(fb->pixels +
        (size_t)(40 * fb->stride + 50 * 4));
    uint32_t px_corner = *(uint32_t *)(fb->pixels +
        (size_t)(590 * fb->stride + 790 * 4));
    CHECK(px_inside == SMALL);
    CHECK(px_corner == 0xff202020);

    /* Fullscreen request -> configure 800x600 + FULLSCREEN state. */
    prev = cl.configure_count;
    xdg_toplevel_set_fullscreen(cl.toplevel, NULL);
    wl_display_flush(cl.display);
    bool got = false;
    for (int i = 0; i < 300; i++) {
        pump_once(comp);
        if (cl.configure_count > prev &&
            cl.configured_w == 800 && cl.configured_h == 600 &&
            client_has_state(XDG_TOPLEVEL_STATE_FULLSCREEN)) {
            got = true;
            break;
        }
    }
    CHECK(got);
    CHECK(!client_has_state(XDG_TOPLEVEL_STATE_MAXIMIZED));

    /* Attach the 800x600 buffer the configure asked for: the window
     * must now cover the whole output. */
    wl_surface_attach(cl.surface, fbuf, 0, 0);
    wl_surface_commit(cl.surface);
    pump_until(comp, NULL, 20);
    oriel_comp_frame(comp);
    px_corner = *(uint32_t *)(fb->pixels +
        (size_t)(590 * fb->stride + 790 * 4));
    CHECK(px_corner == FULL);

    /* Unset fullscreen -> configure 320x240, state gone, old geometry
     * and old buffer size restored. */
    prev = cl.configure_count;
    xdg_toplevel_unset_fullscreen(cl.toplevel);
    wl_display_flush(cl.display);
    got = false;
    for (int i = 0; i < 300; i++) {
        pump_once(comp);
        if (cl.configure_count > prev &&
            cl.configured_w == 320 && cl.configured_h == 240 &&
            !client_has_state(XDG_TOPLEVEL_STATE_FULLSCREEN)) {
            got = true;
            break;
        }
    }
    CHECK(got);
    wl_surface_attach(cl.surface, sbuf, 0, 0);
    wl_surface_commit(cl.surface);
    pump_until(comp, NULL, 20);
    oriel_comp_frame(comp);
    px_inside = *(uint32_t *)(fb->pixels +
        (size_t)(40 * fb->stride + 50 * 4));
    px_corner = *(uint32_t *)(fb->pixels +
        (size_t)(590 * fb->stride + 790 * 4));
    CHECK(px_inside == SMALL);
    CHECK(px_corner == 0xff202020);

    /* Maximize request -> configure 800x600 + MAXIMIZED. */
    prev = cl.configure_count;
    xdg_toplevel_set_maximized(cl.toplevel);
    wl_display_flush(cl.display);
    got = false;
    for (int i = 0; i < 300; i++) {
        pump_once(comp);
        if (cl.configure_count > prev &&
            cl.configured_w == 800 && cl.configured_h == 600 &&
            client_has_state(XDG_TOPLEVEL_STATE_MAXIMIZED)) {
            got = true;
            break;
        }
    }
    CHECK(got);
    CHECK(!client_has_state(XDG_TOPLEVEL_STATE_FULLSCREEN));
    wl_surface_attach(cl.surface, fbuf, 0, 0);
    wl_surface_commit(cl.surface);
    pump_until(comp, NULL, 20);
    oriel_comp_frame(comp);
    px_corner = *(uint32_t *)(fb->pixels +
        (size_t)(590 * fb->stride + 790 * 4));
    CHECK(px_corner == FULL);

    /* Unset maximize -> configure 320x240, MAXIMIZED gone, old
     * geometry restored. */
    prev = cl.configure_count;
    xdg_toplevel_unset_maximized(cl.toplevel);
    wl_display_flush(cl.display);
    got = false;
    for (int i = 0; i < 300; i++) {
        pump_once(comp);
        if (cl.configure_count > prev &&
            cl.configured_w == 320 && cl.configured_h == 240 &&
            !client_has_state(XDG_TOPLEVEL_STATE_MAXIMIZED)) {
            got = true;
            break;
        }
    }
    CHECK(got);
    wl_surface_attach(cl.surface, sbuf, 0, 0);
    wl_surface_commit(cl.surface);
    pump_until(comp, NULL, 20);
    oriel_comp_frame(comp);
    px_inside = *(uint32_t *)(fb->pixels +
        (size_t)(40 * fb->stride + 50 * 4));
    px_corner = *(uint32_t *)(fb->pixels +
        (size_t)(590 * fb->stride + 790 * 4));
    CHECK(px_inside == SMALL);
    CHECK(px_corner == 0xff202020);

    wl_buffer_destroy(sbuf);
    wl_shm_pool_destroy(spool);
    munmap(spx, ssz);
    close(sfd);
    wl_buffer_destroy(fbuf);
    wl_shm_pool_destroy(fpool);
    munmap(fpx, fsz);
    close(ffd);
    wl_buffer_destroy(mbuf);
    wl_shm_pool_destroy(mpool);
    close(mfd);
    wl_display_disconnect(cl.display);
    if (cl.keymap_fd >= 0) close(cl.keymap_fd);
    memset(&cl, 0, sizeof(cl));
    cl.keymap_fd = -1;
    oriel_comp_destroy(comp);
}

static void test_xdg_toplevel(void)
{
    oriel_comp_config cfg = {0};
    cfg.mode = ORIEL_COMP_MODE_HEADLESS;
    cfg.width = 800;
    cfg.height = 600;
    cfg.socket_name = "oriel-test-xdg";
    oriel_comp *comp = oriel_comp_new(&cfg);
    if (!comp) { CHECK(false); return; }
    oriel_session *s = oriel_comp_session(comp);

    /* libwayland resolves the name under XDG_RUNTIME_DIR itself. */
    cl.display = wl_display_connect(oriel_comp_socket(comp));
    if (!cl.display) { CHECK(false); oriel_comp_destroy(comp); return; }

    cl.registry = wl_display_get_registry(cl.display);
    wl_registry_add_listener(cl.registry, &client_registry_listener, NULL);
    pump_until(comp, NULL, 20);
    /* wm_base listener is installed at bind time (registry callback). */

    /* xdg toplevel with a real shm buffer. */
    cl.surface = wl_compositor_create_surface(cl.compositor);
    cl.xdg_surface = xdg_wm_base_get_xdg_surface(cl.wm_base, cl.surface);
    cl.toplevel = xdg_surface_get_toplevel(cl.xdg_surface);
    xdg_toplevel_add_listener(cl.toplevel, &client_toplevel_listener, NULL);
    xdg_surface_add_listener(cl.xdg_surface, &client_xdg_surface_listener, NULL);
    xdg_toplevel_set_title(cl.toplevel, "test window");
    xdg_toplevel_set_app_id(cl.toplevel, "org.oriel.test");
    wl_surface_commit(cl.surface);

    pump_until(comp, &cl.configured, 200);
    CHECK(cl.configured);
    /* The first configure is (0,0): no layout decision yet, the client
     * picks its own size (spec-legal).  Real sizes follow the map. */

    /* Attach a buffer: the session must manage the window. */
    const int W = 100, H = 80;
    int stride = W * 4;
    int64_t sz = stride * H;
    char tmpl[] = "/tmp/oriel-shm-XXXXXX";
    int fd = mkstemp(tmpl);
    CHECK(ftruncate(fd, sz) == 0);
    struct wl_shm_pool *pool =
        wl_shm_create_pool(cl.shm, fd, (int32_t)sz);
    struct wl_buffer *buf =
        wl_shm_pool_create_buffer(pool, 0, W, H, stride,
                                  WL_SHM_FORMAT_ARGB8888);
    wl_surface_attach(cl.surface, buf, 0, 0);
    wl_surface_commit(cl.surface);
    unlink(tmpl);

    /* After the map commit, the layout has tiled it: the follow-up
     * configure carries the real tiled geometry. */
    pump_until(comp, NULL, 20);
    CHECK(oriel_session_surface_count(s) == 1);
    oriel_surface *sf = oriel_session_first_surface(s);
    CHECK(sf != NULL);
    const oriel_surface_info *info = oriel_surface_get_info(sf);
    CHECK(info != NULL);
    CHECK(strcmp(info->title, "test window") == 0);
    CHECK(strcmp(info->appid, "org.oriel.test") == 0);
    CHECK(sf->visible);

    /* Client introspection. */
    CHECK(oriel_comp_client_count(comp) == 1);
    oriel_comp_client *cc = oriel_comp_first_client(comp);
    CHECK(cc != NULL);
    CHECK(strcmp(oriel_comp_client_appid(cc), "org.oriel.test") == 0);

    /* Composition: the client's pixels must appear in the framebuffer. */
    oriel_comp_frame(comp);
    oriel_pixel_buffer *fb = oriel_comp_framebuffer(comp);
    CHECK(fb != NULL);
    /* We drew no content (zero pixels) — assert the frame ran and the
     * buffer got blitted at the layout position. */
    uint32_t px = *(uint32_t *)(fb->pixels +
        (size_t)(info->y * fb->stride + info->x * 4));
    CHECK(px == 0x00000000);   /* zeroed shm blitted byte-for-byte */

    /* Close via the compositor: client sees toplevel.close. */
    oriel_surface_close(s, sf);
    pump_until(comp, NULL, 20);
    pump_until(comp, &cl.closed, 200);
    CHECK(cl.closed);

    wl_shm_pool_destroy(pool);
    wl_buffer_destroy(buf);
    close(fd);
    wl_display_disconnect(cl.display);
    if (cl.keymap_fd >= 0) close(cl.keymap_fd);
    memset(&cl, 0, sizeof(cl));
    cl.keymap_fd = -1;
    oriel_comp_destroy(comp);
}

/* Subsurfaces: a toplevel parent plus a child at a set position, with
 * sync-mode commit semantics (child updates wait for the parent's
 * commit) verified through composed framebuffer pixels. */
static void test_subsurface(void)
{
    oriel_comp_config cfg = {0};
    cfg.mode = ORIEL_COMP_MODE_HEADLESS;
    cfg.width = 400;
    cfg.height = 300;
    cfg.socket_name = "oriel-test-sub";
    oriel_comp *comp = oriel_comp_new(&cfg);
    if (!comp) { CHECK(false); return; }
    oriel_session *s = oriel_comp_session(comp);

    cl.display = wl_display_connect(oriel_comp_socket(comp));
    if (!cl.display) { CHECK(false); oriel_comp_destroy(comp); return; }

    cl.registry = wl_display_get_registry(cl.display);
    wl_registry_add_listener(cl.registry, &client_registry_listener, NULL);
    pump_until(comp, NULL, 20);
    CHECK(cl.subcompositor != NULL);
    if (!cl.subcompositor) {
        wl_display_disconnect(cl.display);
        if (cl.keymap_fd >= 0) close(cl.keymap_fd);
    memset(&cl, 0, sizeof(cl));
    cl.keymap_fd = -1;
        oriel_comp_destroy(comp);
        return;
    }

    /* Parent toplevel with a 100x100 buffer. */
    cl.surface = wl_compositor_create_surface(cl.compositor);
    cl.xdg_surface = xdg_wm_base_get_xdg_surface(cl.wm_base, cl.surface);
    cl.toplevel = xdg_surface_get_toplevel(cl.xdg_surface);
    xdg_surface_add_listener(cl.xdg_surface, &client_xdg_surface_listener,
                             NULL);
    wl_surface_commit(cl.surface);
    pump_until(comp, &cl.configured, 200);

    char ptmpl[] = "/tmp/oriel-sub-XXXXXX";
    int pfd = mkstemp(ptmpl);
    const int PW = 100, PH = 100;
    CHECK(ftruncate(pfd, PW * PH * 4) == 0);
    uint32_t *ppx = mmap(NULL, (size_t)PW * PH * 4, PROT_READ | PROT_WRITE,
                         MAP_SHARED, pfd, 0);
    struct wl_shm_pool *ppool =
        wl_shm_create_pool(cl.shm, pfd, PW * PH * 4);
    struct wl_buffer *pbuf =
        wl_shm_pool_create_buffer(ppool, 0, PW, PH, PW * 4,
                                  WL_SHM_FORMAT_XRGB8888);
    for (int i = 0; i < PW * PH; i++) ppx[i] = 0xff3366aa;   /* parent blue */
    wl_surface_attach(cl.surface, pbuf, 0, 0);
    wl_surface_commit(cl.surface);
    pump_until(comp, NULL, 20);

    oriel_surface *sf = oriel_session_first_surface(s);
    CHECK(sf != NULL);
    const oriel_surface_info *info = oriel_surface_get_info(sf);

    /* Child subsurface at (20,30), 40x40 red. */
    struct wl_surface *child = wl_compositor_create_surface(cl.compositor);
    struct wl_subsurface *sub =
        wl_subcompositor_get_subsurface(cl.subcompositor, child, cl.surface);
    CHECK(sub != NULL);
    wl_subsurface_set_position(sub, 20, 30);
    char ctmpl[] = "/tmp/oriel-subc-XXXXXX";
    int cfd = mkstemp(ctmpl);
    const int CW = 40, CH = 40;
    CHECK(ftruncate(cfd, CW * CH * 4) == 0);
    uint32_t *cpx = mmap(NULL, (size_t)CW * CH * 4, PROT_READ | PROT_WRITE,
                         MAP_SHARED, cfd, 0);
    struct wl_shm_pool *cpool =
        wl_shm_create_pool(cl.shm, cfd, CW * CH * 4);
    struct wl_buffer *cbuf =
        wl_shm_pool_create_buffer(cpool, 0, CW, CH, CW * 4,
                                  WL_SHM_FORMAT_XRGB8888);
    for (int i = 0; i < CW * CH; i++) cpx[i] = 0xffcc2222;   /* child red */

    /* Child commits BEFORE the parent: sync mode means the child's new
     * buffer must not be visible until the parent commits. */
    wl_surface_attach(child, cbuf, 0, 0);
    wl_surface_commit(child);
    pump_until(comp, NULL, 20);
    oriel_comp_frame(comp);
    oriel_pixel_buffer *fb = oriel_comp_framebuffer(comp);
    uint32_t mid = *(uint32_t *)(fb->pixels +
        (size_t)((info->y + 40) * fb->stride + (info->x + 40) * 4));
    CHECK(mid == 0xff3366aa);   /* still parent: sync holds the child */

    /* Parent commits: position + held child buffer apply now. */
    wl_surface_commit(cl.surface);
    pump_until(comp, NULL, 20);
    oriel_comp_frame(comp);
    uint32_t at_child = *(uint32_t *)(fb->pixels +
        (size_t)((info->y + 50) * fb->stride + (info->x + 40) * 4));
    CHECK(at_child == 0xffcc2222);   /* child red at (20,30)+center */
    uint32_t outside = *(uint32_t *)(fb->pixels +
        (size_t)((info->y + 75) * fb->stride + (info->x + 5) * 4));
    CHECK(outside == 0xff3366aa);    /* parent blue outside the child */

    /* audit C9: place_above(sub, sub) must be ignored, not drop the
     * subsurface out of the parent's child list (it used to unlink the
     * node and relink through its own self-linked prev/next). */
    wl_subsurface_place_above(sub, child);   /* sibling == the sub's own
                                               * wl_surface: sub == sib */
    wl_surface_commit(cl.surface);
    pump_until(comp, NULL, 20);
    oriel_comp_frame(comp);
    at_child = *(uint32_t *)(fb->pixels +
        (size_t)((info->y + 50) * fb->stride + (info->x + 40) * 4));
    CHECK(at_child == 0xffcc2222);  /* still there */

    /* audit C7: on a SYNC child, attach(NULL) must be held until the
     * parent commits (it used to unmap the child a frame early). */
    wl_surface_attach(child, NULL, 0, 0);
    wl_surface_commit(child);
    pump_until(comp, NULL, 20);
    oriel_comp_frame(comp);
    at_child = *(uint32_t *)(fb->pixels +
        (size_t)((info->y + 50) * fb->stride + (info->x + 40) * 4));
    CHECK(at_child == 0xffcc2222);  /* sync holds the detach */

    wl_surface_commit(cl.surface);   /* parent commits: detach applies */
    pump_until(comp, NULL, 20);
    oriel_comp_frame(comp);
    at_child = *(uint32_t *)(fb->pixels +
        (size_t)((info->y + 50) * fb->stride + (info->x + 40) * 4));
    CHECK(at_child == 0xff3366aa);  /* child gone, parent shows */

    wl_subsurface_destroy(sub);
    wl_surface_destroy(child);
    wl_buffer_destroy(cbuf);
    wl_shm_pool_destroy(cpool);
    munmap(cpx, (size_t)CW * CH * 4);
    close(cfd);
    wl_buffer_destroy(pbuf);
    wl_shm_pool_destroy(ppool);
    munmap(ppx, (size_t)PW * PH * 4);
    close(pfd);
    wl_display_disconnect(cl.display);
    if (cl.keymap_fd >= 0) close(cl.keymap_fd);
    memset(&cl, 0, sizeof(cl));
    cl.keymap_fd = -1;
    oriel_comp_destroy(comp);
}

/* Roadmap Phase 0 ("client destroys a buffer, then its surface"): the
 * compositor holds wl_buffer resources past attach/commit; destroying
 * the buffer must not leave dangling pointers for the surface
 * destructor, composition, or the sync-mode cache to dereference.
 * Round 1 kills a COMMITTED buffer, then the surface; round 2 kills a
 * merely-ATTACHED (pending) buffer, then the surface; round 3 maps a
 * fresh window to prove the compositor stayed healthy. */
static void test_buffer_destroy_order(void)
{
    oriel_comp_config cfg = {0};
    cfg.mode = ORIEL_COMP_MODE_HEADLESS;
    cfg.width = 400;
    cfg.height = 300;
    cfg.socket_name = "oriel-test-bufkill";
    oriel_comp *comp = oriel_comp_new(&cfg);
    if (!comp) { CHECK(false); return; }
    oriel_session *s = oriel_comp_session(comp);

    cl.display = wl_display_connect(oriel_comp_socket(comp));
    if (!cl.display) { CHECK(false); oriel_comp_destroy(comp); return; }
    cl.registry = wl_display_get_registry(cl.display);
    wl_registry_add_listener(cl.registry, &client_registry_listener, NULL);
    pump_until(comp, NULL, 20);

    const int W = 100, H = 80;
    int stride = W * 4;
    int64_t sz = stride * H;
    char tmpl[] = "/tmp/oriel-shm-XXXXXX";
    int fd = mkstemp(tmpl);
    CHECK(ftruncate(fd, sz) == 0);
    struct wl_shm_pool *pool =
        wl_shm_create_pool(cl.shm, fd, (int32_t)sz);
    unlink(tmpl);

    /* Round 1: a mapped toplevel whose committed buffer dies first. */
    cl.surface = wl_compositor_create_surface(cl.compositor);
    cl.xdg_surface = xdg_wm_base_get_xdg_surface(cl.wm_base, cl.surface);
    cl.toplevel = xdg_surface_get_toplevel(cl.xdg_surface);
    xdg_toplevel_add_listener(cl.toplevel, &client_toplevel_listener, NULL);
    xdg_surface_add_listener(cl.xdg_surface, &client_xdg_surface_listener, NULL);
    wl_surface_commit(cl.surface);
    pump_until(comp, &cl.configured, 200);
    CHECK(cl.configured);
    struct wl_buffer *buf =
        wl_shm_pool_create_buffer(pool, 0, W, H, stride,
                                  WL_SHM_FORMAT_ARGB8888);
    wl_surface_attach(cl.surface, buf, 0, 0);
    wl_surface_commit(cl.surface);
    pump_until(comp, NULL, 20);
    CHECK(oriel_session_surface_count(s) == 1);

    wl_buffer_destroy(buf);
    pump_until(comp, NULL, 10);
    /* Composition after the buffer is gone: the surface must have
     * dropped the pool reference. */
    oriel_comp_frame(comp);
    wl_surface_destroy(cl.surface);
    pump_until(comp, NULL, 20);
    CHECK(oriel_session_surface_count(s) == 0);
    cl.surface = NULL;
    cl.xdg_surface = NULL;
    cl.toplevel = NULL;

    /* Round 2: a buffer destroyed while merely ATTACHED (pending,
     * never committed) — then the surface that holds it. */
    struct wl_buffer *buf2 =
        wl_shm_pool_create_buffer(pool, 0, W, H, stride,
                                  WL_SHM_FORMAT_ARGB8888);
    cl.surface = wl_compositor_create_surface(cl.compositor);
    wl_surface_attach(cl.surface, buf2, 0, 0);
    wl_buffer_destroy(buf2);
    pump_until(comp, NULL, 10);
    wl_surface_destroy(cl.surface);
    pump_until(comp, NULL, 20);
    cl.surface = NULL;

    /* Round 3: the compositor is still healthy — a fresh window maps,
     * composes, and closes through the normal flow. */
    cl.surface = wl_compositor_create_surface(cl.compositor);
    cl.xdg_surface = xdg_wm_base_get_xdg_surface(cl.wm_base, cl.surface);
    cl.toplevel = xdg_surface_get_toplevel(cl.xdg_surface);
    xdg_toplevel_add_listener(cl.toplevel, &client_toplevel_listener, NULL);
    xdg_surface_add_listener(cl.xdg_surface, &client_xdg_surface_listener, NULL);
    wl_surface_commit(cl.surface);
    pump_until(comp, &cl.configured, 200);
    struct wl_buffer *buf3 =
        wl_shm_pool_create_buffer(pool, 0, W, H, stride,
                                  WL_SHM_FORMAT_ARGB8888);
    wl_surface_attach(cl.surface, buf3, 0, 0);
    wl_surface_commit(cl.surface);
    pump_until(comp, NULL, 20);
    CHECK(oriel_session_surface_count(s) == 1);
    oriel_comp_frame(comp);
    oriel_surface *sf = oriel_session_first_surface(s);
    CHECK(sf != NULL);
    oriel_surface_close(s, sf);
    pump_until(comp, &cl.closed, 200);
    pump_until(comp, NULL, 20);
    wl_buffer_destroy(buf3);

    wl_shm_pool_destroy(pool);
    close(fd);
    wl_display_disconnect(cl.display);
    if (cl.keymap_fd >= 0) close(cl.keymap_fd);
    memset(&cl, 0, sizeof(cl));
    cl.keymap_fd = -1;
    oriel_comp_destroy(comp);
}

/* Roadmap Phase 0 ("nested compositor recurses until stack overflow on
 * input"): a host key event reaches the nested compositor through
 * nested_input_handler -> oriel_comp_key, whose session echo used to
 * re-enter the handler without end (stack overflow).  The nested
 * compositor runs in a forked child (its blocking roundtrips need the
 * host pumped concurrently); the child's "WM" counts keys it sees on
 * the nested session and reports the count through a pipe.  Without
 * the re-entrancy guard the child dies to SIGSEGV before reporting. */
typedef struct nested_child {
    int   keys;
    int   ready_fd;    /* pipe to the parent: focus entered */
    bool  signalled;
} nested_child;

static bool nested_wm_handler(oriel_session *s, const oriel_event *ev,
                              void *ud)
{
    nested_child *nc = ud;
    ORIEL_UNUSED(s);
    if (ev->type == ORIEL_EV_KEY && ev->u.key.down) {
        nc->keys++;
        return true;   /* consumed: the "WM" took the key */
    }
    /* FOCUS_IN is the host's wl_keyboard.enter: the keyboard resource
     * exists and focus was delivered -- tell the parent it may key. */
    if (ev->type == ORIEL_EV_FOCUS_IN && !nc->signalled) {
        nc->signalled = true;
        char b = 'R';
        if (write(nc->ready_fd, &b, 1) < 0) { /* parent gone */ }
    }
    return false;
}

static void test_nested_input(void)
{
    unlink("/tmp/oriel-test-nested");   /* stale sockets break the bind */
    oriel_comp_config hcfg = {0};
    hcfg.mode = ORIEL_COMP_MODE_HEADLESS;
    hcfg.width = 200;
    hcfg.height = 150;
    hcfg.socket_name = "oriel-test-nested";
    oriel_comp *host = oriel_comp_new(&hcfg);
    if (!host) { CHECK(false); return; }
    oriel_session *hs = oriel_comp_session(host);

    int pipefd[2];
    if (pipe(pipefd) != 0) { CHECK(false); oriel_comp_destroy(host); return; }

    pid_t pid = fork();
    if (pid == 0) {
        /* child: the nested compositor */
        close(pipefd[0]);
        oriel_comp_config ncfg = {0};
        ncfg.mode = ORIEL_COMP_MODE_NESTED;
        ncfg.width = 200;
        ncfg.height = 150;
        ncfg.host_socket = "oriel-test-nested";
        oriel_comp *nested = oriel_comp_new(&ncfg);
        nested_child nc = { .keys = -1, .ready_fd = pipefd[1] };
        if (nested && oriel_comp_nested(nested)) {
            nc.keys = 0;
            oriel_session *ns = oriel_comp_session(nested);
            oriel_session_add_listener(ns, nested_wm_handler, &nc);
            /* wait (bounded) for the host's key to cross the bridge */
            for (int i = 0; i < 4000 && nc.keys == 0; i++) {
                oriel_loop_poll_once(oriel_comp_loop(nested));
                usleep(2000);
            }
        }
        if (write(pipefd[1], &nc.keys, sizeof(nc.keys)) < 0) { /* report */ }
        close(pipefd[1]);
        _exit(0);
    }
    close(pipefd[1]);

    /* parent: pump the host until the nested window maps, then focus it
     * and send one key press. */
    for (int i = 0; i < 3000 && oriel_session_surface_count(hs) == 0; i++) {
        oriel_loop_poll_once(oriel_comp_loop(host));
        usleep(2000);
    }
    CHECK(oriel_session_surface_count(hs) == 1);
    oriel_surface *hsf = oriel_session_first_surface(hs);
    comp_surface *cs = hsf ? comp_surface_for_sf(host, hsf) : NULL;
    CHECK(cs != NULL);
    if (cs) {
        /* Focus BEFORE keying: the enter lands whenever the child's
         * keyboard resource appears (late binder), and the child
         * signals readiness when it sees the focus. */
        comp_seat_set_kb_focus(host, cs);
        bool ready = false;
        struct pollfd pfd = { .fd = pipefd[0], .events = POLLIN };
        for (int i = 0; i < 2500 && !ready; i++) {
            if (poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLIN)) {
                char b;
                if (read(pipefd[0], &b, 1) == 1)
                    ready = (b == 'R');
            }
            oriel_loop_poll_once(oriel_comp_loop(host));
            usleep(2000);
        }
        CHECK(ready);
        oriel_comp_key(host, 30, true);    /* evdev KEY_A down */
        oriel_comp_key(host, 30, false);   /* up */
        /* flush the key to the child: the host's loop only auto-flushes
         * when ITS socket is readable, and the child is silent now */
        wl_display_flush_clients(comp_display(host));
    }
    /* let the child read the key through its socket watch */
    for (int i = 0; i < 200; i++) {
        oriel_loop_poll_once(oriel_comp_loop(host));
        usleep(2000);
    }

    int keys = -2;
    int st = 0;
    bool done = false;
    for (int i = 0; i < 6000; i++) {   /* bounded wait, ~12 s > child's */
        if (waitpid(pid, &st, WNOHANG) == pid) { done = true; break; }
        usleep(2000);
    }
    if (!done) {
        kill(pid, SIGKILL);
        waitpid(pid, &st, 0);
        CHECK(false);   /* child never finished */
    } else {
        ssize_t rd = read(pipefd[0], &keys, sizeof(keys));
        CHECK(rd == (ssize_t)sizeof(keys));
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
        CHECK(keys == 1);   /* exactly one key, no recursion, no crash */
    }
    close(pipefd[0]);
    oriel_comp_destroy(host);
}

/* Roadmap Phase 0: 'destroy frame callbacks after done'.  A
 * wl_callback receives done exactly once; the compositor used to keep
 * it registered after done, so a client that did not destroy the
 * object saw done again on every following frame. */
static void client_frame_done(void *data, struct wl_callback *cb,
                              uint32_t time)
{
    ORIEL_UNUSED(data); ORIEL_UNUSED(time);
    cl.frame_done_count++;
    /* deliberately do NOT destroy the callback: the server must not
     * depend on the client cleaning up */
    ORIEL_UNUSED(cb);
}

static const struct wl_callback_listener client_frame_listener = {
    .done = client_frame_done,
};

static void test_frame_callback_once(void)
{
    oriel_comp_config cfg = {0};
    cfg.mode = ORIEL_COMP_MODE_HEADLESS;
    cfg.width = 400;
    cfg.height = 300;
    cfg.socket_name = "oriel-test-framecb";
    oriel_comp *comp = oriel_comp_new(&cfg);
    if (!comp) { CHECK(false); return; }
    oriel_session *s = oriel_comp_session(comp);

    cl.display = wl_display_connect(oriel_comp_socket(comp));
    if (!cl.display) { CHECK(false); oriel_comp_destroy(comp); return; }
    cl.registry = wl_display_get_registry(cl.display);
    wl_registry_add_listener(cl.registry, &client_registry_listener, NULL);
    pump_until(comp, NULL, 20);

    cl.surface = wl_compositor_create_surface(cl.compositor);
    cl.xdg_surface = xdg_wm_base_get_xdg_surface(cl.wm_base, cl.surface);
    cl.toplevel = xdg_surface_get_toplevel(cl.xdg_surface);
    xdg_toplevel_add_listener(cl.toplevel, &client_toplevel_listener, NULL);
    xdg_surface_add_listener(cl.xdg_surface, &client_xdg_surface_listener, NULL);
    wl_surface_commit(cl.surface);
    pump_until(comp, &cl.configured, 200);

    const int W = 60, H = 40;
    int stride = W * 4;
    int64_t sz = stride * H;
    char tmpl[] = "/tmp/oriel-shm-XXXXXX";
    int fd = mkstemp(tmpl);
    CHECK(ftruncate(fd, sz) == 0);
    struct wl_shm_pool *pool =
        wl_shm_create_pool(cl.shm, fd, (int32_t)sz);
    struct wl_buffer *buf =
        wl_shm_pool_create_buffer(pool, 0, W, H, stride,
                                  WL_SHM_FORMAT_ARGB8888);
    wl_surface_attach(cl.surface, buf, 0, 0);
    wl_surface_commit(cl.surface);
    unlink(tmpl);
    pump_until(comp, NULL, 20);
    CHECK(oriel_session_surface_count(s) == 1);

    /* One frame request; then TWO compositor frames run. */
    struct wl_callback *fcb = wl_surface_frame(cl.surface);
    wl_callback_add_listener(fcb, &client_frame_listener, NULL);
    wl_surface_commit(cl.surface);
    pump_until(comp, NULL, 10);

    oriel_comp_frame(comp);   /* frame 1: done fires */
    for (int i = 0; i < 50 && cl.frame_done_count == 0; i++)
        pump_once(comp);
    CHECK(cl.frame_done_count == 1);

    oriel_comp_frame(comp);   /* frame 2: must NOT re-fire the done */
    pump_until(comp, NULL, 10);
    CHECK(cl.frame_done_count == 1);

    wl_buffer_destroy(buf);
    wl_shm_pool_destroy(pool);
    close(fd);
    wl_display_disconnect(cl.display);
    if (cl.keymap_fd >= 0) close(cl.keymap_fd);
    memset(&cl, 0, sizeof(cl));
    cl.keymap_fd = -1;
    oriel_comp_destroy(comp);
}

static void client_touch_down(void *data, struct wl_touch *t,
                              uint32_t serial, uint32_t time,
                              struct wl_surface *surface, int32_t id,
                              wl_fixed_t x, wl_fixed_t y)
{
    ORIEL_UNUSED(data); ORIEL_UNUSED(t); ORIEL_UNUSED(serial);
    ORIEL_UNUSED(time); ORIEL_UNUSED(surface);
    cl.touch_down = true;
    cl.touch_id = (int)id;
    cl.touch_x = wl_fixed_to_int(x);
    cl.touch_y = wl_fixed_to_int(y);
    if (cl.tseq_n < 8) {
        cl.tseq[cl.tseq_n] = 0;
        cl.tseq_slot[cl.tseq_n] = id;
        cl.tseq_x[cl.tseq_n] = cl.touch_x;
        cl.tseq_y[cl.tseq_n] = cl.touch_y;
        cl.tseq_n++;
    }
}

static void client_touch_motion(void *data, struct wl_touch *t,
                                uint32_t time, int32_t id,
                                wl_fixed_t x, wl_fixed_t y)
{
    ORIEL_UNUSED(data); ORIEL_UNUSED(t); ORIEL_UNUSED(time);
    if (cl.tseq_n < 8) {
        cl.tseq[cl.tseq_n] = 1;
        cl.tseq_slot[cl.tseq_n] = id;
        cl.tseq_x[cl.tseq_n] = wl_fixed_to_int(x);
        cl.tseq_y[cl.tseq_n] = wl_fixed_to_int(y);
        cl.tseq_n++;
    }
}

static void client_touch_up(void *data, struct wl_touch *t,
                            uint32_t serial, uint32_t time, int32_t id)
{
    ORIEL_UNUSED(data); ORIEL_UNUSED(t); ORIEL_UNUSED(serial);
    ORIEL_UNUSED(time); ORIEL_UNUSED(id);
    cl.touch_down = false;
    if (cl.tseq_n < 8) {
        cl.tseq[cl.tseq_n] = 2;
        cl.tseq_slot[cl.tseq_n] = id;
        cl.tseq_n++;
    }
}

static void client_touch_frame(void *data, struct wl_touch *t)
{
    ORIEL_UNUSED(data); ORIEL_UNUSED(t);
}

static const struct wl_touch_listener client_touch_listener = {
    .down = client_touch_down,
    .up = client_touch_up,
    .motion = client_touch_motion,
    .frame = client_touch_frame,
    .cancel = NULL,
    .shape = NULL,
    .orientation = NULL,
};

/* Roadmap Phase 0: 'touch events use surface-local coordinates'.  The
 * screen point fed to oriel_comp_touch must arrive at the client
 * translated into the touched surface's space -- the wire used to
 * carry raw screen coordinates. */
static void test_touch_surface_local(void)
{
    oriel_comp_config cfg = {0};
    cfg.mode = ORIEL_COMP_MODE_HEADLESS;
    cfg.width = 400;
    cfg.height = 300;
    cfg.socket_name = "oriel-test-touch";
    oriel_comp *comp = oriel_comp_new(&cfg);
    if (!comp) { CHECK(false); return; }
    oriel_session *s = oriel_comp_session(comp);

    cl.display = wl_display_connect(oriel_comp_socket(comp));
    if (!cl.display) { CHECK(false); oriel_comp_destroy(comp); return; }
    cl.registry = wl_display_get_registry(cl.display);
    wl_registry_add_listener(cl.registry, &client_registry_listener, NULL);
    pump_until(comp, NULL, 20);

    /* Bind touch + keyboard (focus) BEFORE the window maps. */
    struct wl_touch *touch = wl_seat_get_touch(cl.seat);
    wl_touch_add_listener(touch, &client_touch_listener, NULL);

    cl.surface = wl_compositor_create_surface(cl.compositor);
    cl.xdg_surface = xdg_wm_base_get_xdg_surface(cl.wm_base, cl.surface);
    cl.toplevel = xdg_surface_get_toplevel(cl.xdg_surface);
    xdg_toplevel_add_listener(cl.toplevel, &client_toplevel_listener, NULL);
    xdg_surface_add_listener(cl.xdg_surface, &client_xdg_surface_listener, NULL);
    wl_surface_commit(cl.surface);
    pump_until(comp, &cl.configured, 200);

    const int W = 100, H = 80;
    int stride = W * 4;
    int64_t sz = stride * H;
    char tmpl[] = "/tmp/oriel-shm-XXXXXX";
    int fd = mkstemp(tmpl);
    CHECK(ftruncate(fd, sz) == 0);
    struct wl_shm_pool *pool =
        wl_shm_create_pool(cl.shm, fd, (int32_t)sz);
    struct wl_buffer *buf =
        wl_shm_pool_create_buffer(pool, 0, W, H, stride,
                                  WL_SHM_FORMAT_ARGB8888);
    wl_surface_attach(cl.surface, buf, 0, 0);
    wl_surface_commit(cl.surface);
    unlink(tmpl);
    pump_until(comp, NULL, 20);
    CHECK(oriel_session_surface_count(s) == 1);

    oriel_surface *sf = oriel_session_first_surface(s);
    /* Move the window OFF the origin: a single window tiles to (0,0),
     * where screen and surface coordinates coincide and the test
     * would pass vacuously against the raw-coordinate bug. */
    oriel_surface_set_geometry(s, sf, 50, 40, W, H);
    oriel_session_commit(s);
    const oriel_surface_info *info = oriel_surface_get_info(sf);
    CHECK(info != NULL);
    if (info) {
        CHECK(info->x == 50 && info->y == 40);
        /* Pointer must be over the window for touch targeting. */
        oriel_comp_pointer_motion(comp, info->x + W / 2, info->y + H / 2);
        pump_until(comp, NULL, 10);

        /* Touch at a point that is NOT the surface origin: the client
         * must receive the SURFACE-LOCAL coordinates. */
        oriel_comp_touch(comp, 0, info->x + 30, info->y + 24, true);
        for (int i = 0; i < 100 && !cl.touch_down; i++)
            pump_once(comp);
        CHECK(cl.touch_down);
        CHECK(cl.touch_x == 30);
        CHECK(cl.touch_y == 24);
        CHECK(cl.touch_id == 0);

        oriel_comp_touch(comp, 0, 0, 0, false);
        pump_until(comp, NULL, 10);
        CHECK(!cl.touch_down);
    }

    wl_buffer_destroy(buf);
    wl_shm_pool_destroy(pool);
    close(fd);
    wl_display_disconnect(cl.display);
    if (cl.keymap_fd >= 0) close(cl.keymap_fd);
    memset(&cl, 0, sizeof(cl));
    cl.keymap_fd = -1;
    oriel_comp_destroy(comp);
}

/* Roadmap Phase 0: 'NULL buffer attach unmaps the surface'.  A commit
 * after attach(NULL) must unmap the window; committing a real buffer
 * again must re-map it.  The commit path used to ignore the detach
 * entirely -- the window stayed on screen with stale pixels. */
static void test_null_buffer_unmap(void)
{
    oriel_comp_config cfg = {0};
    cfg.mode = ORIEL_COMP_MODE_HEADLESS;
    cfg.width = 400;
    cfg.height = 300;
    cfg.socket_name = "oriel-test-nulldetach";
    oriel_comp *comp = oriel_comp_new(&cfg);
    if (!comp) { CHECK(false); return; }
    oriel_session *s = oriel_comp_session(comp);

    cl.display = wl_display_connect(oriel_comp_socket(comp));
    if (!cl.display) { CHECK(false); oriel_comp_destroy(comp); return; }
    cl.registry = wl_display_get_registry(cl.display);
    wl_registry_add_listener(cl.registry, &client_registry_listener, NULL);
    pump_until(comp, NULL, 20);

    cl.surface = wl_compositor_create_surface(cl.compositor);
    cl.xdg_surface = xdg_wm_base_get_xdg_surface(cl.wm_base, cl.surface);
    cl.toplevel = xdg_surface_get_toplevel(cl.xdg_surface);
    xdg_toplevel_add_listener(cl.toplevel, &client_toplevel_listener, NULL);
    xdg_surface_add_listener(cl.xdg_surface, &client_xdg_surface_listener, NULL);
    wl_surface_commit(cl.surface);
    pump_until(comp, &cl.configured, 200);

    const int W = 60, H = 40;
    int stride = W * 4;
    int64_t sz = stride * H;
    char tmpl[] = "/tmp/oriel-shm-XXXXXX";
    int fd = mkstemp(tmpl);
    CHECK(ftruncate(fd, sz) == 0);
    struct wl_shm_pool *pool =
        wl_shm_create_pool(cl.shm, fd, (int32_t)sz);
    struct wl_buffer *buf =
        wl_shm_pool_create_buffer(pool, 0, W, H, stride,
                                  WL_SHM_FORMAT_ARGB8888);
    wl_surface_attach(cl.surface, buf, 0, 0);
    wl_surface_commit(cl.surface);
    unlink(tmpl);
    pump_until(comp, NULL, 20);
    CHECK(oriel_session_surface_count(s) == 1);

    /* THE BUG: attach(NULL) + commit must unmap. */
    wl_surface_attach(cl.surface, NULL, 0, 0);
    wl_surface_commit(cl.surface);
    pump_until(comp, NULL, 20);
    CHECK(oriel_session_surface_count(s) == 0);
    oriel_comp_frame(comp);   /* composition over the empty desktop */

    /* Re-attach: the window comes back (role was kept). */
    wl_surface_attach(cl.surface, buf, 0, 0);
    wl_surface_commit(cl.surface);
    pump_until(comp, NULL, 20);
    CHECK(oriel_session_surface_count(s) == 1);

    wl_buffer_destroy(buf);
    wl_shm_pool_destroy(pool);
    close(fd);
    wl_display_disconnect(cl.display);
    if (cl.keymap_fd >= 0) close(cl.keymap_fd);
    memset(&cl, 0, sizeof(cl));
    cl.keymap_fd = -1;
    oriel_comp_destroy(comp);
}

/* Roadmap Phase 0: 'focusing a surface through the session API moves
 * real input focus'.  oriel_session_focus_surface used to reorder the
 * bookkeeping only -- the keyboard stayed where it was.  With the
 * focus_surface backend op the seat must follow: two windows map
 * (the newest holds focus), then focusing the FIRST one again must
 * deliver wl_keyboard.enter back to it. */
static void test_session_focus_moves_input(void)
{
    oriel_comp_config cfg = {0};
    cfg.mode = ORIEL_COMP_MODE_HEADLESS;
    cfg.width = 400;
    cfg.height = 300;
    cfg.socket_name = "oriel-test-sessfocus";
    oriel_comp *comp = oriel_comp_new(&cfg);
    if (!comp) { CHECK(false); return; }
    oriel_session *s = oriel_comp_session(comp);

    cl.display = wl_display_connect(oriel_comp_socket(comp));
    if (!cl.display) { CHECK(false); oriel_comp_destroy(comp); return; }
    cl.registry = wl_display_get_registry(cl.display);
    wl_registry_add_listener(cl.registry, &client_registry_listener, NULL);
    pump_until(comp, NULL, 20);

    /* Bind the keyboard before any window maps. */
    struct wl_keyboard *kb = wl_seat_get_keyboard(cl.seat);
    wl_keyboard_add_listener(kb, &client_kb_listener, NULL);
    struct wl_pointer *ptr = wl_seat_get_pointer(cl.seat);
    if (ptr)
        wl_pointer_add_listener(ptr, &client_ptr_listener, NULL);
    pump_until(comp, NULL, 20);

    const int W = 80, H = 60;
    int stride = W * 4;
    int64_t sz = stride * H;
    char tmpl[] = "/tmp/oriel-shm-XXXXXX";
    int fd = mkstemp(tmpl);
    CHECK(ftruncate(fd, sz) == 0);
    struct wl_shm_pool *pool =
        wl_shm_create_pool(cl.shm, fd, (int32_t)sz);

    /* Window A */
    cl.surface = wl_compositor_create_surface(cl.compositor);
    struct wl_surface *surfA = cl.surface;
    cl.xdg_surface = xdg_wm_base_get_xdg_surface(cl.wm_base, cl.surface);
    cl.toplevel = xdg_surface_get_toplevel(cl.xdg_surface);
    xdg_toplevel_add_listener(cl.toplevel, &client_toplevel_listener, NULL);
    xdg_surface_add_listener(cl.xdg_surface, &client_xdg_surface_listener, NULL);
    wl_surface_commit(cl.surface);
    pump_until(comp, &cl.configured, 200);
    struct wl_buffer *bufA =
        wl_shm_pool_create_buffer(pool, 0, W, H, stride,
                                  WL_SHM_FORMAT_ARGB8888);
    wl_surface_attach(cl.surface, bufA, 0, 0);
    wl_surface_commit(cl.surface);
    pump_until(comp, NULL, 20);
    CHECK(oriel_session_surface_count(s) == 1);
    oriel_surface *sfA = oriel_session_first_surface(s);
    uint32_t idA = wl_proxy_get_id((struct wl_proxy *)surfA);
    for (int i = 0; i < 100; i++) {   /* A has focus after its map */
        pump_once(comp);
        if (cl.kb_entered && cl.kb_enter_surface == idA) break;
    }
    CHECK(cl.kb_entered && cl.kb_enter_surface == idA);

    /* Window B (same client): its map grabs focus. */
    cl.configured = false;
    struct wl_surface *surfB = wl_compositor_create_surface(cl.compositor);
    struct xdg_surface *xdgB = xdg_wm_base_get_xdg_surface(cl.wm_base, surfB);
    struct xdg_toplevel *topB = xdg_surface_get_toplevel(xdgB);
    xdg_toplevel_add_listener(topB, &client_toplevel_listener, NULL);
    xdg_surface_add_listener(xdgB, &client_xdg_surface_listener, NULL);
    wl_surface_commit(surfB);
    pump_until(comp, &cl.configured, 200);
    struct wl_buffer *bufB =
        wl_shm_pool_create_buffer(pool, 0, W, H, stride,
                                  WL_SHM_FORMAT_ARGB8888);
    wl_surface_attach(surfB, bufB, 0, 0);
    wl_surface_commit(surfB);
    pump_until(comp, NULL, 20);
    CHECK(oriel_session_surface_count(s) == 2);
    uint32_t idB = wl_proxy_get_id((struct wl_proxy *)surfB);
    for (int i = 0; i < 100; i++) {
        pump_once(comp);
        if (cl.kb_entered && cl.kb_enter_surface == idB) break;
    }
    CHECK(cl.kb_entered && cl.kb_enter_surface == idB);

    /* THE TEST: session focus back to A must move the keyboard. */
    oriel_session_focus_surface(s, sfA);
    for (int i = 0; i < 100; i++) {
        pump_once(comp);
        if (cl.kb_entered && cl.kb_enter_surface == idA) break;
    }
    CHECK(cl.kb_entered);
    CHECK(cl.kb_enter_surface == idA);

    /* And keys really land on A (the focused surface).  Raw-libwayland
     * client view of the server: wl_keyboard.key carries the RAW evdev
     * code (30, not 22). */
    cl.kb_key = -1;
    oriel_comp_key(comp, 30, true);
    for (int i = 0; i < 100 && cl.kb_key < 0; i++)
        pump_once(comp);
    CHECK(cl.kb_key == 30);   /* wire = raw evdev: the +8 for xkb
                                 lookups is the client's job (wayland.xml
                                 keymap_format xkb_v1) */

    wl_buffer_destroy(bufA);
    wl_buffer_destroy(bufB);
    wl_shm_pool_destroy(pool);
    close(fd);
    wl_display_disconnect(cl.display);
    if (cl.keymap_fd >= 0) close(cl.keymap_fd);
    memset(&cl, 0, sizeof(cl));
    cl.keymap_fd = -1;
    oriel_comp_destroy(comp);
}

/* Roadmap Phase 0: 'one evdev keycode convention everywhere'.  The
 * session model carries evdev codes: comp input 30 must arrive at the
 * toolkit client as keycode 30 with the matching keysym (the keysym
 * table lookup used to be fed the wire code -- off by 8, so 'a'
 * reported 'u'), and modifiers must track through the modifier events. */
static struct {
    bool got_key;
    uint32_t keycode;
    uint32_t keysym;
    uint32_t mods;
    bool down;
} evdev_rec;

static bool on_evdev_event(oriel_session *s, const oriel_event *ev, void *ud)
{
    (void)s; (void)ud;
    if (ev->type == ORIEL_EV_KEY) {
        evdev_rec.got_key = true;
        evdev_rec.keycode = ev->u.key.keycode;
        evdev_rec.keysym = ev->u.key.keysym;
        evdev_rec.mods = ev->u.key.mods_after;
        evdev_rec.down = ev->u.key.down;
    }
    return false;
}

/* Pump comp + toolkit without blocking: the comp side produces and
 * flushes events; the toolkit fd is polled before dispatch so an
 * empty queue never blocks (wl_display_dispatch waits otherwise). */
/* Phase 1 (API.md §2.1/§2.5): destroy signals on the compositor and
 * the toolkit connection, each firing once at destroy while the
 * object is intact. */
static int comp_sig_seen, wl_sig_seen;
static const char *comp_sig_type, *wl_sig_type;

static void comp_sig_notify(oriel_listener *l, void *data)
{
    (void)l;
    comp_sig_seen++;
    comp_sig_type = oriel_object_type_name(data);
}
static void wl_sig_notify_fn(oriel_listener *l, void *data)
{
    (void)l;
    wl_sig_seen++;
    wl_sig_type = oriel_object_type_name(data);
}

static void pump_wl(oriel_comp *comp, oriel_wl_conn *c, int rounds)
{
    for (int i = 0; i < rounds; i++) {
        oriel_loop_poll_once(oriel_comp_loop(comp));
        wl_display_flush_clients(comp_display(comp));  /* events out */
        oriel_wl_flush(c);                             /* requests out */
        struct pollfd pfd = { .fd = oriel_wl_fd(c), .events = POLLIN };
        poll(&pfd, 1, 0);
        if (pfd.revents & POLLIN)
            oriel_wl_dispatch(c);
    }
}

/* audit C3: a client binding wl_keyboard LATE must not receive an
 * enter for ANOTHER client's focused surface -- cross-client disclosure
 * and an enter the late binder could never leave.  Client A maps and
 * holds focus; client B (a second, seat-only connection) binds its
 * keyboard afterwards. */
static struct {
    struct wl_display    *display;
    struct wl_registry   *registry;
    struct wl_seat       *seat;
    struct wl_keyboard   *kb;
    bool                  entered;
    int                   key;
} c2;

static void c2_kb_enter(void *data, struct wl_keyboard *kb, uint32_t serial,
                       struct wl_surface *surface, struct wl_array *keys)
{
    (void)data; (void)kb; (void)serial; (void)surface; (void)keys;
    c2.entered = true;
}

static void c2_kb_keymap(void *data, struct wl_keyboard *kb, uint32_t fmt,
                        int32_t fd, uint32_t size)
{
    (void)data; (void)kb; (void)fmt; (void)size;
    close(fd);   /* the received fd belongs to the receiver */
}

static void c2_kb_key(void *data, struct wl_keyboard *kb, uint32_t serial,
                      uint32_t time, uint32_t key, uint32_t state)
{
    (void)data; (void)kb; (void)serial; (void)time; (void)state;
    c2.key = (int)key;
}

static void c2_kb_leave(void *data, struct wl_keyboard *kb, uint32_t serial,
                        struct wl_surface *surface)
{
    (void)data; (void)kb; (void)serial; (void)surface;
}

static void c2_kb_mods(void *data, struct wl_keyboard *kb, uint32_t serial,
                       uint32_t d, uint32_t l, uint32_t lo, uint32_t g)
{
    (void)data; (void)kb; (void)serial; (void)d; (void)l; (void)lo; (void)g;
}

static const struct wl_keyboard_listener c2_kb_listener = {
    .keymap = c2_kb_keymap,
    .enter = c2_kb_enter,
    .leave = c2_kb_leave,
    .key = c2_kb_key,
    .modifiers = c2_kb_mods,
    .repeat_info = NULL,
};

static void c2_seat_caps(void *data, struct wl_seat *seat, uint32_t caps)
{
    (void)data;
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !c2.kb) {
        c2.kb = wl_seat_get_keyboard(seat);   /* the LATE bind */
        wl_keyboard_add_listener(c2.kb, &c2_kb_listener, NULL);
    }
}

static void c2_seat_name(void *data, struct wl_seat *seat, const char *name)
{
    (void)data; (void)seat; (void)name;
}

static const struct wl_seat_listener c2_seat_listener = {
    .capabilities = c2_seat_caps,
    .name = c2_seat_name,
};

static void c2_registry_global(void *data, struct wl_registry *r, uint32_t name,
                               const char *iface, uint32_t ver)
{
    (void)data;
    (void)ver;
    if (strcmp(iface, "wl_seat") == 0) {
        c2.seat = wl_registry_bind(r, name, &wl_seat_interface, 1);
        wl_seat_add_listener(c2.seat, &c2_seat_listener, NULL);
    }
}

static void c2_registry_remove(void *data, struct wl_registry *r, uint32_t name)
{
    (void)data; (void)r; (void)name;
}

static const struct wl_registry_listener c2_registry_listener = {
    .global = c2_registry_global,
    .global_remove = c2_registry_remove,
};

static void c2_pump_once(oriel_comp *comp)
{
    oriel_loop_poll_once(oriel_comp_loop(comp));
    wl_display_flush_clients(comp_display(comp));
    wl_display_flush(c2.display);
    if (wl_display_prepare_read(c2.display) != 0) {
        wl_display_dispatch_pending(c2.display);
        return;
    }
    struct pollfd pfd = {
        .fd = wl_display_get_fd(c2.display),
        .events = POLLIN,
    };
    if (poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLIN))
        wl_display_read_events(c2.display);
    else
        wl_display_cancel_read(c2.display);
    wl_display_dispatch_pending(c2.display);
}

static void test_kb_late_bind_no_cross_client(void)
{
    oriel_comp_config cfg = {0};
    cfg.mode = ORIEL_COMP_MODE_HEADLESS;
    cfg.width = 400;
    cfg.height = 300;
    cfg.socket_name = "oriel-test-kblate";
    oriel_comp *comp = oriel_comp_new(&cfg);
    if (!comp) { CHECK(false); return; }
    oriel_session *s = oriel_comp_session(comp);

    /* client A (raw): maps a window that takes keyboard focus */
    cl.display = wl_display_connect(oriel_comp_socket(comp));
    if (!cl.display) { CHECK(false); oriel_comp_destroy(comp); return; }
    cl.registry = wl_display_get_registry(cl.display);
    wl_registry_add_listener(cl.registry, &client_registry_listener, NULL);
    pump_until(comp, NULL, 20);
    struct wl_keyboard *kb = wl_seat_get_keyboard(cl.seat);
    wl_keyboard_add_listener(kb, &client_kb_listener, NULL);
    cl.surface = wl_compositor_create_surface(cl.compositor);
    cl.xdg_surface = xdg_wm_base_get_xdg_surface(cl.wm_base, cl.surface);
    cl.toplevel = xdg_surface_get_toplevel(cl.xdg_surface);
    xdg_toplevel_add_listener(cl.toplevel, &client_toplevel_listener, NULL);
    xdg_surface_add_listener(cl.xdg_surface, &client_xdg_surface_listener,
                             NULL);
    wl_surface_commit(cl.surface);
    pump_until(comp, &cl.configured, 200);

    const int W = 100, H = 80;
    int fd = mkstemp((char[]){"/tmp/oriel-late-XXXXXX"});
    CHECK(ftruncate(fd, W * H * 4) == 0);
    struct wl_shm_pool *pool = wl_shm_create_pool(cl.shm, fd, W * H * 4);
    struct wl_buffer *buf =
        wl_shm_pool_create_buffer(pool, 0, W, H, W * 4,
                                  WL_SHM_FORMAT_ARGB8888);
    wl_surface_attach(cl.surface, buf, 0, 0);
    wl_surface_commit(cl.surface);
    pump_until(comp, &cl.kb_entered, 200);
    CHECK(cl.kb_entered);   /* A REALLY holds keyboard focus */
    CHECK(oriel_session_surface_count(s) == 1);

    /* client B: a second connection binding wl_keyboard LATE */
    memset(&c2, 0, sizeof(c2));
    c2.key = -1;
    c2.display = wl_display_connect(oriel_comp_socket(comp));
    CHECK(c2.display != NULL);
    if (!c2.display) goto out;
    c2.registry = wl_display_get_registry(c2.display);
    wl_registry_add_listener(c2.registry, &c2_registry_listener, NULL);
    for (int i = 0; i < 60 && !c2.kb; i++)
        c2_pump_once(comp);
    CHECK(c2.kb != NULL);
    for (int i = 0; i < 40; i++)
        c2_pump_once(comp);
    wl_display_flush(c2.display);
    wl_display_dispatch_pending(c2.display);

    /* audit C3: B must NOT have entered A's surface.  Pre-fix, the
     * enter marshalled ANOTHER client's wl_surface id into B's object
     * namespace: B either received a bogus proxy (kb_entered) or a
     * protocol error killed its connection.  Both are caught here. */
    CHECK(wl_display_get_error(c2.display) == 0);
    CHECK(!c2.entered);

    /* keys still go to A only (the focused surface's owner) */
    cl.kb_key = -1;
    oriel_comp_key(comp, 30, true);
    for (int i = 0; i < 40 && cl.kb_key < 0; i++)
        pump_until(comp, NULL, 1);
    CHECK(cl.kb_key == 30);   /* raw evdev on the wire, to A */
    CHECK(c2.key == -1);      /* B never sees A's keys */
    oriel_comp_key(comp, 30, false);
    pump_until(comp, NULL, 20);

    wl_display_disconnect(c2.display);
    memset(&c2, 0, sizeof(c2));

out:
    wl_buffer_destroy(buf);
    wl_shm_pool_destroy(pool);
    close(fd);
    wl_display_disconnect(cl.display);
    if (cl.keymap_fd >= 0) close(cl.keymap_fd);
    memset(&cl, 0, sizeof(cl));
    cl.keymap_fd = -1;
    oriel_comp_destroy(comp);
}

static struct {
    int modes;
    int32_t w, h, refresh;
} outmode_rec;

static void on_outmode(oriel_wl_conn *c, void *wl_output,
                       int32_t width, int32_t height, int32_t refresh,
                       void *ud)
{
    (void)c; (void)wl_output; (void)ud;
    outmode_rec.modes++;
    outmode_rec.w = width;
    outmode_rec.h = height;
    outmode_rec.refresh = refresh;
}

/* Bind wl_output when the registry announces it: output mode events
 * only flow to explicitly bound outputs. */
static void evdev_on_global(const oriel_wl_global *g, void *ud)
{
    oriel_wl_conn *c = ud;
    if (strcmp(g->iface, "wl_output") == 0)
        oriel_wl_bind(c, g);
}

/* API.md §3 (two instances in one process): the seat (SEAT), the
 * compositor inputdev (g_dev) and the texture cache (TEX) used to be
 * file-scope statics.  Two compositors, two toolkit connections, two
 * sinks: a key injected on one reaches only its own connection. */
typedef struct two_inst {
    oriel_comp      *comp;
    oriel_session   *sink;
    oriel_wl_conn   *conn;
    oriel_wl_window *win;
    bool             got_key;
} two_inst;

static bool on_two_inst_event(oriel_session *s, const oriel_event *ev, void *ud)
{
    (void)s;
    if (ev->type == ORIEL_EV_KEY) {
        two_inst *t = ud;
        t->got_key = true;
    }
    return false;
}

static void two_inst_global(const oriel_wl_global *g, void *ud)
{
    oriel_wl_conn *c = ud;
    if (strcmp(g->iface, "wl_output") == 0)
        oriel_wl_bind(c, g);
}

static bool two_inst_setup(two_inst *t, const char *sock)
{
    oriel_comp_config cfg = {0};
    cfg.mode = ORIEL_COMP_MODE_HEADLESS;
    cfg.width = 200;
    cfg.height = 150;
    cfg.socket_name = sock;
    t->comp = oriel_comp_new(&cfg);
    if (!t->comp) return false;
    t->sink = oriel_session_new(ORIEL_BACKEND_NONE);
    oriel_session_add_listener(t->sink, on_two_inst_event, t);
    t->conn = oriel_wl_connect(oriel_comp_socket(t->comp));
    if (!t->conn) return false;
    oriel_wl_conn_set_session(t->conn, t->sink);
    oriel_wl_set_globals_handler(t->conn, two_inst_global, t->conn);
    pump_wl(t->comp, t->conn, 60);
    if (!oriel_wl_bind_seat(t->conn)) return false;

    oriel_wl_window_info info = {
        .role = ORIEL_WL_ROLE_TOPLEVEL,
        .width = 60, .height = 40,
        .title = sock,
    };
    oriel_wl_window *win = oriel_wl_window_new(t->conn, &info);
    if (!win) return false;
    t->win = win;
    oriel_wl_shm_buffer *sb = oriel_wl_shm_buffer_new(t->conn, 60, 40);
    if (!sb) return false;
    oriel_clear(oriel_wl_shm_pixbuf(sb), 0xff224466);
    oriel_wl_shm_commit(sb, oriel_wl_window_surface(win));
    pump_wl(t->comp, t->conn, 100);
    return true;
}

static void two_inst_teardown(two_inst *t)
{
    if (t->conn) oriel_wl_disconnect(t->conn);
    if (t->sink) oriel_session_destroy(t->sink);
    if (t->comp) oriel_comp_destroy(t->comp);
    memset(t, 0, sizeof(*t));
}

/* Fixed-limit removal + §3.1: frame requests are per connection with
 * no cap (the old file-scope FRAME_REQS[32] rejected request 33+ and
 * every connection in the process shared the table). */
static int frame40_fired;
static void on_frame40(void *ud)
{
    (void)ud;
    frame40_fired++;
}

/* §2.1 role-object destroy listeners. */
static int layer_role_destroyed_count, toplevel_role_destroyed_count;
static void on_layer_role_destroyed(oriel_listener *l, void *data)
{
    (void)l;
    CHECK(oriel_object_type_name(data) != NULL);
    CHECK(strcmp(oriel_object_type_name(data),
                 "oriel_layer_surface") == 0);
    layer_role_destroyed_count++;
}
static void on_toplevel_role_destroyed(oriel_listener *l, void *data)
{
    (void)l;
    CHECK(oriel_object_type_name(data) != NULL);
    CHECK(strcmp(oriel_object_type_name(data),
                 "oriel_toplevel") == 0);
    toplevel_role_destroyed_count++;
}

/* §6.1: a layer surface (the bar) reserves its exclusive zone on the
 * output; toplevels arrange in the REMAINING area; the zone is
 * released when the bar goes away. */
static void test_layer_zone_reserves(void)
{
    two_inst t = {0};
    if (!two_inst_setup(&t, "oriel-test-layer")) { CHECK(false); return; }
    oriel_output *o = oriel_session_primary_output(t.comp->session);
    CHECK(o != NULL);

    /* before: nothing reserved */
    oriel_output_reserved r0 = oriel_output_get_reserved(o);
    CHECK(r0.top == 0);

    /* a top bar: anchor TOP|LEFT|RIGHT, zone 24 */
    oriel_wl_window_info linfo = {
        .role = ORIEL_WL_ROLE_LAYER,
        .layer = ORIEL_WL_LAYER_TOP,
        .anchor = ORIEL_WL_ANCHOR_TOP | ORIEL_WL_ANCHOR_LEFT |
                  ORIEL_WL_ANCHOR_RIGHT,
        .height = 24,
        .exclusive_zone = 24,
        .title = "bar",
    };
    oriel_wl_window *bar = oriel_wl_window_new(t.conn, &linfo);
    CHECK(bar != NULL);
    oriel_wl_shm_buffer *lb = oriel_wl_shm_buffer_new(t.conn, 200, 24);
    CHECK(lb != NULL);
    oriel_clear(oriel_wl_shm_pixbuf(lb), 0xff334455);
    oriel_wl_shm_commit(lb, oriel_wl_window_surface(bar));
    pump_wl(t.comp, t.conn, 80);

    oriel_output_reserved r1 = oriel_output_get_reserved(o);
    CHECK(r1.top == 24);   /* the exclusive zone landed */

    /* the session surface is chrome: DOCK role, no workspace, at top */
    oriel_surface *chrome = NULL;
    for (oriel_surface *sf = oriel_session_first_surface(t.comp->session);
         sf; sf = oriel_session_next_surface(t.comp->session, sf)) {
        const oriel_surface_info *si = oriel_surface_get_info(sf);
        if (si && si->role == ORIEL_ROLE_DOCK) chrome = sf;
    }
    CHECK(chrome != NULL);
    if (chrome) {
        CHECK(oriel_surface_workspace(chrome) == NULL);
        const oriel_surface_info *ci = oriel_surface_get_info(chrome);
        CHECK(ci && ci->y == 0 && ci->h == 24 && ci->w == 200);
    }

    /* the toplevel re-tiles into the remaining area */
    oriel_session_arrange(t.comp->session);
    const oriel_surface_info *ti =
        oriel_surface_get_info(oriel_wl_window_surface(t.win)
                                   ? oriel_session_first_surface(
                                         t.comp->session)
                                   : NULL);
    (void)ti;
    /* walk the first NORMAL surface for the tile assertion */
    oriel_surface *norm = NULL;
    for (oriel_surface *sf = oriel_session_first_surface(t.comp->session);
         sf; sf = oriel_session_next_surface(t.comp->session, sf)) {
        const oriel_surface_info *si = oriel_surface_get_info(sf);
        if (si && si->role == ORIEL_ROLE_NORMAL) { norm = sf; break; }
    }
    CHECK(norm != NULL);
    if (norm) {
        const oriel_surface_info *ni = oriel_surface_get_info(norm);
        CHECK(ni && ni->y == 24);   /* tiles BELOW the bar */
        CHECK(ni && ni->h == 150 - 24);
    }

    /* §2.1 role objects: the layer chrome exposes its public shape */
    oriel_layer_surface *lobj = oriel_surface_layer(chrome);
    CHECK(lobj != NULL);
    if (lobj) {
        CHECK(oriel_layer_surface_output(lobj) == o);
        CHECK(oriel_layer_surface_layer(lobj) == ORIEL_WL_LAYER_TOP);
        CHECK(oriel_layer_surface_anchors(lobj) ==
              (ORIEL_WL_ANCHOR_TOP | ORIEL_WL_ANCHOR_LEFT |
               ORIEL_WL_ANCHOR_RIGHT));
        CHECK(oriel_layer_surface_exclusive_zone(lobj) == 24);
        CHECK(oriel_layer_surface_surface(lobj) == chrome);
    }
    layer_role_destroyed_count = 0;
    static oriel_listener ldl;
    ldl.notify = on_layer_role_destroyed;
    oriel_signal_add(oriel_layer_surface_destroy_signal(lobj), &ldl);

    /* the toplevel's role object + destroy signal */
    oriel_toplevel *tobj = oriel_surface_toplevel(norm);
    CHECK(tobj != NULL);
    CHECK(oriel_surface_role_kind(norm) == ORIEL_ROLE_KIND_TOPLEVEL);
    if (tobj) {
        CHECK(oriel_toplevel_surface(tobj) == norm);
        CHECK(oriel_toplevel_title(tobj) != NULL);
        int32_t mw = -1, mh = -1;
        oriel_toplevel_min_size(tobj, &mw, &mh);
    }
    toplevel_role_destroyed_count = 0;
    static oriel_listener tdl;
    tdl.notify = on_toplevel_role_destroyed;
    oriel_signal_add(oriel_toplevel_destroy_signal(tobj), &tdl);

    /* the bar dies: the zone is released */
    oriel_wl_window_destroy(bar);
    pump_wl(t.comp, t.conn, 80);
    CHECK(layer_role_destroyed_count == 1);   /* §2.1: signalled */
    oriel_output_reserved r2 = oriel_output_get_reserved(o);
    CHECK(r2.top == 0);
    oriel_session_arrange(t.comp->session);
    norm = NULL;
    for (oriel_surface *sf = oriel_session_first_surface(t.comp->session);
         sf; sf = oriel_session_next_surface(t.comp->session, sf)) {
        const oriel_surface_info *si = oriel_surface_get_info(sf);
        if (si && si->role == ORIEL_ROLE_NORMAL) { norm = sf; break; }
    }
    if (norm) {
        const oriel_surface_info *ni = oriel_surface_get_info(norm);
        CHECK(ni && ni->y == 0);   /* back to the full area */
    }
    two_inst_teardown(&t);
    CHECK(toplevel_role_destroyed_count == 1);   /* child-first */
}

static void test_frame_reqs_past_cap(void)
{
    two_inst a = {0};
    if (!two_inst_setup(&a, "oriel-test-frame40")) {
        CHECK(false);
        two_inst_teardown(&a);
        return;
    }
    /* 40 SIMULTANEOUS in-flight requests: nothing commits in between,
     * so nothing can complete early -- the old table said no at 33. */
    int ok = 0;
    for (int i = 0; i < 40; i++)
        if (oriel_wl_request_frame(oriel_wl_window_surface(a.win),
                                   on_frame40, NULL))
            ok++;
    CHECK(ok == 40);

    /* commit, then drive the compositor's frame pump: it completes
     * every pending frame callback (one done per callback). */
    frame40_fired = 0;
    oriel_wl_shm_buffer *sb = oriel_wl_shm_buffer_new(a.conn, 60, 40);
    CHECK(sb != NULL);
    if (sb) {
        oriel_clear(oriel_wl_shm_pixbuf(sb), 0xff335577);
        oriel_wl_shm_commit(sb, oriel_wl_window_surface(a.win));
    }
    for (int i = 0; i < 100 && frame40_fired < 40; i++) {
        oriel_comp_frame(a.comp);
        pump_wl(a.comp, a.conn, 10);
    }
    CHECK(frame40_fired == 40);
    two_inst_teardown(&a);
}

static void test_two_instances(void)
{
    two_inst a = {0}, b = {0};
    if (!two_inst_setup(&a, "oriel-test-two-a")) {
        CHECK(false);
        two_inst_teardown(&a);
        return;
    }
    if (!two_inst_setup(&b, "oriel-test-two-b")) {
        CHECK(false);
        two_inst_teardown(&a);
        two_inst_teardown(&b);
        return;
    }

    /* a key on compositor A reaches only connection A: two seats, two
     * inputdev paths, no shared state. */
    oriel_comp_key(a.comp, 30, true);
    oriel_comp_key(a.comp, 30, false);
    pump_wl(a.comp, a.conn, 100);
    pump_wl(b.comp, b.conn, 100);
    CHECK(a.got_key);
    CHECK(!b.got_key);

    /* and vice versa */
    b.got_key = false;
    a.got_key = false;
    oriel_comp_key(b.comp, 42, true);
    oriel_comp_key(b.comp, 42, false);
    pump_wl(a.comp, a.conn, 100);
    pump_wl(b.comp, b.conn, 100);
    CHECK(b.got_key);
    CHECK(!a.got_key);

    two_inst_teardown(&a);
    two_inst_teardown(&b);
}

static void test_evdev_convention(void)
{
    oriel_comp_config cfg = {0};
    cfg.mode = ORIEL_COMP_MODE_HEADLESS;
    cfg.width = 400;
    cfg.height = 300;
    cfg.socket_name = "oriel-test-evdev";
    oriel_comp *comp = oriel_comp_new(&cfg);
    if (!comp) { CHECK(false); return; }

    /* Toolkit client: session sink + seat + toplevel window. */
    oriel_session *sink = oriel_session_new(ORIEL_BACKEND_NONE);
    oriel_session_add_listener(sink, on_evdev_event, NULL);
    oriel_wl_conn *c = oriel_wl_connect(oriel_comp_socket(comp));
    if (!c) { CHECK(false); oriel_session_destroy(sink); oriel_comp_destroy(comp); return; }
    oriel_wl_conn_set_session(c, sink);
    oriel_listener wl_dl = { .notify = wl_sig_notify_fn };
    oriel_signal_add(oriel_wl_destroy_signal(c), &wl_dl);
    oriel_listener comp_dl = { .notify = comp_sig_notify };
    oriel_signal_add(oriel_comp_destroy_signal(comp), &comp_dl);
    /* Roadmap 'no stubs in public headers': the mode handler used to
     * be DECLARED with no implementation at all. */
    oriel_wl_set_output_mode_handler(c, on_outmode, NULL);
    oriel_wl_set_globals_handler(c, evdev_on_global, c);
    /* registry roundtrip first: globals must be bound before the seat
     * or a window can be created. */
    pump_wl(comp, c, 60);
    CHECK(oriel_wl_bind_seat(c));
    /* the headless comp announces its mode when wl_output binds */
    CHECK(outmode_rec.modes >= 1);
    CHECK(outmode_rec.w == 400 && outmode_rec.h == 300);

    oriel_wl_window_info info = {
        .role = ORIEL_WL_ROLE_TOPLEVEL,
        .width = 80, .height = 60,
        .title = "evdev-test",
    };
    oriel_wl_window *win = oriel_wl_window_new(c, &info);
    CHECK(win != NULL);
    if (!win) goto out;

    {   /* draw once so the surface maps and grabs keyboard focus */   /* draw once so the surface maps and grabs keyboard focus */
        oriel_wl_shm_buffer *sb = oriel_wl_shm_buffer_new(c, 80, 60);
        if (sb) {
            oriel_clear(oriel_wl_shm_pixbuf(sb), 0xff3366aa);
            oriel_wl_surface_set_opaque(oriel_wl_window_surface(win), 80, 60);
            oriel_wl_shm_commit(sb, oriel_wl_window_surface(win));
            pump_wl(comp, c, 100);
        } else {
            CHECK(false);
        }
    }

    /* evdev key 30 (KEY_A) down: keycode 30, keysym 'a'. */
    memset(&evdev_rec, 0, sizeof(evdev_rec));
    oriel_comp_key(comp, 30, true);
    pump_wl(comp, c, 100);
    CHECK(evdev_rec.got_key);
    CHECK(evdev_rec.keycode == 30);      /* raw evdev on every path */
    CHECK(evdev_rec.keysym == 'a');      /* off-by-8 used to report 'u' */
    CHECK(evdev_rec.down);

    /* Release it, then shift + 'a' -> 'A' with the modifier tracked. */
    memset(&evdev_rec, 0, sizeof(evdev_rec));
    oriel_comp_key(comp, 30, false);
    oriel_comp_key(comp, 42, true);      /* L shift */
    oriel_comp_key(comp, 30, true);
    pump_wl(comp, c, 300);
    CHECK(evdev_rec.got_key);
    CHECK(evdev_rec.keycode == 30);
    CHECK(evdev_rec.keysym == 'A');
    CHECK(evdev_rec.mods & ORIEL_MOD_SHIFT);

    oriel_comp_key(comp, 42, false);     /* shift up */
    oriel_comp_key(comp, 30, false);
    pump_wl(comp, c, 100);

out:
    oriel_wl_disconnect(c);
    oriel_session_destroy(sink);
    oriel_comp_destroy(comp);
    CHECK(wl_sig_seen == 1);
    CHECK(wl_sig_type && strcmp(wl_sig_type, "oriel_wl_conn") == 0);
    CHECK(comp_sig_seen == 1);
    CHECK(comp_sig_type && strcmp(comp_sig_type, "oriel_comp") == 0);
}

/* Roadmap 'SHM segment mode 0600' (audit B1) + keymap memfd leak
 * (audit C10): the window-buffer path skipped the fchmod the
 * screencopy path had, and the served keymap memfd did too -- memfd
 * defaults to 0777, visible through /proc.  After creating a toolkit
 * buffer, every memfd or /dev/shm fd the process holds must be 0600,
 * and every destroyed comp must have released its keymap memfd. */
static void test_shm_buffer_mode_0600(void)
{
    oriel_comp_config cfg = {0};
    cfg.mode = ORIEL_COMP_MODE_HEADLESS;
    cfg.width = 100;
    cfg.height = 100;
    cfg.socket_name = "oriel-test-shmmode";
    oriel_comp *comp = oriel_comp_new(&cfg);
    if (!comp) { CHECK(false); return; }
    oriel_wl_conn *c = oriel_wl_connect(oriel_comp_socket(comp));
    if (!c) { CHECK(false); oriel_comp_destroy(comp); return; }
    pump_wl(comp, c, 30);   /* registry roundtrip: wl_shm is announced */
    oriel_wl_shm_buffer *sb = oriel_wl_shm_buffer_new(c, 16, 16);
    CHECK(sb != NULL);

    DIR *d = opendir("/proc/self/fd");
    CHECK(d != NULL);
    int bad = 0, seen = 0, keymaps = 0;
    if (d) {
        struct dirent *de;
        while ((de = readdir(d))) {
            char *end;
            long fdnum = strtol(de->d_name, &end, 10);
            if (*end || fdnum < 0) continue;
            char link[64], target[192];
            snprintf(link, sizeof(link), "/proc/self/fd/%ld", fdnum);
            ssize_t n2 = readlink(link, target, sizeof(target) - 1);
            if (n2 <= 0) continue;
            target[n2] = '\0';
            if (strncmp(target, "/memfd:", 7) != 0 &&
                strncmp(target, "/dev/shm/", 9) != 0)
                continue;
            struct stat st;
            if (fstat((int)fdnum, &st) < 0) continue;
            seen++;
            if ((st.st_mode & 0777) != 0600) {
                printf("shm mode not 0600: fd %ld -> %s (%04o)\n",
                       fdnum, target, (unsigned)(st.st_mode & 0777));
                bad++;
            }
            if (strcmp(target, "/memfd:oriel-keymap (deleted)") == 0)
                keymaps++;
        }
        closedir(d);
    }
    CHECK(seen > 0);        /* the buffer's fd is there to inspect */
    CHECK(bad == 0);
    /* only THIS comp's keymap fd may remain: every earlier comp must
     * have released its keymap memfd in oriel_comp_destroy */
    CHECK(keymaps <= 1);
    oriel_wl_shm_buffer_destroy(sb);
    oriel_wl_disconnect(c);
    oriel_comp_destroy(comp);
}

/* Roadmap Phase 0: a client truncating its shm pool mid-session must
 * not SIGBUS the compositor: the composition read now runs inside the
 * wl_shm_buffer_begin/end_access pair, which maps zero pages over the
 * truncated region.  Without it, reading the first page of the mapping
 * after ftruncate(0) kills the process outright. */
static void test_shm_truncation(void)
{
    oriel_comp_config cfg = {0};
    cfg.mode = ORIEL_COMP_MODE_HEADLESS;
    cfg.width = 400;
    cfg.height = 300;
    cfg.socket_name = "oriel-test-shmcut";
    oriel_comp *comp = oriel_comp_new(&cfg);
    if (!comp) { CHECK(false); return; }
    oriel_session *s = oriel_comp_session(comp);

    cl.display = wl_display_connect(oriel_comp_socket(comp));
    if (!cl.display) { CHECK(false); oriel_comp_destroy(comp); return; }
    cl.registry = wl_display_get_registry(cl.display);
    wl_registry_add_listener(cl.registry, &client_registry_listener, NULL);
    pump_until(comp, NULL, 20);

    cl.surface = wl_compositor_create_surface(cl.compositor);
    cl.xdg_surface = xdg_wm_base_get_xdg_surface(cl.wm_base, cl.surface);
    cl.toplevel = xdg_surface_get_toplevel(cl.xdg_surface);
    xdg_toplevel_add_listener(cl.toplevel, &client_toplevel_listener, NULL);
    xdg_surface_add_listener(cl.xdg_surface, &client_xdg_surface_listener, NULL);
    wl_surface_commit(cl.surface);
    pump_until(comp, &cl.configured, 200);

    const int W = 100, H = 80;
    int stride = W * 4;
    int64_t sz = stride * H;
    char tmpl[] = "/tmp/oriel-shm-XXXXXX";
    int fd = mkstemp(tmpl);
    CHECK(ftruncate(fd, sz) == 0);
    struct wl_shm_pool *pool =
        wl_shm_create_pool(cl.shm, fd, (int32_t)sz);
    struct wl_buffer *buf =
        wl_shm_pool_create_buffer(pool, 0, W, H, stride,
                                  WL_SHM_FORMAT_ARGB8888);
    wl_surface_attach(cl.surface, buf, 0, 0);
    wl_surface_commit(cl.surface);
    unlink(tmpl);
    pump_until(comp, NULL, 20);
    CHECK(oriel_session_surface_count(s) == 1);

    /* THE BUG: pool file truncated under the compositor's mapping. */
    CHECK(ftruncate(fd, 0) == 0);
    oriel_comp_frame(comp);   /* reads the (now dead) mapping */
    CHECK(true);              /* reached: composition survived */
    /* A second frame must survive too (zero pages, stable). */
    oriel_comp_frame(comp);
    CHECK(true);

    wl_buffer_destroy(buf);
    wl_shm_pool_destroy(pool);
    close(fd);
    wl_display_disconnect(cl.display);
    if (cl.keymap_fd >= 0) close(cl.keymap_fd);
    memset(&cl, 0, sizeof(cl));
    cl.keymap_fd = -1;
    oriel_comp_destroy(comp);
}

/* Roadmap Phase 0: a client that binds wl_keyboard FIRST and then maps
 * a toplevel must receive wl_keyboard.enter (and subsequent keys) with
 * no workspace switch and no manual comp_seat_set_kb_focus -- the map
 * path itself drives focus through the visibility push.  Previously
 * add_surface defaulted visible=true without the backend op, so
 * set_visible (and the focus it grants) only ever ran on workspace
 * switches or manual calls. */
static void test_map_focus(void)
{
    oriel_comp_config cfg = {0};
    cfg.mode = ORIEL_COMP_MODE_HEADLESS;
    cfg.width = 400;
    cfg.height = 300;
    cfg.socket_name = "oriel-test-mapfocus";
    oriel_comp *comp = oriel_comp_new(&cfg);
    if (!comp) { CHECK(false); return; }
    oriel_session *s = oriel_comp_session(comp);

    cl.kb_key = -1;
    cl.display = wl_display_connect(oriel_comp_socket(comp));
    if (!cl.display) { CHECK(false); oriel_comp_destroy(comp); return; }
    cl.registry = wl_display_get_registry(cl.display);
    wl_registry_add_listener(cl.registry, &client_registry_listener, NULL);
    pump_until(comp, NULL, 20);

    /* 1. Bind wl_keyboard BEFORE any window exists. */
    struct wl_keyboard *kb = wl_seat_get_keyboard(cl.seat);
    wl_keyboard_add_listener(kb, &client_kb_listener, NULL);
    struct wl_pointer *ptr = wl_seat_get_pointer(cl.seat);
    if (ptr)
        wl_pointer_add_listener(ptr, &client_ptr_listener, NULL);
    pump_until(comp, NULL, 20);
    CHECK(cl.seat_caps);
    CHECK(cl.keymap_received);

    /* 2. Map a toplevel. */
    cl.surface = wl_compositor_create_surface(cl.compositor);
    cl.xdg_surface = xdg_wm_base_get_xdg_surface(cl.wm_base, cl.surface);
    cl.toplevel = xdg_surface_get_toplevel(cl.xdg_surface);
    xdg_toplevel_add_listener(cl.toplevel, &client_toplevel_listener, NULL);
    xdg_surface_add_listener(cl.xdg_surface, &client_xdg_surface_listener, NULL);
    wl_surface_commit(cl.surface);
    pump_until(comp, &cl.configured, 200);
    CHECK(cl.configured);

    const int W = 100, H = 80;
    int stride = W * 4;
    int64_t sz = stride * H;
    char tmpl[] = "/tmp/oriel-shm-XXXXXX";
    int fd = mkstemp(tmpl);
    CHECK(ftruncate(fd, sz) == 0);
    struct wl_shm_pool *pool =
        wl_shm_create_pool(cl.shm, fd, (int32_t)sz);
    struct wl_buffer *buf =
        wl_shm_pool_create_buffer(pool, 0, W, H, stride,
                                  WL_SHM_FORMAT_ARGB8888);
    wl_surface_attach(cl.surface, buf, 0, 0);
    wl_surface_commit(cl.surface);
    unlink(tmpl);
    pump_until(comp, NULL, 20);
    CHECK(oriel_session_surface_count(s) == 1);

    /* 3. The enter must arrive by itself: no workspace switch, no
     * manual comp_seat_set_kb_focus anywhere in this test. */
    pump_until(comp, &cl.kb_entered, 200);
    CHECK(cl.kb_entered);
    CHECK(cl.kb_enter_surface == wl_proxy_get_id((struct wl_proxy *)cl.surface));

    /* 4. Keys fed to the compositor reach the focused client. */
    oriel_comp_key(comp, 30, true);
    for (int i = 0; i < 200 && cl.kb_key < 0; i++)
        pump_once(comp);
    /* The wire carries RAW evdev keycodes (30 == KEY_A); see the
     * keycode-convention roadmap item. */
    CHECK(cl.kb_key == 30);   /* wire = raw evdev: the +8 for xkb
                                 lookups is the client's job (wayland.xml
                                 keymap_format xkb_v1) */
    CHECK(cl.kb_key_down);

    wl_buffer_destroy(buf);
    wl_shm_pool_destroy(pool);
    close(fd);
    wl_display_disconnect(cl.display);
    if (cl.keymap_fd >= 0) close(cl.keymap_fd);
    memset(&cl, 0, sizeof(cl));
    cl.keymap_fd = -1;
    oriel_comp_destroy(comp);
}

/* Roadmap Phase 0: 'evdev fallback handles absolute pointer input'.
 * Verified: the fallback used to apply ABS_X/Y as DELTAS (cx+px), so
 * the first absolute report teleported the pointer by the coordinate
 * value.  Absolute batches now SET the position. */
static void test_inputdev_abs_pointer(void)
{
    oriel_comp_config cfg = {0};
    cfg.mode = ORIEL_COMP_MODE_HEADLESS;
    cfg.width = 400;
    cfg.height = 300;
    oriel_comp *comp = oriel_comp_new(&cfg);
    if (!comp) { CHECK(false); return; }

    /* Simulate an absolute event batch: ABS_X=120, ABS_Y=90, SYN. */
    comp_inputdev d;
    memset(&d, 0, sizeof(d));
    d.comp = comp;
    d.px = 120;
    d.py = 90;
    d.batch_abs = true;
    comp_inputdev_syn(&d);
    int32_t x = -1, y = -1;
    oriel_comp_pointer_pos(comp, &x, &y);
    CHECK(x == 120);   /* SET, not cx+120 */
    CHECK(y == 90);
    CHECK(!d.batch_abs && d.px == 0 && d.py == 0);

    /* A relative batch is still a delta. */
    oriel_comp_pointer_motion(comp, 10, 10);
    d.px = 15;
    d.py = 5;
    d.batch_abs = false;
    comp_inputdev_syn(&d);
    oriel_comp_pointer_pos(comp, &x, &y);
    CHECK(x == 25);
    CHECK(y == 15);

    oriel_comp_destroy(comp);
}

/* Roadmap 'evdev fallback handles absolute pointer input' (audit
 * C5/C6): raw device units must be scaled onto the output -- a
 * 0..32767 tablet used as pixel coordinates puts the pointer
 * permanently off-screen -- and a touch contact must be delivered at
 * SYN_REPORT with the batch's position (the kernel reports ABS then
 * BTN_TOUCH mid-batch; emitting at BTN_TOUCH sent stale coordinates). */
static void test_inputdev_abs_scaling(void)
{
    oriel_comp_config cfg = {0};
    cfg.mode = ORIEL_COMP_MODE_HEADLESS;
    cfg.width = 400;
    cfg.height = 300;
    cfg.socket_name = "oriel-test-absscale";
    oriel_comp *comp = oriel_comp_new(&cfg);
    if (!comp) { CHECK(false); return; }
    oriel_session *s = oriel_comp_session(comp);

    cl.display = wl_display_connect(oriel_comp_socket(comp));
    if (!cl.display) { CHECK(false); oriel_comp_destroy(comp); return; }
    cl.registry = wl_display_get_registry(cl.display);
    wl_registry_add_listener(cl.registry, &client_registry_listener, NULL);
    pump_until(comp, NULL, 20);
    struct wl_touch *touch = wl_seat_get_touch(cl.seat);
    wl_touch_add_listener(touch, &client_touch_listener, NULL);
    cl.surface = wl_compositor_create_surface(cl.compositor);
    cl.xdg_surface = xdg_wm_base_get_xdg_surface(cl.wm_base, cl.surface);
    cl.toplevel = xdg_surface_get_toplevel(cl.xdg_surface);
    xdg_toplevel_add_listener(cl.toplevel, &client_toplevel_listener, NULL);
    xdg_surface_add_listener(cl.xdg_surface, &client_xdg_surface_listener,
                             NULL);
    wl_surface_commit(cl.surface);
    pump_until(comp, &cl.configured, 200);

    const int W = 100, H = 80;
    int stride = W * 4;
    int64_t sz = stride * H;
    char tmpl[] = "/tmp/oriel-abs-XXXXXX";
    int fd = mkstemp(tmpl);
    CHECK(ftruncate(fd, sz) == 0);
    struct wl_shm_pool *pool = wl_shm_create_pool(cl.shm, fd, (int32_t)sz);
    struct wl_buffer *buf =
        wl_shm_pool_create_buffer(pool, 0, W, H, stride,
                                  WL_SHM_FORMAT_ARGB8888);
    wl_surface_attach(cl.surface, buf, 0, 0);
    wl_surface_commit(cl.surface);
    unlink(tmpl);
    pump_until(comp, NULL, 20);
    CHECK(oriel_session_surface_count(s) == 1);

    /* A tablet batch: 0..32767 device units on a 400x300 output. */
    comp_inputdev d;
    memset(&d, 0, sizeof(d));
    d.comp = comp;
    d.bx_min = d.by_min = 0;
    d.bx_max = d.by_max = 32767;
    d.px = 16383;    /* middle of the tablet */
    d.py = 32767;    /* bottom edge */
    d.batch_abs = true;
    d.touch_pend = true;
    d.touch_down = true;
    d.touch_id = 7;
    comp_inputdev_syn(&d);
    int32_t x = -1, y = -1;
    oriel_comp_pointer_pos(comp, &x, &y);
    CHECK(x == 199);   /* scaled: 16383 * 399 / 32767 */
    CHECK(y == 299);   /* scaled: 32767 * 299 / 32767 */

    /* the touch contact was delivered AT SYN with the batch position */
    pump_until(comp, NULL, 30);
    CHECK(cl.touch_down);
    CHECK(cl.touch_id == 7);
    /* single window tiles to (0,0): surface-local == screen coords */
    CHECK(cl.touch_x == 199);
    CHECK(cl.touch_y == 299);

    /* past-the-edge reports clamp onto the output */
    memset(&d, 0, sizeof(d));
    d.comp = comp;
    d.bx_min = d.by_min = 0;
    d.bx_max = d.by_max = 32767;
    d.px = 40000;
    d.py = -50;
    d.batch_abs = true;
    comp_inputdev_syn(&d);
    oriel_comp_pointer_pos(comp, &x, &y);
    CHECK(x == 399);
    CHECK(y == 0);

    wl_buffer_destroy(buf);
    wl_shm_pool_destroy(pool);
    close(fd);
    wl_display_disconnect(cl.display);
    if (cl.keymap_fd >= 0) close(cl.keymap_fd);
    memset(&cl, 0, sizeof(cl));
    cl.keymap_fd = -1;
    oriel_comp_destroy(comp);
}

/* Roadmap Phase 0: 'libinput opens devices (currently none)'.  The
 * compositor loaded libinput but never created a context and never
 * added a device.  With a fake libinput (tests/fakeli/libinput.so.10,
 * dlopen'ed via LD_LIBRARY_PATH after a re-exec -- the .10 name is the
 * FIRST soname probed, so a real system libinput can never win) and a
 * fake input directory, the context creation, per-device add, fd query
 * and unref are all observable; real-device behaviour still needs real
 * hardware. */
static void run_inputdev_li_child(void)
{
    char tmpl[] = "/tmp/oriel-li-dev-XXXXXX";
    char *dir = mkdtemp(tmpl);
    if (!dir) { _exit(126); }
    char ev0[300], ev1[300], log[300];
    snprintf(ev0, sizeof(ev0), "%s/event0", dir);
    snprintf(ev1, sizeof(ev1), "%s/event1", dir);
    int fd0 = open(ev0, O_CREAT | O_WRONLY, 0644);
    int fd1 = open(ev1, O_CREAT | O_WRONLY, 0644);
    if (fd0 >= 0) close(fd0);
    if (fd1 >= 0) close(fd1);
    snprintf(log, sizeof(log), "/tmp/oriel-li-log-%ld", (long)getpid());
    unlink(log);

    pid_t pid = fork();
    if (pid == 0) {
        char self[512];
        ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
        if (n <= 0) _exit(126);
        self[n] = '\0';
        setenv("LD_LIBRARY_PATH", "tests/fakeli", 1);
        setenv("ORIEL_INPUT_DEV_DIR", dir, 1);
        setenv("ORIEL_LIBINPUT_LOG", log, 1);
        char *av[] = { self, "--inputdev-li-child", NULL };
        execv(self, av);
        _exit(127);
    }
    int st = 0;
    bool done = false;
    for (int i = 0; i < 300; i++) {
        if (waitpid(pid, &st, WNOHANG) == pid) { done = true; break; }
        usleep(10000);
    }
    if (!done) {
        kill(pid, SIGKILL);
        waitpid(pid, &st, 0);
        CHECK(false);
        unlink(log);
        return;
    }
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);

    /* the log proves the calls */
    char buf[2048] = { 0 };
    FILE *f = fopen(log, "r");
    if (f) {
        size_t rd = fread(buf, 1, sizeof(buf) - 1, f);
        buf[rd] = '\0';
        fclose(f);
    }
    CHECK(strstr(buf, "create\n") != NULL);
    CHECK(strstr(buf, "add:") != NULL);
    CHECK(strstr(buf, ev0) != NULL);
    CHECK(strstr(buf, ev1) != NULL);
    CHECK(strstr(buf, "getfd\n") != NULL);
    CHECK(strstr(buf, "unref\n") != NULL);

    unlink(log);
    unlink(ev0);
    unlink(ev1);
    rmdir(dir);
}

/* ---- raw-libwayland server driving the TOOLKIT (client side) -----------
 * The keycode convention's client half, tested WITHOUT Oriel's server:
 * a hand-rolled wl_seat/wl_keyboard server sends key 30 and the
 * toolkit must report keycode 30 (raw evdev) and keysym 'a'. */
static struct {
    int      n;
    uint32_t keycode;
    uint32_t keysym;
    bool     down;
} rawcli_rec;

static bool on_rawcli_event(oriel_session *s, const oriel_event *ev, void *ud)
{
    (void)s; (void)ud;
    if (ev->type == ORIEL_EV_KEY) {
        rawcli_rec.n++;
        rawcli_rec.keycode = ev->u.key.keycode;
        rawcli_rec.keysym = ev->u.key.keysym;
        rawcli_rec.down = ev->u.key.down;
    }
    return false;
}

static struct wl_resource *srv_kb_res;

static void srv_kb_release(struct wl_client *client, struct wl_resource *res)
{
    (void)client; (void)res;
}
static const struct wl_keyboard_interface srv_kb_impl = {
    .release = srv_kb_release,
};
static void srv_seat_get_pointer(struct wl_client *client,
                                 struct wl_resource *res, uint32_t id)
{
    (void)client;
    struct wl_resource *pr = wl_resource_create(
        client, &wl_pointer_interface, wl_resource_get_version(res), id);
    if (pr)
        wl_resource_set_implementation(pr, NULL, NULL, NULL);
}
static void srv_seat_get_touch(struct wl_client *client,
                               struct wl_resource *res, uint32_t id)
{
    (void)client;
    struct wl_resource *tr = wl_resource_create(
        client, &wl_touch_interface, wl_resource_get_version(res), id);
    if (tr)
        wl_resource_set_implementation(tr, NULL, NULL, NULL);
}
static void srv_seat_get_keyboard(struct wl_client *client,
                                  struct wl_resource *res, uint32_t id)
{
    (void)client;
    srv_kb_res = wl_resource_create(
        client, &wl_keyboard_interface, wl_resource_get_version(res), id);
    if (srv_kb_res)
        wl_resource_set_implementation(srv_kb_res, &srv_kb_impl, NULL, NULL);
}
static const struct wl_seat_interface srv_seat_impl = {
    .get_pointer = srv_seat_get_pointer,
    .get_keyboard = srv_seat_get_keyboard,
    .get_touch = srv_seat_get_touch,
};
static void srv_bind_seat(struct wl_client *client, void *data,
                          uint32_t version, uint32_t id)
{
    (void)data;
    struct wl_resource *res = wl_resource_create(
        client, &wl_seat_interface, version, id);
    if (!res)
        return;
    wl_resource_set_implementation(res, &srv_seat_impl, NULL, NULL);
    wl_seat_send_capabilities(res, WL_SEAT_CAPABILITY_KEYBOARD);
}

static void test_toolkit_keycode_raw_server(void)
{
    char sock[64];
    snprintf(sock, sizeof(sock), "/tmp/oriel-test-rawsrv-%ld", (long)getpid());
    unlink(sock);
    char sockname[48];
    snprintf(sockname, sizeof(sockname), "oriel-test-rawsrv-%ld", (long)getpid());

    struct wl_display *dpy = wl_display_create();
    if (!dpy || wl_display_add_socket(dpy, sockname) != 0) {
        CHECK(false);
        if (dpy)
            wl_display_destroy(dpy);
        return;
    }
    wl_global_create(dpy, &wl_seat_interface, 1, NULL, srv_bind_seat);
    struct wl_event_loop *eloop = wl_display_get_event_loop(dpy);

    oriel_session *sink = oriel_session_new(ORIEL_BACKEND_NONE);
    oriel_session_add_listener(sink, on_rawcli_event, NULL);
    oriel_wl_conn *c = oriel_wl_connect(sockname);
    if (!c) {
        CHECK(false);
        wl_display_destroy(dpy);
        oriel_session_destroy(sink);
        return;
    }
    oriel_wl_conn_set_session(c, sink);

    /* registry roundtrip, then bind the seat (the toolkit asks for the
     * keyboard only when told to). */
    for (int i = 0; i < 60; i++) {
        wl_event_loop_dispatch(eloop, 0);
        wl_display_flush_clients(dpy);
        oriel_wl_flush(c);
        struct pollfd pfd = { .fd = oriel_wl_fd(c), .events = POLLIN };
        poll(&pfd, 1, 0);
        if (pfd.revents & POLLIN)
            oriel_wl_dispatch(c);
    }
    CHECK(oriel_wl_bind_seat(c));
    for (int i = 0; i < 200 && !srv_kb_res; i++) {
        wl_event_loop_dispatch(eloop, 0);
        wl_display_flush_clients(dpy);
        oriel_wl_flush(c);
        struct pollfd pfd = { .fd = oriel_wl_fd(c), .events = POLLIN };
        poll(&pfd, 1, 0);
        if (pfd.revents & POLLIN)
            oriel_wl_dispatch(c);
    }
    CHECK(srv_kb_res != NULL);
    if (!srv_kb_res)
        goto out;

    /* KEY_A on the wire is the RAW evdev code 30 -- what a real host
     * (labwc, weston) sends: the protocol's keymap_format xkb_v1 note
     * says "to determine the xkb keycode, clients must add 8 to the
     * key event keycode", i.e. the +8 happens in the client's xkb
     * lookups, never on the wire.  The toolkit reports 30 + 'a'.
     * (audit C1, reverted: be5af32 wrongly moved the wire to 38.) */
    memset(&rawcli_rec, 0, sizeof(rawcli_rec));
    wl_keyboard_send_key(srv_kb_res, 1000, 0, 30,
                         WL_KEYBOARD_KEY_STATE_PRESSED);
    for (int i = 0; i < 100 && rawcli_rec.n == 0; i++) {
        wl_event_loop_dispatch(eloop, 0);
        wl_display_flush_clients(dpy);
        struct pollfd pfd = { .fd = oriel_wl_fd(c), .events = POLLIN };
        poll(&pfd, 1, 0);
        if (pfd.revents & POLLIN)
            oriel_wl_dispatch(c);
    }
    CHECK(rawcli_rec.n == 1);
    CHECK(rawcli_rec.keycode == 30);   /* raw evdev, no +/- 8 */
    CHECK(rawcli_rec.keysym == 'a');
    CHECK(rawcli_rec.down);

    /* release */
    rawcli_rec.n = 0;
    wl_keyboard_send_key(srv_kb_res, 1001, 0, 30,
                         WL_KEYBOARD_KEY_STATE_RELEASED);
    for (int i = 0; i < 100 && rawcli_rec.n == 0; i++) {
        wl_event_loop_dispatch(eloop, 0);
        wl_display_flush_clients(dpy);
        struct pollfd pfd = { .fd = oriel_wl_fd(c), .events = POLLIN };
        poll(&pfd, 1, 0);
        if (pfd.revents & POLLIN)
            oriel_wl_dispatch(c);
    }
    CHECK(rawcli_rec.n == 1);
    CHECK(!rawcli_rec.down);

out:
    oriel_wl_disconnect(c);
    srv_kb_res = NULL;
    wl_display_destroy(dpy);
    oriel_session_destroy(sink);
    unlink(sock);
}

/* Roadmap Phase 0: 'libinput keyboard, pointer motion, button and
 * scroll events become compositor input'.  The fake libinput
 * (libinput.so.10) plus fake_libinput_inject() drive real events
 * through the compositor's libinput path; the child checks keys and
 * buttons on the comp's session events, pointer motion through the
 * public position, and scroll through a raw-libwayland client's
 * wl_pointer.axis (15 pixels per wheel notch, evdev-compatible sign). */
static struct {
    int      keys;
    uint32_t key;
    bool     key_down;
    int      buttons;
    uint32_t button;
    bool     button_down;
} li_ev_rec;

static bool on_li_ev(oriel_session *s, const oriel_event *ev, void *ud)
{
    (void)s; (void)ud;
    if (ev->type == ORIEL_EV_KEY) {
        li_ev_rec.keys++;
        li_ev_rec.key = ev->u.key.keycode;
        li_ev_rec.key_down = ev->u.key.down;
    } else if (ev->type == ORIEL_EV_POINTER_BUTTON) {
        li_ev_rec.buttons++;
        li_ev_rec.button = ev->u.pointer.button;
        li_ev_rec.button_down = ev->u.pointer.down;
    }
    return false;
}

static int run_inputdev_events_child(void)
{
    /* The comp + fake libinput context are already up (main child
     * mode); this is driven from --inputdev-ev-child. */
    oriel_comp_config cfg = {0};
    cfg.mode = ORIEL_COMP_MODE_HEADLESS;
    cfg.width = 320;
    cfg.height = 240;
    cfg.socket_name = "oriel-test-liev";
    oriel_comp *comp = oriel_comp_new(&cfg);
    if (!comp)
        return 10;
    oriel_session *cs = oriel_comp_session(comp);
    oriel_session_add_listener(cs, on_li_ev, NULL);
    if (oriel_comp_inputdev_open(comp) < 0)
        return 11;   /* no fake context */

    /* the injection handle: dlopen the SAME DSO the compositor loaded
     * (cached by path -> shared globals). */
    void *fakeli = dlopen("libinput.so.10", RTLD_NOW | RTLD_LOCAL);
    if (!fakeli)
        fakeli = dlopen("tests/fakeli/libinput.so.10", RTLD_NOW | RTLD_LOCAL);
    if (!fakeli)
        return 12;
    int (*inject)(const char *);
    {
        void *p_ = dlsym(fakeli, "fake_libinput_inject");
        memcpy(&inject, &p_, sizeof(inject));
    }
    if (!inject)
        return 13;

    /* a raw client with a mapped surface: scroll and buttons land on
     * its wl_pointer once the compositor pointer is over the surface */
    if (cl.keymap_fd >= 0) close(cl.keymap_fd);
    memset(&cl, 0, sizeof(cl));
    cl.keymap_fd = -1;
    cl.kb_key = -1;
    cl.display = wl_display_connect(oriel_comp_socket(comp));
    if (!cl.display)
        return 14;
    cl.registry = wl_display_get_registry(cl.display);
    wl_registry_add_listener(cl.registry, &client_registry_listener, NULL);
    pump_until(comp, NULL, 30);
    if (!cl.seat || !cl.compositor || !cl.shm || !cl.wm_base)
        return 14;
    {
        struct wl_keyboard *kb = wl_seat_get_keyboard(cl.seat);
        wl_keyboard_add_listener(kb, &client_kb_listener, NULL);
        struct wl_pointer *ptr = wl_seat_get_pointer(cl.seat);
        wl_pointer_add_listener(ptr, &client_ptr_listener, NULL);
        struct wl_touch *touch = wl_seat_get_touch(cl.seat);
        wl_touch_add_listener(touch, &client_touch_listener, NULL);
        pump_until(comp, NULL, 20);

        cl.surface = wl_compositor_create_surface(cl.compositor);
        cl.xdg_surface = xdg_wm_base_get_xdg_surface(cl.wm_base, cl.surface);
        cl.toplevel = xdg_surface_get_toplevel(cl.xdg_surface);
        xdg_toplevel_add_listener(cl.toplevel, &client_toplevel_listener, NULL);
        xdg_surface_add_listener(cl.xdg_surface,
                                 &client_xdg_surface_listener, NULL);
        wl_surface_commit(cl.surface);
        pump_until(comp, &cl.configured, 200);

        const int W = 60, H = 40;
        int stride = W * 4;
        int64_t sz = stride * H;
        char tmpl[] = "/tmp/oriel-liev-shm-XXXXXX";
        int fd = mkstemp(tmpl);
        CHECK(ftruncate(fd, sz) == 0);
        struct wl_shm_pool *pool = wl_shm_create_pool(cl.shm, fd, (int32_t)sz);
        struct wl_buffer *buf = wl_shm_pool_create_buffer(
            pool, 0, W, H, stride, WL_SHM_FORMAT_ARGB8888);
        wl_surface_attach(cl.surface, buf, 0, 0);
        wl_surface_damage(cl.surface, 0, 0, W, H);
        wl_surface_commit(cl.surface);
        pump_until(comp, &cl.kb_entered, 300);
        if (!cl.kb_entered)
            return 15;   /* no map -> no focus */
    }
    oriel_comp_pointer_motion(comp, 20, 20);   /* over the surface */
    pump_until(comp, NULL, 20);

    /* 1. pointer motion: relative deltas through libinput */
    oriel_comp_pointer_motion(comp, 0, 0);
    inject("motion 25 15");
    for (int i = 0; i < 100; i++)
        pump_once(comp);
    {
        int32_t px = -1, py = -1;
        oriel_comp_pointer_pos(comp, &px, &py);
        if (px != 25 || py != 15)
            return 20;
    }
    inject("motion 5 5");
    for (int i = 0; i < 100; i++)
        pump_once(comp);
    {
        int32_t px = -1, py = -1;
        oriel_comp_pointer_pos(comp, &px, &py);
        if (px != 30 || py != 20)
            return 21;
    }

    /* 2. keyboard: raw evdev codes straight through */
    li_ev_rec.keys = 0;
    inject("key 30 1");
    for (int i = 0; i < 100 && li_ev_rec.keys == 0; i++)
        pump_once(comp);
    if (li_ev_rec.keys != 1 || li_ev_rec.key != 30 || !li_ev_rec.key_down)
        return 30;
    inject("key 30 0");
    for (int i = 0; i < 100 && li_ev_rec.keys == 1; i++)
        pump_once(comp);
    if (li_ev_rec.key != 30 || li_ev_rec.key_down)
        return 31;

    /* 3. button: evdev BTN_LEFT onto the session AND the client */
    li_ev_rec.buttons = 0;
    cl.ptr_button = -1;
    inject("button 272 1");
    for (int i = 0; i < 100 && li_ev_rec.buttons == 0; i++)
        pump_once(comp);
    if (li_ev_rec.buttons != 1 || li_ev_rec.button != 272 ||
        !li_ev_rec.button_down)
        return 40;
    if (cl.ptr_button != 272 || !cl.ptr_button_down)
        return 41;

    /* 4. scroll: 2 notches vertical -> -30 px on the client's axis */
    cl.ptr_axis = -1;
    cl.ptr_axis_value = 0;
    inject("scroll 2 0");
    for (int i = 0; i < 100 && cl.ptr_axis < 0; i++)
        pump_once(comp);
    if (cl.ptr_axis != (int)WL_POINTER_AXIS_VERTICAL_SCROLL ||
        cl.ptr_axis_value != -30)
        return 50;

    /* 5. absolute pointer: mm on the 100x100mm fake panel -> screen
     * position (50mm,40mm -> 160,96 on a 320x240 screen). */
    oriel_comp_pointer_motion(comp, 0, 0);
    inject("abs 50 40");
    for (int i = 0; i < 100; i++)
        pump_once(comp);
    {
        int32_t px = -1, py = -1;
        oriel_comp_pointer_pos(comp, &px, &py);
        if (px != 160 || py != 96)
            return 60;
    }

    /* 6. touch: down/motion/up with a slot, coordinates in range */
    memset(cl.tseq, 0, sizeof(cl.tseq));
    cl.tseq_n = 0;
    inject("touch down 1 25 20");
    inject("touch motion 1 30 25");
    inject("touch up 1 0 0");
    for (int i = 0; i < 200 && cl.tseq_n < 3; i++)
        pump_once(comp);
    if (cl.tseq_n != 3)
        return 70;
    if (cl.tseq[0] != 0 || cl.tseq_slot[0] != 1)
        return 71;
    if (cl.tseq_x[0] < 0 || cl.tseq_x[0] >= 320 ||
        cl.tseq_y[0] < 0 || cl.tseq_y[0] >= 240)
        return 72;
    if (cl.tseq[1] != 1 || cl.tseq_slot[1] != 1)
        return 73;
    if (cl.tseq[2] != 2 || cl.tseq_slot[2] != 1)
        return 74;

    oriel_comp_inputdev_close(comp);
    oriel_comp_destroy(comp);
    return 0;
}

int main(int argc, char **argv)
{
    cl.keymap_fd = -1;   /* static 0 would close stdin on first keymap */
    oriel_log_set_level(ORIEL_LOG_DEBUG);
    setenv("XDG_RUNTIME_DIR", "/tmp", 1);

    if (argc == 2 && strcmp(argv[1], "--inputdev-ev-child") == 0)
        _exit(run_inputdev_events_child());
    if (argc == 2 && strcmp(argv[1], "--rawsrv-child") == 0) {
        /* toolkit-seat state is per-process: run the raw-libwayland
         * server test isolated from the other toolkit users. */
        test_toolkit_keycode_raw_server();
        _exit(n_fail > 0 ? 1 : 0);
    }
    if (argc == 2 && strcmp(argv[1], "--inputdev-li-child") == 0) {
        oriel_comp_config cfg = {0};
        cfg.mode = ORIEL_COMP_MODE_HEADLESS;
        cfg.width = 320;
        cfg.height = 240;
        cfg.socket_name = "oriel-test-idev";
        oriel_comp *comp = oriel_comp_new(&cfg);
        if (!comp)
            _exit(1);
        int n = oriel_comp_inputdev_open(comp);
        if (n != 2)
            _exit(2);   /* both fake devices must be added */
        oriel_comp_inputdev_close(comp);
        oriel_comp_destroy(comp);
        _exit(0);
    }

    run_inputdev_li_child();

    /* libinput events -> compositor input (fake libinput, inject). */
    {
        char tmpl[] = "/tmp/oriel-li-dev-XXXXXX";
        char *dir = mkdtemp(tmpl);
        if (dir) {
            char ev0[300];
            snprintf(ev0, sizeof(ev0), "%s/event0", dir);
            int fd0 = open(ev0, O_CREAT | O_WRONLY, 0644);
            if (fd0 >= 0)
                close(fd0);
            char log[300];
            snprintf(log, sizeof(log), "/tmp/oriel-li-ev-%ld", (long)getpid());
            unlink(log);
            pid_t pid = fork();
            CHECK(pid >= 0);
            if (pid == 0) {
                char self[512];
                ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
                if (n <= 0)
                    _exit(126);
                self[n] = '\0';
                setenv("LD_LIBRARY_PATH", "tests/fakeli", 1);
                setenv("ORIEL_INPUT_DEV_DIR", dir, 1);
                setenv("ORIEL_LIBINPUT_LOG", log, 1);
                char *av[] = { self, "--inputdev-ev-child", NULL };
                execv(self, av);
                _exit(127);
            }
            int st = 0;
            bool done = false;
            for (int i = 0; i < 400; i++) {
                if (waitpid(pid, &st, WNOHANG) == pid) { done = true; break; }
                usleep(10000);
            }
            if (!done) {
                kill(pid, SIGKILL);
                waitpid(pid, &st, 0);
                CHECK(false);
            } else {
                CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
            }
            unlink(log);
            unlink(ev0);
            rmdir(dir);
        }
    }

    test_globals();
    test_xdg_toplevel();
    test_toplevel_state_requests();
    test_subsurface();
    test_kb_late_bind_no_cross_client();
    test_buffer_destroy_order();
    test_frame_callback_once();
    test_null_buffer_unmap();
    test_touch_surface_local();
    test_session_focus_moves_input();
    test_map_focus();
    test_inputdev_abs_pointer();
    test_inputdev_abs_scaling();
    test_nested_input();
    test_evdev_convention();
    test_two_instances();
    test_layer_zone_reserves();
    test_frame_reqs_past_cap();
    test_shm_buffer_mode_0600();
    test_shm_truncation();

    /* fork-isolated (toolkit seat state is process-wide). */
    {
        pid_t pid = fork();
        CHECK(pid >= 0);
        if (pid == 0) {
            char self[512];
            ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
            if (n <= 0)
                _exit(126);
            self[n] = '\0';
            char *av[] = { self, "--rawsrv-child", NULL };
            execv(self, av);
            _exit(127);
        }
        int st = 0;
        bool done = false;
        for (int i = 0; i < 300; i++) {
            if (waitpid(pid, &st, WNOHANG) == pid) { done = true; break; }
            usleep(10000);
        }
        if (!done) {
            kill(pid, SIGKILL);
            waitpid(pid, &st, 0);
            CHECK(false);
        } else {
            CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
        }
    }

    printf("test_comp: %d checks, %d failures\n", n_checks, n_fail);
    return n_fail ? 1 : 0;
}
