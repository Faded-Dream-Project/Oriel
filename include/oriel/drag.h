/* Interactive move/resize — the drag engine: backend-neutral geometry
 * math driven by pointer deltas.
 *
 * Oriel version history: interactive move/resize landed in v0.2.
 *
 * The WM drives it:
 *   oriel_drag_begin(&st, geom, grab_x, grab_y, ORIEL_DRAG_MOVE);
 *   ... per motion:  oriel_drag_update(&st, dx, dy, &live);
 *   ... on release:  oriel_drag_end(&st, &final);
 * The engine never grabs the pointer itself: the backend feeds real
 * pointer motion (or a test feeds synthetic deltas) and the WM decides
 * what to do with the live rectangle — apply it, or draw an outline.
 */
#ifndef ORIEL_DRAG_H
#define ORIEL_DRAG_H

#include <stdint.h>
#include <stdbool.h>

#include "oriel/session.h"
#include "oriel/layout.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    ORIEL_DRAG_MOVE = 0,
    ORIEL_DRAG_RESIZE_BR,   /* south-east (bottom-right) corner      */
    ORIEL_DRAG_RESIZE_AUTO, /* corner inferred from grab position    */
} oriel_drag_kind;

typedef struct oriel_drag_state {
    oriel_rect       start;   /* geometry at grab time            */
    oriel_rect       cur;     /* live geometry                    */
    oriel_drag_kind  kind;
    int              grab_x, grab_y;  /* pointer position at grab */
    int              dx, dy;          /* accumulated deltas       */
} oriel_drag_state;

/* Start a drag on the given geometry; grab point in root coordinates. */
void oriel_drag_begin(oriel_drag_state *st, oriel_rect geom,
                      int grab_x, int grab_y, oriel_drag_kind kind);

/* Feed one motion delta; writes the live geometry to *out. */
bool oriel_drag_update(oriel_drag_state *st, int dx, int dy, oriel_rect *out);

/* Finish: writes the final geometry. */
bool oriel_drag_end(oriel_drag_state *st, oriel_rect *out);

/* Magnetic snap of a moved rect to output edges/centers (± snap_px).
 * Pure geometry, works on any backend (NONE = no-op). */
oriel_rect oriel_drag_snap(const oriel_session *s, oriel_rect r, int snap_px);

#ifdef __cplusplus
}
#endif

#endif
