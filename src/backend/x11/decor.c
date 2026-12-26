/* Optional reparenting decorations — frame windows around clients.
 *
 * OFF by default (Oriel's unobtrusive mode manages clients as-is).
 * A WM opts in with oriel_x11_decorate_enable(): from then on every
 * newly managed normal window is reparented into a frame window that
 * carries a server-side border and (with Xft present) a title bar.
 *
 * ICCCM correctness points handled here:
 *   - the frame is an InputOutput child of root, sized to
 *     client + decorations, with a border of its own;
 *   - XReparentWindow with the client at (border, border+titlebar);
 *   - WM_STATE lives on the client, unchanged;
 *   - ConfigureRequest from the client is translated: client geometry
 *     is honored inside the frame, the frame follows;
 *   - the frame selects SubstructureRedirect so the client cannot
 *     reconfigure itself around the WM.
 */
#include "x11_int.h"

#include <string.h>
#include <stdlib.h>

#include "oriel/log.h"

/* Decoration metrics. */
#define DECOR_BORDER  2
#define DECOR_TITLE_H 18

/* §3.1: the toggle lives on the backend (x->decorations); this
 * translation unit reads it through the owner pointer. */

void oriel_x11_decorate_enable(oriel_x11 *x, bool on)
{
    if (!x) return;
    x->decorations = on;
    oriel_info("x11: decorations %s", on ? "enabled" : "disabled");
}

bool oriel_x11_decorations_on(const oriel_x11 *x)
{
    return x && x->decorations;
}

__attribute__((visibility("hidden"))) int oriel_x11_decor_metrics(const oriel_x11 *x, int *border, int *title_h)
{
    if (border)  *border = DECOR_BORDER;
    if (title_h) *title_h = (x && x->decorations) ? DECOR_TITLE_H : 0;
    return 0;
}

/* Create the frame for 'win' and reparent the client into it.
 * Returns true when the window is now framed. */
__attribute__((visibility("hidden"))) bool oriel_x11_decor_frame(oriel_x11 *x, oriel_xwin *win)
{
    if (!x || !win || !x->decorations) return false;
    if (win->frame) return true;   /* already framed */
    if (win->is_dock) return false;   /* docks never get chrome */

    int border = DECOR_BORDER, title = DECOR_TITLE_H;
    int fw = win->surf->info.w + 2 * border;
    int fh = win->surf->info.h + 2 * border + title;

    XSetWindowAttributes attrs;
    attrs.background_pixel = XBlackPixel(x->dpy, x->screen);
    attrs.border_pixel = 0x335577;   /* TODO themable */
    attrs.event_mask = SubstructureRedirectMask | SubstructureNotifyMask |
                       ExposureMask | ButtonPressMask | ButtonReleaseMask |
                       PointerMotionMask;
    attrs.do_not_propagate_mask = 0;

    Window frame = XCreateWindow(x->dpy, x->root,
                                 win->surf->info.x, win->surf->info.y,
                                 (unsigned)fw, (unsigned)fh, 0,
                                 CopyFromParent, InputOutput, CopyFromParent,
                                 CWBackPixel | CWBorderPixel | CWEventMask,
                                 &attrs);
    if (!frame) return false;

    XReparentWindow(x->dpy, win->xid, frame, border, border + title);
    /* Draw the title text once Xft is ready (exposure handles refresh). */
    XMapWindow(x->dpy, frame);
    win->frame = frame;
    oriel_map_set_u64(x->by_window, (uint64_t)frame, win);

    oriel_debug("x11: framed 0x%lx into 0x%lx (%dx%d+%d title=%d)",
                win->xid, frame, fw, fh, border, title);
    return true;
}

/* Unframe (on unmanage or when decorations are turned off). */
__attribute__((visibility("hidden"))) void oriel_x11_decor_unframe(oriel_x11 *x, oriel_xwin *win)
{
    if (!x || !win || !win->frame) return;
    oriel_map_del_u64(x->by_window, (uint64_t)win->frame);
    /* Reparent back to root at the client's current position so the
     * client survives (restart-friendliness) or dies cleanly. */
    XReparentWindow(x->dpy, win->xid, x->root,
                    win->surf->info.x, win->surf->info.y);
    XDestroyWindow(x->dpy, win->frame);
    win->frame = None;
}

/* Frame geometry from client geometry and back. */
__attribute__((visibility("hidden"))) void oriel_x11_decor_client_to_frame(int cx, int cy, int cw, int ch,
                                     int *fx, int *fy, int *fw, int *fh)
{
    int border = DECOR_BORDER, title = DECOR_TITLE_H;
    if (fx) *fx = cx;
    if (fy) *fy = cy;
    if (fw) *fw = cw + 2 * border;
    if (fh) *fh = ch + 2 * border + title;
}

__attribute__((visibility("hidden"))) void oriel_x11_decor_frame_to_client(int fx, int fy, int fw, int fh,
                                     int *cx, int *cy, int *cw, int *ch)
{
    int border = DECOR_BORDER, title = DECOR_TITLE_H;
    if (cx) *cx = fx;
    if (cy) *cy = fy;
    if (cw) *cw = fw - 2 * border;
    if (ch) *ch = fh - 2 * border - title;
}

/* Repaint a frame's border + title (called on Expose). */
__attribute__((visibility("hidden"))) void oriel_x11_decor_paint(oriel_x11 *x, oriel_xwin *win)
{
    if (!x || !win || !win->frame) return;
    /* Border: the frame's own background shows as the border; the
     * title strip is a filled rect drawn server-side.  Full software
     * rendering (pixbuf -> XShm/PutImage) is overkill for a 2px frame;
     * Xft draws the title when available. */
    int fw = win->surf->info.w + 2 * DECOR_BORDER;
    XClearArea(x->dpy, win->frame, 0, 0, (unsigned)fw,
               (unsigned)DECOR_TITLE_H, False);
    if (win->title_font) {
        oriel_x11_font_draw(x, win->title_font, win->frame,
                            win->surf->info.title, 4, 13, 0xeeeeeeff);
    } else {
        /* Fallback: a simple line under the title area. */
        GC gc = XCreateGC(x->dpy, win->frame, 0, NULL);
        XSetForeground(x->dpy, gc, 0x557799);
        XDrawLine(x->dpy, win->frame, gc, 0, DECOR_TITLE_H,
                  fw, DECOR_TITLE_H);
        XFreeGC(x->dpy, gc);
    }
}
