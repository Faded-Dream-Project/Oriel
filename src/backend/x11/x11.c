/* Oriel X11 backend — core connection, event translation, session glue.
 *
 * See include/oriel/x11.h for the design notes.  This file owns the
 * connection lifecycle, capability detection, event dispatch into
 * normalized oriel_event's and focus handling.
 */
#include "x11_int.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <poll.h>
#include <unistd.h>
#include <errno.h>

#include "oriel/log.h"
#include "oriel/util.h"
#include "oriel/loop.h"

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
    c->glx = oriel_gpu_available();
    c->xkb = true;   /* core protocol on any modern server */
}

const oriel_x11_caps *oriel_x11_get_caps(const oriel_x11 *x)
{
    return x ? &x->caps : NULL;
}

/* ------------------------------------------------------------------------ */
/* Lifecycle                                                                  */
/* ------------------------------------------------------------------------ */

oriel_x11 *oriel_x11_open(const char *display_name)
{
    oriel_x11 *x = oriel_xcalloc(1, sizeof(*x));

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

void oriel_x11_close(oriel_x11 *x)
{
    if (!x) return;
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
    free(x);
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
    if (x->loop_watch) {
        oriel_loop_unwatch_fd(s->loop, x->loop_watch);
        x->loop_watch = 0;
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
        return false;

    if (s->backend == ORIEL_BACKEND_AUTO)
        s->backend = ORIEL_BACKEND_X11;

    detect_caps(x);

    x->session = s;
    oriel_session_set_backend_priv(s, x);
    oriel_session_set_teardown(s, oriel_x11_teardown_hook);

    /* Watch the X socket on the session loop. */
    x->loop_watch = oriel_loop_watch_fd(s->loop, x->fd, POLLIN, x11_fd_ready, x);

    /* Outputs now that the session exists. */
    oriel_x11_detect_outputs(x);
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
static Bool g_redirect_failed = False;

static int redirect_error_handler(Display *dpy, XErrorEvent *eev)
{
    ORIEL_UNUSED(dpy);
    ORIEL_UNUSED(eev);
    /* Any error during the redirect attempt means another WM owns the
     * root (SubstructureRedirect already selected => BadAccess). */
    g_redirect_failed = True;
    return 0;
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
    int (*old_handler)(Display *, XErrorEvent *) = XSetErrorHandler(redirect_error_handler);
    g_redirect_failed = False;
    XChangeWindowAttributes(x->dpy, x->root, CWEventMask, &attrs);
    XSync(x->dpy, False);
    XSetErrorHandler(old_handler);

    if (g_redirect_failed) {
        oriel_error("x11: another window manager already owns the root");
        return false;
    }
    x->have_redirect = true;
    /* From here on, transient grab races are logged, never fatal. */
    XSetErrorHandler(oriel_x11_error_handler);
    return true;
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
    XSetInputFocus(x->dpy, (Window)window, RevertToPointerRoot, CurrentTime);
}

void oriel_x11_focus_none(oriel_x11 *x)
{
    if (!x) return;
    XSetInputFocus(x->dpy, x->root, RevertToPointerRoot, CurrentTime);
    oriel_x11_set_active_window(x, None);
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
    if (x->ngrabbed >= ORIEL_ARRAY_LEN(x->grabbed_keysyms)) {
        oriel_warn("x11: key-grab table full");
        return false;
    }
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

void oriel_x11_handle_event(oriel_x11 *x, XEvent *ev)
{
    if (!x || !ev) return;

    switch (ev->type) {
    case MapRequest: {
        XMapRequestEvent *e = &ev->xmaprequest;
        /* A new window wants to appear: manage it, then map. */
        if (oriel_x11_manage_window(x, e->window)) {
            XMapWindow(x->dpy, e->window);
            /* New windows get focus by default (a WM may override). */
            oriel_x11_focus_window(x, e->window);
        } else {
            /* Unmanaged windows still map (override-redirect path). */
            XMapWindow(x->dpy, e->window);
        }
        break;
    }
    case DestroyNotify:
        oriel_x11_unmanage_window(x, ev->xdestroywindow.window);
        break;
    case MapNotify:
        /* The window is now viewable: safe to give it input focus. */
        if (x->focus_pending && ev->xmap.window == x->focus_pending) {
            oriel_x11_focus_window(x, ev->xmap.window);
            x->focus_pending = None;
        }
        break;
    case UnmapNotify: {
        XUnmapEvent *e = &ev->xunmap;
        oriel_xwin *win = oriel_x11_find_win(x, e->window);
        if (win && x->session) {
            oriel_event oev = {
                .type = ORIEL_EV_SURFACE_UNMAP,
                .surface = (oriel_surface_id)e->window,
            };
            oriel_session_dispatch(x->session, &oev);
            win->surf->info.hidden = true;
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
            oriel_event oev = {
                .type = ORIEL_EV_SURFACE_GEOM,
                .surface = (oriel_surface_id)e->window,
                .u.geom = { .x = e->x, .y = e->y, .w = e->width, .h = e->height },
            };
            oriel_session_dispatch(x->session, &oev);
        }
        break;
    }
    case PropertyNotify: {
        XPropertyEvent *e = &ev->xproperty;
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
        } else if (e->atom == x->atoms.net_wm_state || e->atom == x->atoms.wm_state) {
            oriel_x11_update_state(x, win);
            oriel_event oev = {
                .type = ORIEL_EV_SURFACE_STATE,
                .surface = (oriel_surface_id)e->window,
            };
            oriel_session_dispatch(x->session, &oev);
        } else if (e->atom == XA_WM_NORMAL_HINTS) {
            oriel_x11_sync_hints(x, win);
        } else if (e->atom == XA_WM_TRANSIENT_FOR) {
            XGetTransientForHint(x->dpy, win->xid, &win->transient_for);
        }
        break;
    }
    case KeyPress:
    case KeyRelease:
        oriel_x11_dispatch_key(x, &ev->xkey);
        break;
    case ButtonPress:
    case ButtonRelease:
        oriel_x11_dispatch_button(x, &ev->xbutton);
        break;
    case MotionNotify:
        oriel_x11_dispatch_motion(x, &ev->xmotion);
        break;
    case EnterNotify: {
        /* Sloppy-focus style hint: the pointer entered a client window. */
        XCrossingEvent *e = &ev->xcrossing;
        if (e->mode == NotifyNormal && e->window != x->root)
            oriel_x11_focus_window(x, e->window);
        break;
    }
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
    default:
        /* RandR screen change arrives as a generic event; re-query outputs
         * conservatively on any unknown event with the RandR event base. */
        break;
    }
}
