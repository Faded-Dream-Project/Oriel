/* Oriel X11 backend — core connection, event translation, session glue.
 *
 * See include/oriel/x11.h for the design notes.  This file owns the
 * connection lifecycle, capability detection, event dispatch into
 * normalized oriel_event's and focus handling.
 */
#include "x11_int.h"
#include "render/gpu_int.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <poll.h>
#include <unistd.h>
#include <time.h>
#include <errno.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <X11/extensions/XShm.h>

#include "oriel/log.h"
#include "oriel/util.h"
#include "oriel/loop.h"

/* x11.c bottom: SHM segment teardown (defined near draw_buffer). */
static void shm_teardown(oriel_x11 *x);

/* ------------------------------------------------------------------------ */
/* Capability detection                                                       */
/* ------------------------------------------------------------------------ */

static void detect_caps(oriel_x11 *x)
{
    oriel_x11_caps *c = &x->caps;

    /* RandR */
    int err_base = 0, ev_base = 0;
    if (g_oriel_dyn.XRRQueryExtension && g_oriel_dyn.XRRQueryExtension(x->dpy, &err_base, &ev_base)) {
        int maj = 0, min = 0;
        if (g_oriel_dyn.XRRQueryVersion && g_oriel_dyn.XRRQueryVersion(x->dpy, &maj, &min)) {
            c->randr = true;
            c->randr_major = maj;
            c->randr_minor = min;
            x->randr_event_base = ev_base;
            oriel_debug("x11: RandR %d.%d (error base %d, event base %d)",
                        maj, min, err_base, ev_base);
        }
    }

    /* Xinerama (only interesting without RandR >= 1.2). */
    if (!c->randr && g_oriel_dyn.XineramaIsActive && g_oriel_dyn.XineramaIsActive(x->dpy))
        c->xinerama = true;

    /* MIT-SHM */
    if (g_oriel_dyn.XShmQueryExtension && g_oriel_dyn.XShmQueryExtension(x->dpy)) {
        int maj = 0, min = 0;
        Bool shared = False;
        if (g_oriel_dyn.XShmQueryVersion && g_oriel_dyn.XShmQueryVersion(x->dpy, &maj, &min, &shared))
            c->shm = shared != False;
    }

    /* XRender / GLX via plain Xlib calls. */
    {
        int evb = 0, errb = 0;
        c->render = XQueryExtension(x->dpy, "RENDER", &evb, &errb, &evb) != False;
    }
    c->glx = oriel_gpu_available(NULL);   /* §9: table probe */
    c->xkb = true;   /* core protocol on any modern server */
}

const oriel_x11_caps *oriel_x11_get_caps(const oriel_x11 *x)
{
    return x ? &x->caps : NULL;
}

/* ------------------------------------------------------------------------ */
/* Lifecycle                                                                  */
/* ------------------------------------------------------------------------ */

static void x11_obj_free(void *p) { free(p); }
static const oriel_object_type x11_type = { "oriel_x11", x11_obj_free };

/* §3.1/§9: the GL object is owned by the backend; the texture cache is
 * per instance (was a file-scope table). */
bool oriel_x11_gpu_init(oriel_x11 *x, XID window_id, int width, int height)
{
    if (!x || !window_id)
        return false;
    Display *dpy = oriel_x11_display(x);
    if (!dpy)
        return false;
    if (!x->gpu)
        x->gpu = oriel_gpu_new(x->obj.owner);
    return oriel_gl_init(dpy, (Window)window_id, width, height);
}

void oriel_x11_gpu_finish(oriel_x11 *x)
{
    if (!x) return;
    oriel_gpu_tex_drop_all(x->gpu);
    oriel_gl_finish();
    if (x->gpu) {
        oriel_gpu_destroy(x->gpu);
        x->gpu = NULL;
    }
}

oriel_gpu *oriel_x11_gpu(oriel_x11 *x)
{
    return x ? x->gpu : NULL;
}

oriel_x11 *oriel_x11_open(const char *display_name)
{
    oriel_x11 *x = oriel_xcalloc(1, sizeof(*x));
    oriel_object_init(&x->obj, &x11_type, NULL);
    x->decorations = false;   /* §3.1: per-backend, opt-in */

    oriel_dyn_init();

    Display *dpy = XOpenDisplay(display_name);
    if (!dpy) {
        oriel_error("x11: cannot open display '%s'",
                    display_name ? display_name : "(default)");
        free(x);
        return NULL;
    }
    x->dpy = dpy;
    x->screen = DefaultScreen(dpy);
    x->root = RootWindow(dpy, x->screen);
    x->fd = ConnectionNumber(dpy);
    x->wm_name = oriel_xstrdup("Oriel");
    oriel_list_init(&x->managed);
    x->by_window = oriel_map_new(ORIEL_MAP_U64);

    /* Intern atoms and detect capabilities up front; outputs are
     * detected at attach time (they populate the session graph). */
    oriel_x11_intern_atoms(x);
    detect_caps(x);
    return x;
}

oriel_signal *oriel_x11_destroy_signal(oriel_x11 *x)
{
    return x ? &x->obj.destroy : NULL;
}

void oriel_x11_close(oriel_x11 *x)
{
    if (!x) return;
    /* A second close is a no-op ONLY while the first destroy is still
     * deferred (inside a callback bracket / graveyard-pending): the
     * tombstone marks it and the object is still alive.  A close that
     * ran to completion at depth 0 freed the backend -- reusing the
     * pointer afterwards is a use-after-free, not a no-op. */
    if (x->obj.tombstoned) return;
    oriel_dispatch_ctx *owner = x->obj.owner;   /* §2.4: destroy began
        attached to this graph; the detach below ends membership but
        the FREE must still defer to the graph's flush when a callback
        is running (a destroy listener must not see the backend freed
        under it mid-callback). */
    oriel_object_begin_destroy(&x->obj);
    oriel_x11_gpu_finish(x);   /* §3.1: the backend's GL object dies with it */
    shm_teardown(x);
    if (x->tray) {
        oriel_x11_tray_destroy(x->tray);
        x->tray = NULL;
    }
    if (x->dnd) {
        oriel_x11_dnd_ctx_destroy(x->dnd);
        x->dnd = NULL;
    }
    if (x->clip) {
        oriel_x11_clip_destroy(x->clip);
        x->clip = NULL;
    }
    /* Free every managed window: closing with clients alive leaked
     * every oriel_xwin (audit D6).  Surfaces of a STILL-LIVE session
     * are removed from it; after a session destroy they are already
     * freed (win->surf NULLed at detach) and must not be touched.  No
     * DESTROY events are dispatched: the embedder is tearing down. */
    while (!oriel_list_empty(&x->managed)) {
        oriel_xwin *win =
            oriel_list_entry(x->managed.next, oriel_xwin, link);
        x11_drag_window_gone(x, win->xid);
        oriel_x11_ungrab_keys_on(x, win->xid);
        oriel_x11_decor_unframe(x, win);
        oriel_gpu_tex_cache_drop(x->gpu, (uint64_t)win->xid);
        oriel_list_unlink(&win->link);
        oriel_map_del_u64(x->by_window, (uint64_t)win->xid);
        if (win->title_font)
            oriel_x11_font_close(x, win->title_font);
        /* §2.1: the toplevel role dies with the window (child-first:
         * clear the link while the surface lives, signal, free). */
        if (win->toplevel) {
            if (win->surf) {
                win->surf->role_kind = 0;
                win->surf->role_obj = NULL;
                win->toplevel->sf = NULL;
            }
            if (!win->toplevel->obj.tombstoned) {
                win->toplevel->obj.tombstoned = true;
                oriel_signal_emit(&win->toplevel->obj.destroy,
                                  win->toplevel);
            }
            free(win->toplevel);
        }
        if (x->session && win->surf)
            oriel_session_remove_surface(x->session, win->surf);
        free(win);
    }
    if (x->session)
        oriel_x11_detach(x, x->session);
    if (x->dpy) {
        /* Return ownership of the root to the server (ICCCM 4.1.2.1... in
         * practice: ungrab everything we grabbed). */
        oriel_x11_ungrab_keys(x);
        XUngrabServer(x->dpy);
        XCloseDisplay(x->dpy);
    }
    oriel_map_free(x->by_window);
    free(x->wm_name);
    x->obj.owner = owner;   /* restore: see the capture at the top */
    oriel_object_release(&x->obj, &x->grave);
}


/* ------------------------------------------------------------------------ */
/* Session attach                                                              */
/* ------------------------------------------------------------------------ */

static void x11_fd_ready(int fd, uint32_t revents, void *ud)
{
    oriel_x11 *x = ud;
    ORIEL_UNUSED(fd);
    if (revents & (POLLHUP | POLLERR)) {
        oriel_error("x11: connection lost");
        if (x->session)
            oriel_session_stop(x->session);
        return;
    }
    oriel_x11_process_events(x);
}

void oriel_x11_detach(oriel_x11 *x, oriel_session *s);

/* Session-destroy hook: detach before the session's loop is freed. */
static void oriel_x11_teardown_hook(oriel_session *s)
{
    oriel_x11 *x = oriel_session_backend_priv(s);
    if (x && x->session == s)
        oriel_x11_detach(x, s);
}

void oriel_x11_detach(oriel_x11 *x, oriel_session *s)
{
    if (!x || !s || x->session != s)
        return;
    x->obj.owner = NULL;   /* standalone again: sync destroy (§2.5) */
    if (x->loop_watch) {
        oriel_loop_unwatch_fd(s->loop, x->loop_watch);
        x->loop_watch = 0;
    }
    /* The session's surfaces are freed at its destroy: drop every
     * back-pointer now, or later events on still-alive windows would
     * dereference freed memory (audit D6/D7). */
    oriel_list_link *it;
    oriel_list_foreach(&x->managed, it) {
        oriel_xwin *win = oriel_list_entry(it, oriel_xwin, link);
        win->surf = NULL;
    }
    x->session = NULL;
    oriel_session_set_backend_priv(s, NULL);
    oriel_session_set_teardown(s, NULL);
}

bool oriel_x11_attach(oriel_x11 *x, oriel_session *s)
{
    if (!x || !s || x->session)
        return false;
    if (s->backend != ORIEL_BACKEND_X11 && s->backend != ORIEL_BACKEND_AUTO)
        return false;   /* refused: the backend must NOT point its
                           owner at a session it never joined (the
                           ctx dies with that session; a later close
                           would read it) */

    if (s->backend == ORIEL_BACKEND_AUTO)
        s->backend = ORIEL_BACKEND_X11;

    detect_caps(x);

    /* ownership transfers: destroys defer to the session graph (§2.5).
     * Only now that the attach is certain. */
    x->obj.owner = &s->ctx;
    x->session = s;
    oriel_session_set_backend_priv(s, x);
    oriel_session_set_backend_ops(s, oriel_x11_backend_ops());
    oriel_session_set_teardown(s, oriel_x11_teardown_hook);

    /* Watch the X socket on the session loop. */
    x->loop_watch = oriel_loop_watch_fd(s->loop, x->fd, POLLIN, x11_fd_ready, x);

    /* Outputs now that the session exists, then watch for hotplug. */
    oriel_x11_detect_outputs(x);
    oriel_x11_watch_randr(x);
    x->xss_event_base = oriel_x11_watch_idle(x);
    {
        oriel_output *o;
        for (o = oriel_session_first_output(s); o;
             o = oriel_session_next_output(s, o)) {
            oriel_event e = { .type = ORIEL_EV_OUTPUT_ADD,
                              .output = oriel_output_id(o) };
            oriel_session_dispatch(s, &e);
        }
    }

    /* Existing windows (WM restart friendliness). */
    oriel_x11_scan_windows(x, s);

    /* EWMH presence. */
    oriel_x11_set_wm_name(x, x->wm_name);
    oriel_x11_set_supported(x);
    return true;
}

Display *oriel_x11_display(const oriel_x11 *x)
{
    return x ? x->dpy : NULL;
}

int oriel_x11_fd(const oriel_x11 *x)
{
    return x ? x->fd : -1;
}

const oriel_x11_atoms *oriel_x11_get_atoms(const oriel_x11 *x)
{
    return x ? &x->atoms : NULL;
}

/* ------------------------------------------------------------------------ */
/* WM ownership                                                                */
/* ------------------------------------------------------------------------ */

void oriel_x11_set_wm_name(oriel_x11 *x, const char *name)
{
    if (!x) return;
    if (name && name != x->wm_name) {
        char *copy = oriel_xstrdup(name);   /* copy BEFORE freeing the old */
        free(x->wm_name);
        x->wm_name = copy;
    }
    const char *wm = x->wm_name ? x->wm_name : "Oriel";
    /* _NET_SUPPORTING_WM_CHECK window: a child of root we own. */
    Window check = XCreateSimpleWindow(x->dpy, x->root, -100, -100, 1, 1, 0, 0, 0);
    Atom check_atom = x->atoms.net_supporting_wm_check;
    Atom name_atom  = x->atoms.net_wm_name;
    XChangeProperty(x->dpy, check, check_atom, XA_WINDOW, 32, PropModeReplace,
                    (unsigned char *)&check, 1);
    XChangeProperty(x->dpy, check, name_atom, x->atoms.utf8_string, 8, PropModeReplace,
                    (unsigned char *)wm, (int)strlen(wm));
    XChangeProperty(x->dpy, x->root, check_atom, XA_WINDOW, 32, PropModeReplace,
                    (unsigned char *)&check, 1);
}

/* Xlib error trap: record whether the trapped request failed. */
/* §3.2: Xlib's error handler is per-process, not per-Display, so a
 * trapping backend cannot keep its flag in the instance.  A small
 * depth-counted trap stack keeps simultaneous traps (two backends)
 * correct: every trap has its own failure flag, and a matched pop
 * restores the handler that was installed when IT was pushed instead
 * of assuming the default. */
#define X11_TRAP_MAX 8
static int (*g_trap_prev[X11_TRAP_MAX])(Display *, XErrorEvent *);
static Bool g_trap_failed[X11_TRAP_MAX];
static int g_trap_depth;

static int trap_error_handler(Display *dpy, XErrorEvent *eev)
{
    ORIEL_UNUSED(dpy);
    ORIEL_UNUSED(eev);
    if (g_trap_depth > 0)
        g_trap_failed[g_trap_depth - 1] = True;
    return 0;
}

static void x11_trap_push(void)
{
    if (g_trap_depth >= X11_TRAP_MAX)
        return;   /* nested too deep: reuse the innermost slot */
    g_trap_prev[g_trap_depth] = XSetErrorHandler(trap_error_handler);
    g_trap_failed[g_trap_depth] = False;
    g_trap_depth++;
}

static Bool x11_trap_pop(void)
{
    if (g_trap_depth <= 0)
        return False;
    g_trap_depth--;
    XSetErrorHandler(g_trap_prev[g_trap_depth]);
    return g_trap_failed[g_trap_depth];
}

/* Permanent Xlib error handler: WM-style errors (button/key grab races
 * with other clients, BadMatch on unmap timing) are logged and ignored.
 * A display-server library must not die because a grab lost a race. */
static int oriel_x11_error_handler(Display *dpy, XErrorEvent *eev)
{
    ORIEL_UNUSED(dpy);
    if (oriel_log_wants(ORIEL_LOG_DEBUG)) {
        char desc[64];
        XGetErrorText(eev->display, eev->error_code, desc, sizeof(desc));
        oriel_debug("x11: ignored X error %d (%s) on request %d",
                    eev->error_code, desc, eev->request_code);
    }
    return 0;
}

bool oriel_x11_redirect_root(oriel_x11 *x)
{
    if (!x) return false;

    /* Claim SubstructureRedirect on the root.  X delivers a BadAccess
     * error if another WM already owns it — the classic single-owner test. */
    XSetWindowAttributes attrs;
    attrs.event_mask = SubstructureRedirectMask | SubstructureNotifyMask |
                       StructureNotifyMask | PropertyChangeMask |
                       EnterWindowMask | FocusChangeMask;

    XSync(x->dpy, False);
    x11_trap_push();
    XChangeWindowAttributes(x->dpy, x->root, CWEventMask, &attrs);
    XSync(x->dpy, False);
    if (x11_trap_pop()) {
        oriel_error("x11: another window manager already owns the root");
        return false;
    }
    x->have_redirect = true;
    /* From here on, transient grab races are logged, never fatal. */
    XSetErrorHandler(oriel_x11_error_handler);
    return true;
}

/* ---- ICCCM 4.3: the WM_S<screen> manager selection ------------------ */

bool oriel_x11_take_wm_selection(oriel_x11 *x)
{
    if (!x) return false;
    if (!x->wm_selection) {
        char name[16];
        snprintf(name, sizeof(name), "WM_S%d", x->screen);
        x->wm_selection = XInternAtom(x->dpy, name, False);
    }
    if (!x->wm_sel_win) {
        /* A dedicated invisible window owns the selection: taking it
         * from another WM is observable (SelectionClear to the old
         * owner) without touching any client window. */
        x->wm_sel_win = XCreateSimpleWindow(x->dpy, x->root,
                                            -1, -1, 1, 1, 0, 0, 0);
        XSelectInput(x->dpy, x->wm_sel_win, StructureNotifyMask);
    }
    /* CurrentTime, deliberately: XSetSelectionOwner ignores a
     * request whose timestamp is EARLIER than the current owner's
     * acquisition, and a stale tracked timestamp would silently lose
     * a --replace takeover (found re-taking after a usurper: the
     * server kept the usurper's ownership).  CurrentTime is
     * interpreted as the current server time and never loses. */
    XSetSelectionOwner(x->dpy, x->wm_selection, x->wm_sel_win,
                       CurrentTime);
    if (XGetSelectionOwner(x->dpy, x->wm_selection) != x->wm_sel_win)
        return false;
    /* MANAGER broadcast (ICCCM 2.8 + 4.3): the root tells everyone a
     * new selection owner is up -- data.l[0]=timestamp, l[1]=the
     * selection atom, l[2]=the owner window. */
    XClientMessageEvent m = {0};
    m.type = ClientMessage;
    m.window = x->root;
    m.message_type = x->atoms.manager_atom;
    m.format = 32;
    m.data.l[0] = (long)(x->last_event_time ? (Time)x->last_event_time
                                            : CurrentTime);
    m.data.l[1] = (long)x->wm_selection;
    m.data.l[2] = (long)x->wm_sel_win;
    XSendEvent(x->dpy, x->root, False, StructureNotifyMask |
               SubstructureNotifyMask, (XEvent *)&m);
    XFlush(x->dpy);
    return true;
}

bool oriel_x11_wm_selection_held(oriel_x11 *x)
{
    if (!x) return false;
    if (!x->wm_selection) {
        char name[16];
        snprintf(name, sizeof(name), "WM_S%d", x->screen);
        x->wm_selection = XInternAtom(x->dpy, name, False);
    }
    return XGetSelectionOwner(x->dpy, x->wm_selection) != None;
}

bool oriel_x11_replace_wm(oriel_x11 *x)
{
    if (!x) return false;
    if (!oriel_x11_wm_selection_held(x)) {
        oriel_error("x11: --replace but no WM holds the manager "
                    "selection (nothing to take over from)");
        return false;
    }
    /* The forcible take: the old WM receives SelectionClear. */
    if (!oriel_x11_take_wm_selection(x)) {
        oriel_error("x11: --replace could not take the manager "
                    "selection");
        return false;
    }
    /* Bounded wait for the old WM to process SelectionClear and drop
     * SubstructureRedirect; then the redirect below succeeds. */
    XSetWindowAttributes attrs;
    attrs.event_mask = SubstructureRedirectMask | SubstructureNotifyMask |
                       StructureNotifyMask | PropertyChangeMask |
                       EnterWindowMask | FocusChangeMask;
    for (int i = 0; i < 50; i++) {   /* ~5 s */
        XSync(x->dpy, False);
        x11_trap_push();
        XChangeWindowAttributes(x->dpy, x->root, CWEventMask, &attrs);
        XSync(x->dpy, False);
        if (!x11_trap_pop()) {
            x->have_redirect = true;
            XSetErrorHandler(oriel_x11_error_handler);
            oriel_info("x11: --replace: the previous WM let go of "
                       "the root; we own it now");
            return true;
        }
        struct timespec ts = { .tv_nsec = 100 * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
    oriel_error("x11: --replace: the previous WM never released the "
                "root redirect");
    return false;
}

/* ------------------------------------------------------------------------ */
/* Event processing                                                            */
/* ------------------------------------------------------------------------ */

void oriel_x11_process_events(oriel_x11 *x)
{
    if (!x || !x->dpy) return;
    while (XPending(x->dpy)) {
        XEvent ev;
        XNextEvent(x->dpy, &ev);
        oriel_x11_handle_event(x, &ev);
    }
}

/* Focused window bookkeeping (simple focus order: latest focused on top). */
void oriel_x11_focus_window(oriel_x11 *x, XID window)
{
    if (!x || !window) return;
    oriel_xwin *w = oriel_x11_find_win(x, (Window)window);
    if (!w) return;
    /* XSetInputFocus requires a viewable window; focusing a still-
     * unmapped one is a BadMatch.  Focus lands on MapNotify instead. */
    XWindowAttributes wa;
    if (!XGetWindowAttributes(x->dpy, (Window)window, &wa) ||
        wa.map_state != IsViewable) {
        x->focus_pending = (Window)window;
        return;
    }
    if (x->session) {
        /* Bring to front of the session focus order and notify. */
        oriel_session_focus_surface(x->session, w->surf);
        oriel_event e = {
            .type = ORIEL_EV_FOCUS_IN,
            .surface = (oriel_surface_id)w->xid,
            .output = 0,
        };
        oriel_session_dispatch(x->session, &e);
    }
    oriel_x11_set_active_window(x, (Window)window);
    /* ICCCM 4.1.7 focus models -- shared helper in window.c.  With a
     * session attached the focus_surface call above already ran them
     * through the glue op; apply directly only on a bare backend. */
    if (!x->session)
        oriel_x11_apply_focus(x, w);
}

void oriel_x11_focus_none(oriel_x11 *x)
{
    if (!x) return;
    XSetInputFocus(x->dpy, x->root, RevertToPointerRoot, CurrentTime);
    oriel_x11_set_active_window(x, None);
    /* ICCCM 4.1.8: with nobody focused, the screen's default
     * colormap belongs on top. */
    XInstallColormap(x->dpy, DefaultColormap(x->dpy, x->screen));
}

XID oriel_x11_active_window(oriel_x11 *x)
{
    if (!x) return 0;
    Atom actual;
    int fmt;
    unsigned long n, left;
    unsigned char *data = NULL;
    XID result = 0;
    if (XGetWindowProperty(x->dpy, x->root, x->atoms.net_active_window,
                           0, 1, False, XA_WINDOW, &actual, &fmt,
                           &n, &left, &data) == Success && data) {
        if (n > 0)
            result = ((XID *)data)[0];
        XFree(data);
    }
    return result;
}

/* ------------------------------------------------------------------------ */
/* Key grabs                                                                   */
/* ------------------------------------------------------------------------ */

bool oriel_x11_grab_key(oriel_x11 *x, uint32_t mods, uint32_t keysym)
{
    if (!x || !keysym) return false;
    /* Fixed-limit removal: the table used to cap at 64 grabs. */
    x->grabbed_keysyms = oriel_xrealloc(x->grabbed_keysyms,
                                        (x->ngrabbed + 1) * sizeof(KeySym));
    x->grabbed_mods = oriel_xrealloc(x->grabbed_mods,
                                     (x->ngrabbed + 1) * sizeof(uint32_t));
    KeyCode code = XKeysymToKeycode(x->dpy, (KeySym)keysym);
    if (!code) return false;
    /* Grab every modifier combination that might be pressed alongside. */
    static const unsigned int lock_masks[] = { 0, LockMask, Mod2Mask, Mod2Mask | LockMask };
    for (size_t i = 0; i < ORIEL_ARRAY_LEN(lock_masks); i++) {
        XGrabKey(x->dpy, code, mods | lock_masks[i], x->root, True,
                 GrabModeAsync, GrabModeAsync);
    }
    x->grabbed_keysyms[x->ngrabbed] = (KeySym)keysym;
    x->grabbed_mods[x->ngrabbed] = mods;
    x->ngrabbed++;
    return true;
}

void oriel_x11_ungrab_keys(oriel_x11 *x)
{
    if (!x) return;
    for (size_t i = 0; i < x->ngrabbed; i++) {
        KeyCode code = XKeysymToKeycode(x->dpy, x->grabbed_keysyms[i]);
        if (code)
            XUngrabKey(x->dpy, code, AnyModifier, x->root);
    }
    x->ngrabbed = 0;
    x->ngrabbed = 0;
    free(x->grabbed_keysyms);
    free(x->grabbed_mods);
    x->grabbed_keysyms = NULL;
    x->grabbed_mods = NULL;
}

uint32_t oriel_x11_get_modifiers(oriel_x11 *x)
{
    Window root_ret, child_ret;
    int rx, ry, wx, wy;
    unsigned int state = 0;
    if (XQueryPointer(x->dpy, x->root, &root_ret, &child_ret,
                      &rx, &ry, &wx, &wy, &state) == False)
        return 0;
    return oriel_x11_xstate_to_mods(x, state);
}

bool oriel_x11_get_pointer(oriel_x11 *x, int *x_out, int *y_out)
{
    if (!x) return false;
    Window root_ret, child_ret;
    int rx, ry, wx, wy;
    unsigned int state = 0;
    if (XQueryPointer(x->dpy, x->root, &root_ret, &child_ret,
                      &rx, &ry, &wx, &wy, &state) == False)
        return false;
    if (x_out) *x_out = rx;
    if (y_out) *y_out = ry;
    return true;
}

/* ------------------------------------------------------------------------ */
/* Pointer                                                                     */
/* ------------------------------------------------------------------------ */

void oriel_x11_warp_pointer(oriel_x11 *x, int px, int py)
{
    if (!x) return;
    XWarpPointer(x->dpy, None, x->root, 0, 0, 0, 0, px, py);
}

void oriel_x11_warp_to_window_center(oriel_x11 *x, XID window, int w, int h)
{
    if (!x) return;
    oriel_xwin *win = oriel_x11_find_win(x, (Window)window);
    if (!win) return;
    int cx = win->surf ? 0 : 0;
    ORIEL_UNUSED(cx);
    /* Use current geometry from the session surface. */
    const oriel_surface_info *si = win->surf ? oriel_surface_get_info(win->surf) : NULL;
    if (!si) return;
    int ww = w > 0 ? w : si->w;
    int wh = h > 0 ? h : si->h;
    XWarpPointer(x->dpy, None, (Window)window, 0, 0, 0, 0, ww / 2, wh / 2);
}

/* ------------------------------------------------------------------------ */
/* Software pixel upload                                                        */
/* ------------------------------------------------------------------------ */

/* §3.1: the draw-path SHM segment is per backend (x->shm), resized on
 * demand; two backends never share a segment. */
static void shm_teardown(oriel_x11 *x)
{
    if (x->shm.img) {
        XDestroyImage(x->shm.img);   /* frees img->data (the shm block) */
        x->shm.img = NULL;
    }
    if (x->shm.attached) {
        g_oriel_dyn.XShmDetach(x->dpy, &x->shm.seg);
        x->shm.attached = false;
    }
    if (x->shm.seg.shmaddr != (void *)-1 && x->shm.seg.shmaddr) {
        shmdt(x->shm.seg.shmaddr);
        x->shm.seg.shmaddr = (void *)-1;
    }
    x->shm.capacity = 0;
    x->shm.last_w = x->shm.last_h = 0;
}

bool oriel_x11_draw_buffer(oriel_x11 *x, XID window, void *gc_v,
                           const oriel_pixel_buffer *b,
                           int dst_x, int dst_y)
{
    if (!x || !b || !b->pixels) return false;
    Window w = (Window)window;
    GC gc = (GC)gc_v;
    if (!gc) {
        if (!x->gc)
            x->gc = XCreateGC(x->dpy, w, 0, NULL);
        gc = x->gc;
    }

    /* --- MIT-SHM fast path ------------------------------------------------ */
    if (x->caps.shm && g_oriel_dyn.XShmPutImage && g_oriel_dyn.XShmCreateImage) {
        size_t need = b->stride * (size_t)(b->height > 0 ? b->height : 1);
        if (need > x->shm.capacity) {
            shm_teardown(x);
            x->shm.capacity = need + (need >> 1);   /* 1.5x growth headroom */
            int id = shmget(IPC_PRIVATE, x->shm.capacity, IPC_CREAT | 0777);
            if (id < 0) {
                x->shm.capacity = 0;
                goto fallback;   /* no shm available this boot */
            }
            x->shm.seg.shmid = id;
            x->shm.seg.shmaddr = shmat(id, NULL, 0);
            if (x->shm.seg.shmaddr == (void *)-1) {
                shmctl(id, IPC_RMID, NULL);
                x->shm.capacity = 0;
                goto fallback;
            }
            x->shm.seg.readOnly = False;
            if (!g_oriel_dyn.XShmAttach(x->dpy, &x->shm.seg)) {
                shmdt(x->shm.seg.shmaddr);
                shmctl(id, IPC_RMID, NULL);
                x->shm.seg.shmaddr = (void *)-1;
                x->shm.capacity = 0;
                goto fallback;
            }
            x->shm.attached = true;
            shmctl(id, IPC_RMID, NULL);   /* auto-remove on detach */
        }
        if (x->shm.last_w != (int)b->width || x->shm.last_h != (int)b->height || !x->shm.img) {
            if (x->shm.img)
                XDestroyImage(x->shm.img);
            x->shm.img = g_oriel_dyn.XShmCreateImage(
                x->dpy, DefaultVisual(x->dpy, x->screen),
                DefaultDepth(x->dpy, x->screen), ZPixmap,
                (char *)x->shm.seg.shmaddr, &x->shm.seg,
                (unsigned)b->width, (unsigned)b->height);
            if (!x->shm.img) {
                shm_teardown(x);
                goto fallback;
            }
            x->shm.last_w = (int)b->width;
            x->shm.last_h = (int)b->height;
        }
        memcpy(x->shm.seg.shmaddr, b->pixels, b->stride * (size_t)b->height);
        g_oriel_dyn.XShmPutImage(x->dpy, w, gc, x->shm.img,
                                 0, 0, dst_x, dst_y,
                                 (unsigned)b->width, (unsigned)b->height, False);
        return true;
    }
fallback:;
    /* Build an XImage wrapping the pixbuf (no copy, ZPixmap native order).
     * The depth must match the window; for standard 24-bit TrueColor
     * visuals with 32bpp storage this is a straight byte-for-byte upload. */
    XImage *img = XCreateImage(x->dpy, DefaultVisual(x->dpy, x->screen),
                               DefaultDepth(x->dpy, x->screen), ZPixmap, 0,
                               (char *)b->pixels, (unsigned)b->width, (unsigned)b->height,
                               32, (int)b->stride);
    if (!img)
        return false;
    /* XDestroyImage frees the pixel data it was given (ours!), so mark
     * the pixbuf as not-owned before destroying, or copy the data instead.
     * We take the simple, always-correct route: byte-copy into img. */
    XPutImage(x->dpy, w, gc, img, 0, 0, dst_x, dst_y,
              (unsigned)b->width, (unsigned)b->height);
    img->data = NULL;   /* prevent XDestroyImage from freeing b->pixels */
    XDestroyImage(img);
    return true;
}

/* ------------------------------------------------------------------------ */
/* Event translation into normalized oriel_event's                            */
/* ------------------------------------------------------------------------ */

/* ICCCM 4.1.4 iconify/restore (audit D2): the WM hides the window,
 * keeps it managed, sets WM_STATE=IconicState and tells the session
 * through a HIDDEN state event; restore remaps and lets the MapNotify
 * flow do the rest (visibility, focus, WM_STATE). */
void x11_iconify_win(oriel_x11 *x, oriel_xwin *win)
{
    if (!win || !win->mapped) return;
    win->wm_unmapping = true;   /* our own unmap: not a withdraw */
    XUnmapWindow(x->dpy, win->xid);
    win->mapped = false;
    x11_set_wm_state(x, win, IconicState);
    if (win->surf) {
        win->surf->info.hidden = true;
        if (x->session) {
            oriel_event e = {
                .type = ORIEL_EV_SURFACE_STATE,
                .surface = (oriel_surface_id)win->xid,
                .u.state.flags = ORIEL_STATE_HIDDEN,
            };
            oriel_session_dispatch(x->session, &e);
        }
    }
    oriel_info("x11: iconified 0x%lx on request", win->xid);
}

void x11_restore_win(oriel_x11 *x, oriel_xwin *win)
{
    if (!win || win->mapped) return;
    XMapWindow(x->dpy, win->xid);
    /* MapNotify completes: mapped flag, hidden=false, focus_pending,
     * WM_STATE=NormalState. */
}

__attribute__((visibility("hidden"))) void oriel_x11_handle_event(oriel_x11 *x, XEvent *ev)
{
    if (!x || !ev) return;

    /* The tray sees events first: dock requests and icon lifecycle are
     * tray-internal and must not leak into WM logic. */
    if (x->tray && oriel_x11_tray_handle_event_raw(x->tray, ev))
        return;

    /* XDND and the clipboard manager own their selection traffic. */
    if (x->dnd && oriel_x11_dnd_handle_event_raw(x->dnd, ev))
        return;
    if (x->clip && oriel_x11_clip_handle_event_raw(x->clip, ev))
        return;

    switch (ev->type) {
    case MapRequest: {
        XMapRequestEvent *e = &ev->xmaprequest;
        /* A new window wants to appear: manage it, then map. */
        if (oriel_x11_manage_window(x, e->window)) {
            oriel_xwin *mw = oriel_x11_find_win(x, e->window);
            if (mw)
                mw->mapped = true;
            /* The window's workspace was set at manage time (before
             * the map event); a map handler's choice stands. */
            XMapWindow(x->dpy, e->window);
            /* New windows get focus by default (a WM may override). */
            oriel_x11_focus_window(x, e->window);
            /* ICCCM 4.2.3: the map-time synthetic ConfigureNotify
             * with the final geometry -- even when the handler moved
             * nothing and no real event will ever arrive. */
            oriel_xwin *cw = oriel_x11_find_win(x, e->window);
            oriel_x11_send_synthetic_configure(x, cw);
        } else {
            /* Unmanaged windows still map (override-redirect path). */
            XMapWindow(x->dpy, e->window);
        }
        break;
    }
    case DestroyNotify:
        /* §6.1: override-redirect chrome dies with its window */
        if (x->session) {
            oriel_surface *or = oriel_session_find_surface(
                x->session, (oriel_surface_id)ev->xdestroywindow.window);
            if (or && or->info.role == ORIEL_ROLE_OR) {
                /* the FULL removal: signal while intact, unlink from
                 * the session list and the id map, then free.  A bare
                 * object_destroy left the freed surface in
                 * session.surfaces and orion_arrange walked it. */
                oriel_session_remove_surface(x->session, or);
                break;
            }
        }
        oriel_x11_unmanage_window(x, ev->xdestroywindow.window);
        break;
    case MapNotify:
        /* §6.1 FIRST: override-redirect windows (menus, tooltips,
         * dropdowns) are never managed, so the WM never selected on
         * them -- the ROOT copy of MapNotify is its only view.
         * oriel reports map and nothing else: a surface with role
         * OR -- no workspace, no focus, never tiled, visible while
         * mapped, output recomputed from the geometry it intersects. */
        if (ev->xmap.override_redirect && x->session) {
            oriel_surface *or = oriel_session_find_surface(
                x->session, (oriel_surface_id)ev->xmap.window);
            if (!or) {
                or = oriel_session_add_surface(x->session,
                                               ORIEL_SURFACE_X11);
                if (!or) break;
                XWindowAttributes wa;
                if (XGetWindowAttributes(x->dpy, ev->xmap.window, &wa)) {
                    or->info.x = wa.x;
                    or->info.y = wa.y;
                    or->info.w = wa.width;
                    or->info.h = wa.height;
                }
                oriel_session_set_surface_id(x->session, or,
                                             (oriel_surface_id)ev->xmap.window);
                or->info.role = ORIEL_ROLE_OR;
                or->ws_idx = -1;   /* no workspace, ever */
            }
            or->info.hidden = false;
            oriel_event mev = {
                .type = ORIEL_EV_SURFACE_MAP,
                .surface = or->id,
            };
            oriel_session_dispatch(x->session, &mev);
            break;
        }
        /* Same double delivery as UnmapNotify: only the window's own
         * copy (event == window) is handled (audit D2). */
        if (ev->xmap.event != ev->xmap.window)
            break;
        bool started_iconic = false;
        if (x->session) {
            oriel_xwin *mw = oriel_x11_find_win(x, ev->xmap.window);
            if (mw) {
                mw->mapped = true;
                started_iconic = mw->start_iconic;
                mw->start_iconic = false;
                /* the session may have been destroyed from a callback
                 * mid-batch: mw->surf is NULLed at detach (audit D7) */
                if (started_iconic && mw->surf) {
                    /* ICCCM 4.1.3.1: initial_state IconicState -- the
                     * map is granted, then the WM iconifies at once
                     * (group iconify applies too: this is the same
                     * minimize the §4 path uses). */
                    oriel_surface_set_minimized(mw->surf, true);
                } else {
                    if (mw->surf)
                        mw->surf->info.hidden = false;
                    x11_set_wm_state(x, mw, NormalState);
                }
            }
        }
        /* The window is now viewable: safe to give it input focus --
         * unless it just started iconic. */
        if (x->focus_pending && ev->xmap.window == x->focus_pending) {
            if (!started_iconic)
                oriel_x11_focus_window(x, ev->xmap.window);
            x->focus_pending = None;
        }
        /* ICCCM 4.1.2.6: a transient keeps above its leader (a
         * dialog must not tile under the window it answers). */
        if (x->session) {
            oriel_xwin *tw = oriel_x11_find_win(x, ev->xmap.window);
            if (tw && tw->transient_for) {
                oriel_xwin *leader =
                    oriel_x11_find_win(x, tw->transient_for);
                if (leader && leader->mapped) {
                    XWindowChanges wc = {
                        .stack_mode = Above,
                        .sibling = leader->xid
                    };
                    XConfigureWindow(x->dpy, tw->xid,
                                     CWStackMode | CWSibling, &wc);
                }
            }
        }
        break;
    case UnmapNotify: {
        XUnmapEvent *e = &ev->xunmap;
        /* X11 delivers the unmap of a managed window TWICE to a WM
         * that selects StructureNotifyMask on the client (manage) AND
         * SubstructureNotifyMask on the root (redirect): once with
         * event==window, once with event==root.  Process only the
         * window's own copy -- the root copy arrives after the
         * wm_unmapping flag is consumed and would read our own hide
         * as a client withdraw (audit D2: iconify unmanaged the
         * window on the second copy). */
        /* §6.1 FIRST: an OR window's unmap is just reported; the
         * surface stays alive for a possible remap (menus do that
         * all day).  Root copy only, like MapNotify. */
        if (x->session) {
            oriel_surface *or = oriel_session_find_surface(
                x->session, (oriel_surface_id)e->window);
            if (or && or->info.role == ORIEL_ROLE_OR) {
                or->info.hidden = true;
                oriel_event uev = {
                    .type = ORIEL_EV_SURFACE_UNMAP,
                    .surface = or->id,
                };
                oriel_session_dispatch(x->session, &uev);
                break;
            }
        }
        if (e->event != e->window)
            break;
        oriel_xwin *win = oriel_x11_find_win(x, e->window);
        if (!win) break;
        if (win->wm_unmapping) {
            /* Our own workspace-switch unmap: not a withdraw. */
            win->wm_unmapping = false;
            break;
        }
        if (e->send_event && win->mapped) {
            /* ICCCM 4.1.4, obsolete-client path: a SYNTHETIC
             * UnmapNotify (XSendEvent to the root) is an iconify
             * request.  The spec: "For compatibility with obsolete
             * clients, window managers should trigger the transition
             * to the Withdrawn state on the REAL UnmapNotify rather
             * than waiting for the synthetic one" -- real unmap means
             * withdraw, synthetic means iconify (audit D2). */
            x11_iconify_win(x, win);
            break;
        }
        /* A REAL unmap we did not initiate is a WITHDRAW (ICCCM
         * 4.1.3): the window is gone from the WM's point of view.
         * It used to be kept managed-but-hidden, so the session kept
         * a phantom surface and _NET_CLIENT_LIST kept a dead window;
         * re-manage-on-remap then double-added it.  Unmanage. */
        oriel_x11_unmanage_window(x, e->window);
        break;
    }
    case ClientMessage: {
        XClientMessageEvent *e = &ev->xclient;
        /* §4 (API.md): the backend translates protocol into REQUESTS
         * and applies nothing by default -- default is refuse; a DE
         * that installs no handler keeps exactly the state it set.
         * ICCM 4.1.4 (WM_CHANGE_STATE) and the EWMH messages below
         * all become ORIEL_EV_SURFACE_REQUEST / SESSION_REQUEST; the
         * DE grants by calling the matching setter from the handler. */
        if (e->message_type == x->atoms.wm_change_state) {
            oriel_xwin *win = oriel_x11_find_win(x, e->window);
            if (!win || !win->surf || !x->session) break;
            oriel_request rq = {
                .kind = (e->data.l[0] == IconicState)
                            ? ORIEL_REQUEST_MINIMIZE : ORIEL_REQUEST_ACTIVATE,
                .serial = (uint32_t)e->data.l[1],
            };
            oriel_session_request(x->session, win->surf, &rq);
        }
        else if (e->message_type == x->atoms.net_wm_state && x->session) {
            oriel_xwin *win = oriel_x11_find_win(x, e->window);
            if (!win || !win->surf) break;
            /* _NET_WM_STATE: data.l[0] 0=REMOVE, 1=ADD, 2=TOGGLE */
            oriel_request_action a = ORIEL_REQUEST_TOGGLE;
            if (e->data.l[0] == 0) a = ORIEL_REQUEST_OFF;
            if (e->data.l[0] == 1) a = ORIEL_REQUEST_ON;
            oriel_request_kind k;
            Atom prop = (Atom)e->data.l[1];
            if (prop == x->atoms.net_wm_state_fullscreen)
                k = ORIEL_REQUEST_FULLSCREEN;
            else if (prop == x->atoms.net_wm_state_max_vert ||
                     prop == x->atoms.net_wm_state_max_horz)
                k = ORIEL_REQUEST_MAXIMIZE;   /* one request for both */
            else if (prop == x->atoms.net_wm_state_sticky)
                k = ORIEL_REQUEST_STICKY;
            else if (prop == x->atoms.net_wm_state_above)
                k = ORIEL_REQUEST_ABOVE;
            else if (prop == x->atoms.net_wm_state_below)
                k = ORIEL_REQUEST_BELOW;
            else if (prop == x->atoms.net_wm_state_demands_attention ||
                     prop == x->atoms.net_wm_state_urgent)
                k = ORIEL_REQUEST_ATTENTION;
            else
                break;   /* unknown state: no request, no reply needed */
            oriel_request rq = { .kind = k, .action = a,
                                 .serial = (uint32_t)e->data.l[2] };
            oriel_session_request(x->session, win->surf, &rq);
        }
        else if (e->message_type == x->atoms.net_active_window && x->session) {
            oriel_xwin *win = oriel_x11_find_win(x, e->window);
            if (!win || !win->surf) break;
            oriel_request rq = { .kind = ORIEL_REQUEST_ACTIVATE,
                                 .serial = (uint32_t)e->data.l[1] };
            oriel_session_request(x->session, win->surf, &rq);
        }
        else if (e->message_type == x->atoms.net_close_window && x->session) {
            oriel_xwin *win = oriel_x11_find_win(x, e->window);
            if (!win || !win->surf) break;
            oriel_request rq = { .kind = ORIEL_REQUEST_CLOSE,
                                 .serial = (uint32_t)e->data.l[1] };
            oriel_session_request(x->session, win->surf, &rq);
        }
        else if (e->message_type == x->atoms.net_wm_moveresize && x->session) {
            oriel_xwin *win = oriel_x11_find_win(x, e->window);
            if (!win || !win->surf) break;
            /* direction codes: 0-3 = move; 4-11 = resize edges */
            long dir = e->data.l[2];
            oriel_request rq = { .serial = (uint32_t)e->data.l[3] };
            if (dir <= 3) {
                rq.kind = ORIEL_REQUEST_MOVE;
            } else {
                rq.kind = ORIEL_REQUEST_RESIZE;
                if (dir == 4 || dir == 7 || dir == 8)  rq.edges |= ORIEL_EDGE_TOP;
                if (dir == 5 || dir == 6 || dir == 9)  rq.edges |= ORIEL_EDGE_BOTTOM;
                if (dir == 4 || dir == 5 || dir == 10) rq.edges |= ORIEL_EDGE_LEFT;
                if (dir == 6 || dir == 7 || dir == 11) rq.edges |= ORIEL_EDGE_RIGHT;
            }
            oriel_session_request(x->session, win->surf, &rq);
        }
        else if (e->message_type == x->atoms.net_wm_desktop && x->session) {
            oriel_xwin *win = oriel_x11_find_win(x, e->window);
            if (!win || !win->surf) break;
            if ((uint32_t)e->data.l[0] == 0xFFFFFFFF) {
                /* "all desktops" = sticky, per the EWMH mapping */
                oriel_request rq = { .kind = ORIEL_REQUEST_STICKY,
                                     .action = ORIEL_REQUEST_ON };
                oriel_session_request(x->session, win->surf, &rq);
            } else {
                oriel_request rq = { .kind = ORIEL_REQUEST_MOVE_TO_WORKSPACE,
                                     .ws = (int32_t)e->data.l[0] };
                oriel_session_request(x->session, win->surf, &rq);
            }
        }
        else if (e->message_type == x->atoms.net_current_desktop && x->session) {
            oriel_request rq = { .kind = ORIEL_REQUEST_SWITCH_WORKSPACE,
                                 .ws = (int32_t)e->data.l[0],
                                 .serial = (uint32_t)e->data.l[1] };
            oriel_session_request(x->session, NULL, &rq);
        }
        break;
    }
    case ConfigureRequest: {
        XConfigureRequestEvent *e = &ev->xconfigurerequest;
        /* Honor client geometry requests unless the WM tiled it. */
        oriel_xwin *win = oriel_x11_find_win(x, e->window);
        if (!win) {
            XWindowChanges wc;
            wc.x = e->x; wc.y = e->y;
            wc.width = e->width; wc.height = e->height;
            wc.border_width = e->border_width;
            wc.sibling = e->above; wc.stack_mode = e->detail;
            XConfigureWindow(x->dpy, e->window, (unsigned)e->value_mask, &wc);
        } else if (x->session) {
            oriel_surface *sf = oriel_session_find_surface(
                x->session, (oriel_surface_id)e->window);
            if (!sf) break;
            /* Start from the CURRENT geometry: fields not in the
             * value_mask keep their values (ICCCM 4.1.5 -- the old
             * code applied all four raw, treating unspecified fields
             * as 0-changes; audit D3). */
            int32_t gx = sf->info.x, gy = sf->info.y;
            int32_t gw = sf->info.w, gh = sf->info.h;
            if (e->value_mask & CWX) gx = e->x;
            if (e->value_mask & CWY) gy = e->y;
            if (e->value_mask & CWWidth) gw = e->width;
            if (e->value_mask & CWHeight) gh = e->height;
            /* Clamp to the client's own WM_NORMAL_HINTS contract
             * (ICCCM 4.2.9; the old code applied raw values -- a
             * client could blow past its own max size; audit D3). */
            if (win->hints_flags & PMaxSize) {
                if (gw > win->hints.max_width)
                    gw = win->hints.max_width;
                if (gh > win->hints.max_height)
                    gh = win->hints.max_height;
            }
            if (win->hints_flags & PMinSize) {
                if (gw < win->hints.min_width)
                    gw = win->hints.min_width;
                if (gh < win->hints.min_height)
                    gh = win->hints.min_height;
            }
            /* §4: the client's ConfigureRequest is a GEOMETRY
             * REQUEST the DE answers -- not applied by default.  The
             * proposal carries the CURRENT values for fields the
             * value_mask does not name (ICCCM 4.1.5) and is clamped
             * to the client's own WM_NORMAL_HINTS. */
            oriel_request rq = {
                .kind = ORIEL_REQUEST_GEOMETRY,
                .x = gx, .y = gy, .w = gw, .h = gh,
            };
            int32_t pre_x = sf->info.x, pre_y = sf->info.y;
            int32_t pre_w = sf->info.w, pre_h = sf->info.h;
            int32_t ppre_x = sf->pending.x, ppre_y = sf->pending.y;
            int32_t ppre_w = sf->pending.w, ppre_h = sf->pending.h;
            oriel_event oev = {
                .type = ORIEL_EV_SURFACE_REQUEST,
                .surface = (oriel_surface_id)e->window,
                .u.request = rq,
            };
            oriel_session_dispatch(x->session, &oev);
            /* Stacking applies directly to the real window (ICCCM
             * 4.1.5: the WM determines stacking; the old code dropped
             * CWStackMode for managed windows -- audit D3). */
            if (e->value_mask & CWStackMode) {
                XWindowChanges wc = {0};
                unsigned mask = CWStackMode;
                wc.stack_mode = e->detail;
                if (e->value_mask & CWSibling) {
                    wc.sibling = e->above;
                    mask |= CWSibling;
                }
                XConfigureWindow(x->dpy, e->window, mask, &wc);
                /* ICCCM 4.1.2.6: a raise carries the leader's
                 * transients with it, or the dialog it answers
                 * tiles under the window the user just raised. */
                if (e->detail == Above) {
                    oriel_list_link *tp;
                    oriel_list_foreach(&x->managed, tp) {
                        oriel_xwin *t =
                            oriel_list_entry(tp, oriel_xwin, link);
                        if (t->xid != e->window && t->mapped &&
                            t->transient_for == e->window) {
                            XWindowChanges twc = {
                                .stack_mode = Above
                            };
                            XConfigureWindow(x->dpy, t->xid,
                                             CWStackMode, &twc);
                        }
                    }
                }
            }
            /* ANSWER the request (ICCCM 4.1.5): the client is blocked
             * until a ConfigureNotify arrives.  If the GEOM handler
             * re-tiled during the dispatch, ITS geometry is the answer
             * (it already committed) -- the old code overwrote the
             * handler's decision with the raw request afterwards (the
             * same clobber the map-workspace Phase 0 item fixed; audit
             * D3). */
            /* Did anything move DURING the dispatch?  The handler's
             * set_geometry lands in sf->pending (and in sf->info if
             * the dispatch-leave already committed).  If either moved
             * from its own pre-dispatch value, the handler answered
             * and we must not overwrite it. */
            bool granted = (sf->pending.x != ppre_x || sf->pending.y != ppre_y ||
                            sf->pending.w != ppre_w || sf->pending.h != ppre_h ||
                            sf->info.x != pre_x || sf->info.y != pre_y ||
                            sf->info.w != pre_w || sf->info.h != pre_h);
            if (!granted) {
                /* §4 default: REFUSED.  ICCCM 4.1.5 requires the
                 * answer anyway -- a synthetic ConfigureNotify with
                 * the CURRENT geometry (the client is blocked on it).
                 * "Refusal is never silence on the wire." */
                XConfigureEvent ce = {0};
                ce.type = ConfigureNotify;
                ce.event = e->window;
                ce.window = e->window;
                ce.x = sf->info.x;
                ce.y = sf->info.y;
                ce.width = sf->info.w > 0 ? sf->info.w : 1;
                ce.height = sf->info.h > 0 ? sf->info.h : 1;
                ce.border_width = 0;
                ce.override_redirect = False;
                XSendEvent(x->dpy, e->window, False,
                           StructureNotifyMask, (XEvent *)&ce);
            }
            /* Granted: the handler's set_geometry is the answer; the
             * commit moves/resizes the real window and the client's
             * ConfigureNotify rides on the XConfigureWindow. */
            oriel_session_commit(x->session);
        }
        break;
    }
    case PropertyNotify: {
        XPropertyEvent *e = &ev->xproperty;
        x->last_event_time = e->time;
        if (e->state != PropertyNewValue) break;
        oriel_xwin *win = oriel_x11_find_win(x, e->window);
        if (!win) break;
        if (e->atom == x->atoms.net_wm_name || e->atom == XA_WM_NAME) {
            oriel_x11_update_name(x, win);
            oriel_event oev = {
                .type = ORIEL_EV_SURFACE_TITLE,
                .surface = (oriel_surface_id)e->window,
            };
            oriel_session_dispatch(x->session, &oev);
        } else if (e->atom == x->atoms.net_wm_state) {
            /* WM_STATE is deliberately NOT handled here: it is the
             * WM's OWN property (ICCCM 4.1.3.1 -- the WM places it),
             * so the WM's own writes must not re-trigger state
             * updates.  Reacting to them caused a cascade of
             * round-trips (update_state re-reads _NET_WM_STATE and
             * the window type, and resets info.urgent) on every
             * WM_STATE write, and starved later property events
             * (audit D2 fallout). */
            oriel_x11_update_state(x, win);
            oriel_event oev = {
                .type = ORIEL_EV_SURFACE_STATE,
                .surface = (oriel_surface_id)e->window,
            };
            oriel_session_dispatch(x->session, &oev);
        } else if (e->atom == XA_WM_NORMAL_HINTS) {
            oriel_x11_sync_hints(x, win);
        } else if (e->atom == XA_WM_CLASS) {
            /* ICCCM 4.1.2.5: WM_CLASS may change at any time; the
             * app-id (res_class) follows. */
            oriel_x11_update_wm_class(x, win);
        } else if (e->atom == x->atoms.wm_colormap_windows) {
            /* ICCCM 4.1.8: the colormap set changed; the focused
             * window's installation must be recomputed. */
            oriel_x11_refresh_colormaps(x);
        } else if (e->atom == XA_WM_TRANSIENT_FOR) {
            XGetTransientForHint(x->dpy, win->xid, &win->transient_for);
            if (win->surf)
                win->surf->info.transient_for =
                    (oriel_surface_id)win->transient_for;
        } else if (e->atom == XA_WM_HINTS) {
            XWMHints *hints = XGetWMHints(x->dpy, win->xid);
            if (hints) {
                bool urgent = (hints->flags & XUrgencyHint) != 0;
                /* ICCCM 4.1.7: the Input field may flip at any time */
                if (hints->flags & InputHint)
                    win->wants_input = hints->input != 0;
                if (urgent != win->urgent) {
                    win->urgent = urgent;
                    if (!win->surf)
                        break;   /* session gone mid-batch */
                    win->surf->info.urgent = urgent;
                    oriel_event oev = {
                        .type = ORIEL_EV_SURFACE_STATE,
                        .surface = (oriel_surface_id)e->window,
                        .u.state.flags = urgent ? ORIEL_STATE_URGENT : 0,
                    };
                    oriel_session_dispatch(x->session, &oev);
                }
                XFree(hints);
            }
        }
        break;
    }
    case KeyPress:
    case KeyRelease:
        x->last_event_time = ev->xkey.time;
        oriel_x11_dispatch_key(x, &ev->xkey);
        break;
    case ButtonPress:
    case ButtonRelease:
        x->last_event_time = ev->xbutton.time;
        if (ev->type == ButtonRelease) {
            if (!oriel_x11_drag_release(x))
                oriel_x11_dispatch_button(x, &ev->xbutton);
        } else {
            oriel_x11_dispatch_button(x, &ev->xbutton);
        }
        break;
    case MotionNotify:
        if (!oriel_x11_drag_motion(x, ev->xmotion.x_root, ev->xmotion.y_root))
            oriel_x11_dispatch_motion(x, &ev->xmotion);
        break;
    case EnterNotify:
    case LeaveNotify:
        /* ICCCM 4.1.7: remember real server timestamps for focus
         * requests; crossing events carry one. */
        x->last_event_time = ev->xcrossing.time;
        if (ev->type == EnterNotify) {
            /* Sloppy-focus style hint: the pointer entered a client window. */
            XCrossingEvent *e = &ev->xcrossing;
            if (e->mode == NotifyNormal && e->window != x->root)
                oriel_x11_focus_window(x, e->window);
        }
        break;
    case FocusIn:
        if (x->session) {
            oriel_event oev = {
                .type = ORIEL_EV_FOCUS_IN,
                .surface = (oriel_surface_id)ev->xfocus.window,
            };
            oriel_session_dispatch(x->session, &oev);
        }
        break;
    case FocusOut:
        if (x->session) {
            oriel_event oev = {
                .type = ORIEL_EV_FOCUS_OUT,
                .surface = (oriel_surface_id)ev->xfocus.window,
            };
            oriel_session_dispatch(x->session, &oev);
        }
        break;
    case SelectionClear: {
        /* ICCCM 4.3: another WM took WM_S<screen> from us (a
         * --replace takeover).  Give up the root redirect so the
         * new WM can own it, keep the client windows untouched,
         * and tell the DE: it should save state and exit (or
         * continue unmanaged). */
        if (ev->xselectionclear.selection != x->wm_selection)
            break;
        if (!x->have_redirect)
            break;
        XSetWindowAttributes keep = {
            .event_mask = StructureNotifyMask | PropertyChangeMask |
                          EnterWindowMask | FocusChangeMask
        };
        XChangeWindowAttributes(x->dpy, x->root, CWEventMask, &keep);
        x->have_redirect = false;
        oriel_warn("x11: another WM took the manager selection; "
                   "releasing the root redirect");
        if (x->session) {
            oriel_event oev = { .type = ORIEL_EV_WM_REPLACED };
            oriel_session_dispatch(x->session, &oev);
        }
        break;
    }
    case SelectionRequest: {
        /* ICCCM 2.2: every selection request must be answered, even
         * with a refusal -- the manager selection carries no data a
         * client needs, so answer politely with property=None. */
        if (ev->xselectionrequest.selection != x->wm_selection)
            break;
        XEvent n = { .type = SelectionNotify };
        n.xselection.requestor = ev->xselectionrequest.requestor;
        n.xselection.selection = ev->xselectionrequest.selection;
        n.xselection.target = ev->xselectionrequest.target;
        n.xselection.time = ev->xselectionrequest.time;
        n.xselection.property = None;
        XSendEvent(x->dpy, ev->xselectionrequest.requestor, False,
                   NoEventMask, &n);
        XFlush(x->dpy);
        break;
    }
    default: {
        /* RandR events live at randr_event_base + offset (0..2 are the
         * classic RRScreenChangeNotify / notify paths). */
        int rbase = x->randr_event_base;
        if (rbase && ev->type >= rbase && ev->type <= rbase + 2) {
            oriel_x11_handle_randr_events(x, ev);
            break;
        }
        /* XScreenSaverNotify. */
        if (x->xss_event_base && ev->type == x->xss_event_base)
            oriel_x11_handle_idle_event(x, ev);
        break;
    }
    }
}
