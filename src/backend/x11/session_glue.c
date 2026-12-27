/* X11 backend ops: the session's commit hooks, implemented with Xlib.
 *
 * session_commit() calls these to push bookkeeping state to the real
 * X server: window geometry, workspace visibility (map/unmap), EWMH
 * desktop properties.  Everything a WM wants from "commit" happens
 * here, so WM code never touches XMoveResizeWindow itself.
 */
#include "x11_int.h"

#include <stdio.h>
#include <string.h>

#include "oriel/log.h"
#include "oriel/util.h"

/* ---- geometry -------------------------------------------------------------- */

static void x11_apply_geometry(oriel_session *s, oriel_surface *sf)
{
    oriel_x11 *x = oriel_session_backend_priv(s);
    if (!x || !sf) return;
    oriel_xwin *win = oriel_x11_find_win(x, (Window)sf->id);
    if (!win) return;
    /* A dock or a fullscreen client is placed by the WM policy, but the
     * geometry itself is always pushed the same way. */
    int w = sf->info.w > 1 ? sf->info.w : 1;
    int h = sf->info.h > 1 ? sf->info.h : 1;
    XMoveResizeWindow(x->dpy, win->xid, sf->info.x, sf->info.y,
                      (unsigned)w, (unsigned)h);
    /* COMMITTED MEANS ON THE WIRE: without the flush, the push sits in
     * this display's output buffer until the next loop iteration --
     * a DE that reads the server (or a client that receives its
     * ConfigureNotify) right after oriel_session_commit sees stale
     * state.  Found testing WM_NORMAL_HINTS: the applied tile never
     * reached the server until the next unrelated flush. */
    XFlush(x->dpy);
}

/* ---- visibility ------------------------------------------------------------ */

/* committed means on the wire: one flush for the whole commit batch
 * (the per-op flush in apply_geometry predates this; both stay --
 * apply_geometry is also called outside commit paths). */
static void x11_flush_backend(oriel_session *s)
{
    oriel_x11 *x = oriel_session_backend_priv(s);
    if (x)
        XFlush(x->dpy);
}

static void x11_set_visible(oriel_session *s, oriel_surface *sf, bool visible)
{
    oriel_x11 *x = oriel_session_backend_priv(s);
    if (!x || !sf) return;
    oriel_xwin *win = oriel_x11_find_win(x, (Window)sf->id);
    if (!win) return;

    if (visible && !win->mapped) {
        XMapWindow(x->dpy, win->xid);
        win->mapped = true;
        /* ICCCM 4.1.4: state transitions sync _NET_WM_DESKTOP too. */
    } else if (!visible && win->mapped) {
        /* Withdraw semantics: hide without destroying.  ICCCM wants the
         * WM to keep the window in _NET_CLIENT_LIST, which we do.  Mark
         * the unmap as WM-initiated so our own UnmapNotify is not
         * mistaken for the client withdrawing the window. */
        win->wm_unmapping = true;
        XUnmapWindow(x->dpy, win->xid);
        win->mapped = false;
        /* hidden by the WM (workspace switch / iconify): ICCCM
         * 4.1.3.1, the state field follows (audit D2) */
        x11_set_wm_state(x, win, IconicState);
    }
}

/* ---- workspace / desktop ------------------------------------------------------ */

static void x11_surface_workspace(oriel_session *s, oriel_surface *sf, int ws)
{
    oriel_x11 *x = oriel_session_backend_priv(s);
    if (!x || !sf) return;
    oriel_xwin *win = oriel_x11_find_win(x, (Window)sf->id);
    if (!win) return;
    /* _NET_WM_DESKTOP, CARDINAL: the window's workspace.  0xFFFFFFFF means
     * "on all desks"; we never write that. */
    unsigned long desk = (unsigned long)ws;
    XChangeProperty(x->dpy, win->xid, x->atoms.net_wm_desktop, XA_CARDINAL, 32,
                    PropModeReplace, (unsigned char *)&desk, 1);
}

static void x11_desktop_changed(oriel_session *s, int current)
{
    oriel_x11 *x = oriel_session_backend_priv(s);
    if (!x) return;
    oriel_x11_set_desktop_props(x, oriel_session_workspace_count(s), current);
}

/* ---- close ------------------------------------------------------------------ */

static void x11_close_surface(oriel_session *s, oriel_surface *sf)
{
    oriel_x11 *x = oriel_session_backend_priv(s);
    if (!x || !sf) return;
    oriel_xwin *win = oriel_x11_find_win(x, (Window)sf->id);
    if (!win) return;
    if (win->has_delete) {
        XEvent msg = { .type = ClientMessage };
        msg.xclient.window = win->xid;
        msg.xclient.message_type = x->atoms.wm_protocols;
        msg.xclient.format = 32;
        msg.xclient.data.l[0] = (long)x->atoms.wm_delete_window;
        msg.xclient.data.l[1] = CurrentTime;
        XSendEvent(x->dpy, win->xid, False, NoEventMask, &msg);
    } else {
        XKillClient(x->dpy, win->xid);
    }
}

/* ---- ops table -------------------------------------------------------------- */

/* Session focus order moved: real X input focus follows (ICCCM:
 * RevertToPointerRoot, never None).  Only a mapped window can hold
 * focus -- XSetInputFocus on an unmapped one is a BadMatch. */
static void x11_focus_surface(oriel_session *s, oriel_surface *sf)
{
    oriel_x11 *x = oriel_session_backend_priv(s);
    if (!x || !sf) return;
    oriel_xwin *win = oriel_x11_find_win(x, (Window)sf->id);
    if (!win || !win->mapped) return;
    /* The mapped flag can lag queued events (a kill racing the
     * dispatch): XSetInputFocus on an unviewable window is a BadMatch
     * (swallowed) and the real focus silently stays behind the
     * session's back (audit D9).  Verify viewability first. */
    XWindowAttributes wa;
    if (!XGetWindowAttributes(x->dpy, win->xid, &wa) ||
        wa.map_state != IsViewable)
        return;
    /* ICCCM 4.1.7: the session-API path used to XSetInputFocus raw
     * here, force-focusing WM_TAKE_FOCUS and Input=false clients --
     * the same models as the WM-side focus entry apply. */
    oriel_x11_apply_focus(x, win);
    /* Keep _NET_ACTIVE_WINDOW in step with session-API focus moves,
     * or pagers desync from the WM's own focus calls (audit D9). */
    oriel_x11_set_active_window(x, win->xid);
    /* the focus op pushes real requests (input focus, colormaps):
     * on the wire before it returns, or a reader on another
     * connection still sees the previous state. */
    XFlush(x->dpy);
}

/* §4: grant a MOVE/RESIZE request -- begin the interactive drag from
 * the CURRENT pointer position (the drag engine infers the corner). */
static bool x11_begin_drag(oriel_session *s, oriel_surface *sf,
                          bool resize, uint32_t serial, uint32_t edges)
{
    (void)serial; (void)edges;
    oriel_x11 *x = oriel_session_backend_priv(s);
    if (!x || !sf) return false;
    Window rret, cret;
    int rx, ry, wx, wy;
    unsigned mask;
    if (!XQueryPointer(x->dpy, x->root, &rret, &cret, &rx, &ry,
                       &wx, &wy, &mask))
        return false;
    return oriel_x11_begin_drag(x, oriel_surface_get_id(sf), resize, rx, ry);
}

/* §4 grants: reflect the granted state on the wire via _NET_WM_STATE. */
static void x11_surface_state(oriel_session *s, oriel_surface *sf)
{
    oriel_x11 *x = oriel_session_backend_priv(s);
    if (!x || !sf) return;
    oriel_xwin *win = oriel_x11_find_win(x, (Window)sf->id);
    if (win)
        oriel_x11_sync_state_prop(x, win);
}

static const oriel_backend_ops x11_backend_ops = {
    .apply_geometry = x11_apply_geometry,
    .set_visible = x11_set_visible,
    .flush = x11_flush_backend,
    .surface_workspace = x11_surface_workspace,
    .desktop_changed = x11_desktop_changed,
    .close_surface = x11_close_surface,
    .focus_surface = x11_focus_surface,
    .begin_drag = x11_begin_drag,
    .surface_state = x11_surface_state,
};

__attribute__((visibility("hidden"))) const oriel_backend_ops *oriel_x11_backend_ops(void)
{
    return &x11_backend_ops;
}

/* Read _NET_WM_DESKTOP for an adopted window (WM restart friendliness). */
__attribute__((visibility("hidden"))) long oriel_x11_read_wm_desktop(oriel_x11 *x, Window w)
{
    Atom actual;
    int fmt;
    unsigned long n, left;
    unsigned char *data = NULL;
    long result = -1;
    if (XGetWindowProperty(x->dpy, w, x->atoms.net_wm_desktop,
                           0, 1, False, XA_CARDINAL, &actual, &fmt,
                           &n, &left, &data) == Success && data) {
        if (n > 0)
            result = (long)((unsigned long *)data)[0];
        XFree(data);
    }
    return result;
}
