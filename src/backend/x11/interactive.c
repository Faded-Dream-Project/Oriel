/* X11 interactive plumbing: pointer grabs for move/resize, live outline.
 *
 * The WM-facing API is in oriel/x11.h (oriel_x11_begin_drag etc.); the
 * geometry math lives in src/wm/drag.c and is backend-neutral.  This
 * file owns the X side: grabbing the pointer on a mod+click, tracking
 * motion while grabbed, drawing a server-side outline window during the
 * drag, and applying the result.
 */
#include "x11_int.h"

#include <string.h>
#include <stdlib.h>

#include "oriel/drag.h"
#include "oriel/log.h"

/* Active drag state (X side). */


/* Create the outline overlay window (InputOutput, 1px border frame). */
static void outline_create(oriel_x11 *x, oriel_rect r)
{

    oriel_x11_drag *d = &x->d;   /* §3.1: per-backend */
    if (d->outline) {
        XMoveResizeWindow(x->dpy, d->outline, r.x, r.y,
                          (unsigned)r.w, (unsigned)r.h);
        return;
    }
    XSetWindowAttributes attrs = { 0 };
    attrs.override_redirect = True;
    attrs.border_pixel = XBlackPixel(x->dpy, x->screen);
    attrs.event_mask = ExposureMask;
    d->outline = XCreateWindow(x->dpy, x->root, r.x, r.y,
                              (unsigned)r.w, (unsigned)r.h, 1,
                              CopyFromParent, InputOutput, CopyFromParent,
                              CWOverrideRedirect | CWBorderPixel | CWEventMask,
                              &attrs);
    XMapRaised(x->dpy, d->outline);
    if (!d->outline_gc)
        d->outline_gc = XCreateGC(x->dpy, d->outline, 0, NULL);
    d->outline_on = true;
}

static void outline_destroy(oriel_x11 *x)
{

    oriel_x11_drag *d = &x->d;   /* §3.1: per-backend */
    if (d->outline) {
        XUnmapWindow(x->dpy, d->outline);
        XDestroyWindow(x->dpy, d->outline);
        d->outline = None;
    }
    if (d->outline_gc) {
        XFreeGC(x->dpy, d->outline_gc);
        d->outline_gc = NULL;
    }
    d->outline_on = false;
}

static void outline_move(oriel_x11 *x, oriel_rect r)
{

    oriel_x11_drag *d = &x->d;   /* §3.1: per-backend */
    if (!d->outline) return;
    XMoveResizeWindow(x->dpy, d->outline, r.x, r.y,
                      (unsigned)r.w, (unsigned)r.h);
    /* Raise above the dragged client while dragging. */
    XClearWindow(x->dpy, d->outline);
}

/* ---- public API ----------------------------------------------------------- */

bool oriel_x11_begin_drag(oriel_x11 *x, XID window, bool resize,
                          int root_x, int root_y)
{

    oriel_x11_drag *d = &x->d;   /* §3.1: per-backend */
    if (!x || !window) return false;
    oriel_xwin *win = oriel_x11_find_win(x, (Window)window);
    if (!win || !win->surf) return false;

    memset(d, 0, sizeof(*d));
    d->xid = (Window)window;
    d->is_resize = resize;
    d->last_x = root_x;
    d->last_y = root_y;
    d->orig_ws = win->surf->ws_idx;

    oriel_rect geom = { win->surf->info.x, win->surf->info.y,
                       win->surf->info.w, win->surf->info.h };
    oriel_drag_begin(&d->drag, geom, root_x, root_y,
                     resize ? ORIEL_DRAG_RESIZE_AUTO : ORIEL_DRAG_MOVE);

    int grab_rv = XGrabPointer(x->dpy, x->root, False,
                               ButtonPressMask | ButtonReleaseMask |
                               PointerMotionMask,
                               GrabModeAsync, GrabModeAsync, None, None,
                               CurrentTime);
    if (grab_rv != GrabSuccess) {
        oriel_debug("x11: pointer grab failed (%d)", grab_rv);
        memset(d, 0, sizeof(*d));
        return false;
    }
    d->active = true;
    if (win->surf)
        win->surf->info.floating = true;   /* dragging floats the window */
    /* Themed cursor while dragging (falls back to the core cursor). */
    XID cur = oriel_x11_load_cursor(x, resize
                                    ? "bottom_right_corner" : "fleur");
    if (!cur)
        cur = oriel_x11_load_cursor(x, resize ? "xc_crosshair" : "crosshair");
    if (cur) {
        Pixmap blank = XCreatePixmap(x->dpy, x->root, 1, 1, 1);
        XColor black = { 0 };
        Cursor invisible = XCreatePixmapCursor(x->dpy, blank, blank,
                                                &black, &black, 0, 0);
        XFreePixmap(x->dpy, blank);
        /* Grab with the themed cursor visible. */
        XChangeActivePointerGrab(x->dpy,
                                 ButtonPressMask | ButtonReleaseMask |
                                 PointerMotionMask,
                                 (Cursor)cur, CurrentTime);
        d->grab_cursor = (Cursor)cur;
        d->invisible_cursor = invisible;
    }
    outline_create(x, geom);
    oriel_info("x11: drag begin on 0x%lx (%s)", win->xid,
               resize ? "resize" : "move");
    return true;
}

/* Called from x11.c's MotionNotify while a drag is active.  Returns true
 * when the event was consumed by the drag engine. */
bool oriel_x11_drag_motion(oriel_x11 *x, int root_x, int root_y)
{

    oriel_x11_drag *d = &x->d;   /* §3.1: per-backend */
    if (!d->active) return false;
    int dx = root_x - d->last_x;
    int dy = root_y - d->last_y;
    d->last_x = root_x;
    d->last_y = root_y;
    oriel_rect live;
    oriel_drag_update(&d->drag, dx, dy, &live);
    if (x->session)
        live = oriel_drag_snap(x->session, live, 8);
    outline_move(x, live);
    return true;
}

/* Called from x11.c's ButtonRelease while a drag is active. */
bool oriel_x11_drag_release(oriel_x11 *x)
{

    oriel_x11_drag *d = &x->d;   /* §3.1: per-backend */
    if (!d->active) return false;
    oriel_rect final;
    oriel_drag_end(&d->drag, &final);
    XUngrabPointer(x->dpy, CurrentTime);
    if (d->invisible_cursor) {
        XFreeCursor(x->dpy, d->invisible_cursor);
        d->invisible_cursor = None;
    }
    outline_destroy(x);
    d->active = false;

    /* The dragged window may have died mid-drag (audit D1): re-lookup
     * by XID instead of trusting a pointer captured at begin. */
    oriel_xwin *win = d->xid ? oriel_x11_find_win(x, d->xid) : NULL;
    if (x->session && win && win->surf) {
        oriel_surface *sf = win->surf;
        oriel_surface_set_geometry(x->session, sf,
                                   final.x, final.y, final.w, final.h);
        /* A drag can land on another output: re-assign workspace. */
        oriel_output *o = oriel_session_find_output_at(x->session,
                                                       final.x + final.w / 2,
                                                       final.y + final.h / 2);
        oriel_workspace *target =
            o ? oriel_output_visible_workspace(o)
              : oriel_output_visible_workspace(
                    oriel_session_primary_output(x->session));
        if (target && sf->ws_idx != target->idx)
            oriel_surface_set_workspace(sf, target);
        oriel_session_commit(x->session);
    }
    oriel_info("x11: drag end -> %d,%d %dx%d", final.x, final.y, final.w, final.h);
    d->xid = None;
    return true;
}

void oriel_x11_cancel_drag(oriel_x11 *x)
{

    oriel_x11_drag *d = &x->d;   /* §3.1: per-backend */
    if (!d->active) return;
    XUngrabPointer(x->dpy, CurrentTime);
    if (d->invisible_cursor) {
        XFreeCursor(x->dpy, d->invisible_cursor);
        d->invisible_cursor = None;
    }
    outline_destroy(x);
    d->active = false;
    d->xid = None;
}

/* Called from unmanage_window: a window dying mid-drag (client exited
 * while the user was moving it) must cancel the drag, not leave the
 * drag state holding the freed oriel_xwin (audit D1). */
void x11_drag_window_gone(oriel_x11 *x, Window w)
{

    oriel_x11_drag *d = &x->d;   /* §3.1: per-backend */
    if (!x || !d->active || d->xid != w) return;
    oriel_x11_cancel_drag(x);
}

bool oriel_x11_drag_active(const oriel_x11 *x)
{
    return x && x->d.active;
}

/* Is the pointer currently inside the client area of a managed window? */
__attribute__((visibility("hidden"))) bool oriel_x11_pointer_in_window(oriel_x11 *x, XID window)
{
    if (!x || !window) return false;
    Window child;
    int rx, ry, wx, wy;
    unsigned int state;
    if (XQueryPointer(x->dpy, x->root, &child, &child,
                      &rx, &ry, &wx, &wy, &state) == False)
        return false;
    return child == (Window)window;
}
