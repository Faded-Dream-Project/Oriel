/* Oriel Wayland compositor — nested mode (v0.4).
 *
 * The compositor runs as a client of a host Wayland compositor (weston,
 * labwc, sway...) through Oriel's own v0.3 client toolkit: composed
 * frames upload into the host window's wl_shm buffer, and host input
 * events feed the compositor's seat exactly like libinput would.
 *
 * This is the "render into a Wayland window" story from the roadmap,
 * and doubles as the migration path: orion-wl nested under a host
 * compositor behaves like an X window would under orion under Xvfb.
 */
#include "server_int.h"

#include <poll.h>
#include <string.h>
#include <stdlib.h>

#include "oriel/log.h"
#include "oriel/util.h"
#include "oriel/loop.h"
#include "oriel/event.h"
#include "oriel/wayland.h"

/* ---- frame upload ---------------------------------------------------------- */

/* One frame: compose, then present — via the optional EGL path when
 * the host supports it, else copied into the host window's shm buffer
 * and committed with damage. */
static void nested_upload_frame(oriel_comp *c)
{
    if (!c->host_window) return;
    void *surf = oriel_wl_window_surface(c->host_window);
    if (!surf) return;

    /* Runtime-optional GPU path (v0.4.1): only when libEGL exists and
     * the host window has an EGLSurface; falls back to wl_shm. */
    if (oriel_comp_egl_present(c))
        return;

    oriel_wl_shm_buffer *host_shm = c->host_shm;
    if (!host_shm) return;
    oriel_pixel_buffer *dst = oriel_wl_shm_pixbuf(host_shm);
    if (!dst || !c->fb) return;
    if (dst->width != c->fb->width || dst->height != c->fb->height) {
        /* Host resized the window: reallocate the upload buffer. */
        oriel_wl_shm_buffer_destroy(host_shm);
        c->host_shm = oriel_wl_shm_buffer_new(c->host_conn,
                                              c->fb->width, c->fb->height);
        if (!c->host_shm) return;
        dst = oriel_wl_shm_pixbuf(c->host_shm);
        if (!dst) return;
    }
    memcpy(dst->pixels, c->fb->pixels,
           c->fb->height * c->fb->stride);
    oriel_wl_shm_commit(host_shm, surf);
    /* The host sends nothing unprompted: without a flush this commit
     * (and the frame request that follows) would sit in the connection
     * buffer forever and the window would never map. */
    oriel_wl_flush(c->host_conn);
}

/* Frame callback from the host: we compose after the host's vblank. */
static void nested_host_frame(void *ud)
{
    oriel_comp *c = ud;
    oriel_comp_frame(c);           /* compose + frame_done to clients */
    nested_upload_frame(c);
    /* Ask for the next host frame. */
    oriel_wl_request_frame(oriel_wl_window_surface(c->host_window),
                           nested_host_frame, c);
}

/* ---- host input -> compositor seat --------------------------------------------- */

/* The host routes its input events into the nested compositor's session;
 * they arrive as ORIEL_EV_* through the client toolkit, exactly like a
 * native input backend. */
static bool nested_input_handler(oriel_session *s, const oriel_event *ev,
                                 void *ud)
{
    oriel_comp *c = ud;
    ORIEL_UNUSED(s);
    /* Skip the compositor's own input echo (oriel_comp_* feeding the
     * session so WM policy sees keys): bridging it back into
     * oriel_comp_* would re-enter this handler without end. */
    if (c->input_echo)
        return false;
    switch (ev->type) {
    case ORIEL_EV_KEY:
        oriel_comp_key(c, ev->u.key.keycode, ev->u.key.down);
        return true;
    case ORIEL_EV_POINTER_MOTION:
        oriel_comp_pointer_motion(c, ev->u.pointer.x, ev->u.pointer.y);
        return true;
    case ORIEL_EV_POINTER_BUTTON:
        oriel_comp_pointer_button(c, ev->u.pointer.button, ev->u.pointer.down);
        return true;
    default:
        return false;   /* SURFACE_GEOM (host resize) handled at upload */
    }
}

/* The client toolkit dispatches to ITS session (the host-facing one);
 * we bridge by watching the host socket directly. */
static void nested_host_readable(int fd, uint32_t revents, void *ud)
{
    oriel_comp *c = ud;
    ORIEL_UNUSED(fd);
    if (revents & (POLLHUP | POLLERR)) {
        oriel_error("comp: host compositor connection lost");
        oriel_session_stop(c->session);
        return;
    }
    oriel_wl_dispatch(c->host_conn);
    /* Handlers marshal new requests while dispatching (e.g. seat
     * capabilities -> get_keyboard).  wl_display_dispatch flushed
     * *before* reading, so without this flush those requests would sit
     * in the connection buffer until the host speaks unprompted -- and
     * the host speaks only in response to them. */
    oriel_wl_flush(c->host_conn);
}

/* ---- nested init ------------------------------------------------------------------ */

bool oriel_comp_nested(oriel_comp *c)
{
    return c ? c->nested : false;
}

struct oriel_wl_window *oriel_comp_host_window(oriel_comp *c)
{
    return c && c->nested ? c->host_window : NULL;
}

bool comp_nested_init(oriel_comp *c, const char *host_socket)
{
    if (!c) return false;
    const char *sock = host_socket && *host_socket
        ? host_socket : getenv("WAYLAND_DISPLAY");
    if (!sock || !*sock) {
        oriel_error("comp: nested mode needs WAYLAND_DISPLAY or host_socket");
        return false;
    }
    c->host_conn = oriel_wl_connect(sock);
    if (!c->host_conn) {
        oriel_error("comp: cannot connect to host compositor '%s'", sock);
        return false;
    }
    oriel_wl_conn_set_session(c->host_conn, c->session);
    if (oriel_wl_roundtrip(c->host_conn) < 0) {
        oriel_error("comp: host roundtrip failed");
        goto fail;
    }
    if (!oriel_wl_bind_seat(c->host_conn)) {
        oriel_error("comp: host has no wl_seat");
        goto fail;
    }

    oriel_wl_window_info info = {0};
    info.role = ORIEL_WL_ROLE_TOPLEVEL;
    info.width = c->out_w;
    info.height = c->out_h;
    info.title = "Oriel (nested)";
    info.app_id = "oriel.compositor";
    c->host_window = oriel_wl_window_new(c->host_conn, &info);
    if (!c->host_window) {
        oriel_error("comp: cannot create host window");
        goto fail;
    }

    /* Host-facing input bridge: host events become compositor input. */
    oriel_session_add_listener(c->session, nested_input_handler, c);

    c->host_shm = oriel_wl_shm_buffer_new(c->host_conn, c->out_w, c->out_h);
    if (!c->host_shm) {
        oriel_error("comp: cannot create host upload buffer");
        goto fail;
    }

    /* Watch the host socket on the compositor's loop. */
    c->host_watch = oriel_loop_watch_fd(c->loop, oriel_wl_fd(c->host_conn),
                                        POLLIN, nested_host_readable, c);
    c->nested = true;

    /* Draw the first frame and hook the host frame callback. */
    oriel_comp_frame(c);
    nested_upload_frame(c);
    oriel_wl_request_frame(oriel_wl_window_surface(c->host_window),
                           nested_host_frame, c);
    oriel_wl_flush(c->host_conn);   /* seat/window/commit requests out */
    oriel_info("comp: nested under host '%s' (%dx%d)", sock,
               c->out_w, c->out_h);
    return true;

fail:
    if (c->host_shm) {
        oriel_wl_shm_buffer_destroy(c->host_shm);
        c->host_shm = NULL;
    }
    if (c->host_window) {
        oriel_wl_window_destroy(c->host_window);
        c->host_window = NULL;
    }
    if (c->host_conn) {
        oriel_wl_disconnect(c->host_conn);
        c->host_conn = NULL;
    }
    return false;
}

void comp_nested_finish(oriel_comp *c)
{
    if (!c || !c->nested) return;
    if (c->host_watch) {
        oriel_loop_unwatch_fd(c->loop, c->host_watch);
        c->host_watch = 0;
    }
    if (c->host_shm) {
        oriel_wl_shm_buffer_destroy(c->host_shm);
        c->host_shm = NULL;
    }
    if (c->host_window) {
        oriel_wl_window_destroy(c->host_window);
        c->host_window = NULL;
    }
    if (c->host_conn) {
        oriel_wl_disconnect(c->host_conn);
        c->host_conn = NULL;
    }
    c->nested = false;
}
