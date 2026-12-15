/* Tiling layout engine — pure geometry, zero backend coupling.
 *
 * Given a list of surfaces (in stack order) and an output rectangle,
 * produce each surface's tile.  This is the heart of the "does most of
 * the job" promise: master-stack, BSP, columns, fibonacci, horizontal
 * rows and floating, with gaps, per-layout parameters and a stable,
 * dependency-free layout negotiation (size hints respected).
 *
 * Pure functions: the same code runs in unit tests, on X11 and on Wayland.
 */
#ifndef ORIEL_LAYOUT_H
#define ORIEL_LAYOUT_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A rectangle in global screen coordinates. */
typedef struct oriel_rect {
    int32_t x, y, w, h;
} oriel_rect;

/* Layout algorithms implemented by the engine. */
typedef enum {
    ORIEL_LAYOUT_FLOATING = 0,
    ORIEL_LAYOUT_MASTER_STACK,
    ORIEL_LAYOUT_BSP,
    ORIEL_LAYOUT_COLUMNS,
    ORIEL_LAYOUT_ROWS,
    ORIEL_LAYOUT_FIBONACCI,
    ORIEL_LAYOUT_COUNT
} oriel_layout_kind;

/* Layout parameters (mirror oriel_ws_state). */
typedef struct oriel_layout_params {
    oriel_layout_kind kind;
    float    mfact;    /* master-stack master fraction, 0.05..0.95 */
    int      nmaster;  /* number of master windows (master-stack) */
    int      gaps;     /* outer gaps around the tiling area, px */
    int      inner;    /* inner gaps between tiles, px */
} oriel_layout_params;

/* Size-hints constraint of one surface (from the backend, already parsed). */
typedef struct oriel_hint {
    int32_t min_w, min_h, max_w, max_h;
    int32_t base_w, base_h, inc_w, inc_h;
    bool    has_min, has_max, has_inc, has_base;
} oriel_hint;

/* One output of the tiling computation. */
typedef struct oriel_tile {
    oriel_rect rect;
    bool       tiled;   /* false = floating position (kind == FLOATING) */
} oriel_tile;

/* A snapshot of a surface the layout engine needs.  The WM builds these
 * cheaply from its window list; the engine never touches backend objects. */
typedef struct oriel_layout_surf {
    uint64_t  id;       /* surface id, echoed back */
    oriel_rect cur;     /* current geometry (floating restores) */
    bool      floating; /* user forced floating */
    oriel_hint hint;    /* size hints, all-zero = unconstrained */
} oriel_layout_surf;

/* Input list, output tiles (parallel arrays).  Both are caller-owned. */
typedef struct oriel_layout_input {
    oriel_layout_surf *surfs;
    size_t             n;
    oriel_layout_params params;
    oriel_rect         area;     /* usable tiling area of the output */
} oriel_layout_input;

typedef struct oriel_layout_result {
    oriel_tile *tiles;   /* n tiles */
    size_t       n;
} oriel_layout_result;

/* Names for UIs ("Master Stack", "BSP", ...). */
const char *oriel_layout_name(oriel_layout_kind k);

/* Core: compute tiles for 'in'.  Result arrays are written into the
 * caller-provided 'out_tiles' (must hold in->n entries); returns in->n. */
size_t oriel_layout_compute(const oriel_layout_input *in,
                            oriel_tile *out_tiles);

/* Arrange a list of layout surfs onto 'area' honoring hints; convenience
 * wrapper around oriel_layout_compute for whole-workspace arrangement. */
size_t oriel_layout_arrange(oriel_layout_surf *surfs, size_t n,
                            const oriel_layout_params *params,
                            oriel_rect area,
                            oriel_tile *out_tiles);

/* Apply size hints to a proposed tile (respect min/max/inc/base). */
oriel_rect oriel_hint_apply(const oriel_hint *h, oriel_rect r);

/* Fibonacci/BSP split helpers exposed for tests and custom layouts. */
void oriel_layout_fib_split(oriel_rect in, int depth, oriel_rect *a, oriel_rect *b);
void oriel_layout_bsp_split(oriel_rect in, bool horizontal, oriel_rect *a, oriel_rect *b);

/* Interactive adjustment used by WM keybindings. */
void oriel_layout_set_mfact(oriel_layout_params *p, float mfact);
void oriel_layout_set_nmaster(oriel_layout_params *p, int nmaster);
void oriel_layout_cycle_kind(oriel_layout_params *p); /* next layout */

#ifdef __cplusplus
}
#endif

#endif
