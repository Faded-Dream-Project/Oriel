/* Interactive move/resize — the drag engine.
 *
 * Pure math on rectangles: given a starting geometry, a grab origin and
 * a stream of pointer deltas, produce the live geometry.  No backend
 * types, no grabs — the X11 backend feeds real pointer motion in, or a
 * test feeds synthetic deltas; both run the same code.
 *
 * The WM drives it:
 *   oriel_drag_begin(&st, geom, grab_x, grab_y, ORIEL_DRAG_MOVE);
 *   ... on each motion: oriel_drag_update(&st, dx, dy, &out);
 *   ... on release:    oriel_drag_end(&st, &out);
 * and decides what to do with 'out' (apply live, show an outline, commit).
 */
#include "oriel/drag.h"

#include <math.h>

#ifndef ORIEL_DRAG_MAX_LEVEL
#define ORIEL_DRAG_MAX_LEVEL 1
#endif

void oriel_drag_begin(oriel_drag_state *st, oriel_rect geom,
                      int grab_x, int grab_y, oriel_drag_kind kind)
{
    if (!st) return;
    st->start = geom;
    st->cur = geom;
    st->kind = kind;
    st->grab_x = grab_x;
    st->grab_y = grab_y;
    st->dx = 0;
    st->dy = 0;
}

/* Resize: which corner/edge the grab point is closest to. */
static void resize_dir(oriel_rect g, int px, int py,
                       bool *left, bool *top, bool *right, bool *bottom)
{
    *left = px - g.x < g.w / 2;
    *top  = py - g.y < g.h / 2;
    *right = !*left;
    *bottom = !*top;
}

bool oriel_drag_update(oriel_drag_state *st, int dx, int dy, oriel_rect *out)
{
    if (!st || !out) return false;
    st->dx += dx;
    st->dy += dy;
    oriel_rect r = st->start;

    if (st->kind == ORIEL_DRAG_MOVE) {
        r.x = st->start.x + st->dx;
        r.y = st->start.y + st->dy;
    } else {
        bool left, top, right, bottom;
        resize_dir(st->start, st->grab_x, st->grab_y, &left, &top, &right, &bottom);
        if (right)  r.w = st->start.w + st->dx;
        if (bottom) r.h = st->start.h + st->dy;
        if (left) {
            r.x = st->start.x + st->dx;
            r.w = st->start.w - st->dx;
        }
        if (top) {
            r.y = st->start.y + st->dy;
            r.h = st->start.h - st->dy;
        }
        /* Size-hints style clamps: never invert, never below 1px. */
        if (r.w < 1) {
            if (left) r.x -= (1 - r.w);
            r.w = 1;
        }
        if (r.h < 1) {
            if (top) r.y -= (1 - r.h);
            r.h = 1;
        }
    }
    st->cur = r;
    *out = r;
    return true;
}

bool oriel_drag_end(oriel_drag_state *st, oriel_rect *out)
{
    if (!st) return false;
    if (out) *out = st->cur;
    return true;
}

/* Snap a moving window edge to monitor edges while dragging
 * (magnetic snapping, ±snap_px).  Pure geometry over session outputs. */
oriel_rect oriel_drag_snap(const oriel_session *s, oriel_rect r, int snap_px)
{
    if (!s) return r;
    int best_dx = 0, best_dy = 0;
    int best_score = snap_px;
    oriel_output *o;
    for (o = (oriel_output *)oriel_session_first_output((oriel_session *)s); o;
         o = oriel_session_next_output((oriel_session *)s, o)) {
        const oriel_output_info *oi = oriel_output_get_info(o);
        int ox = oi->x, oy = oi->y;
        int ow = oi->width, oh = oi->height;
        /* window edges vs output edges */
        int cands[4][2] = {
            { r.x, ox }, { r.x + r.w, ox + ow },
            { r.y, oy }, { r.y + r.h, oy + oh },
        };
        for (int i = 0; i < 4; i++) {
            int d = cands[i][0] - cands[i][1];
            if (d < 0) d = -d;
            if (d < best_score) {
                best_score = d;
                if (i < 2) {
                    best_dx = cands[i][1] - cands[i][0];
                    best_dy = 0;
                } else {
                    best_dx = 0;
                    best_dy = cands[i][1] - cands[i][0];
                }
            }
        }
        /* window center vs output center: stronger magnet */
        int cx = r.x + r.w / 2 - (ox + ow / 2);
        int cy = r.y + r.h / 2 - (oy + oh / 2);
        if (cx < 0) cx = -cx;
        if (cy < 0) cy = -cy;
        if (cx < best_score) { best_score = cx; best_dx = (ox + ow / 2) - (r.x + r.w / 2); best_dy = 0; }
        if (cy < best_score) { best_score = cy; best_dy = (oy + oh / 2) - (r.y + r.h / 2); best_dx = 0; }
        /* keep fully inside the output when it fits */
        if (r.w <= ow && r.h <= oh) {
            if (r.x < ox) { best_dx = ox - r.x; best_score = 0; }
            if (r.y < oy) { best_dy = oy - r.y; best_score = 0; }
            if (r.x + r.w > ox + ow) { best_dx = (ox + ow - r.w) - r.x; best_score = 0; }
            if (r.y + r.h > oy + oh) { best_dy = (oy + oh - r.h) - r.y; best_score = 0; }
        }
    }
    r.x += best_dx;
    r.y += best_dy;
    return r;
}
