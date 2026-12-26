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
    /* §7: a custom layout registered per session.  NULL = use kind
     * for the built-ins.  (struct tag: the typedef comes below.) */
    const struct oriel_layout_impl *impl;
} oriel_layout_params;

/* A workspace model (§7): what "tiled for this workspace" means.
 * NULL in the workspace state = the default per-output model (the
 * visible workspace's non-hidden, non-dock surfaces). */
struct oriel_session;   /* opaque, defined in session.h */
struct oriel_surface;   /* opaque, defined via session.h */
typedef struct oriel_workspace_impl {
    const char *name;   /* "monocle", "grid", ... */
    /* May this surface be tiled for this workspace?  Called by
     * oriel_session_arrange per surface; NULL = the default set. */
    bool (*tiled)(const struct oriel_session *s,
                  const struct oriel_surface *sf);
} oriel_workspace_impl;

/* Size-hints constraint of one surface (from the backend, already parsed).
 * ICCCM 4.1.2.3 WM_NORMAL_HINTS: the aspect range (PAspect, num/den
 * fractions, both inclusive) and the window gravity (PWinGravity --
 * the ICCCM/X gravity numbers: 1 NW, 2 N, 3 NE, 4 W, 5 C, 6 E,
 * 7 SW, 8 S, 9 SE; 0 = unset, treated as NW).  When hints shrink a
 * window inside its tile, the gravity anchors it there. */
typedef struct oriel_hint {
    int32_t min_w, min_h, max_w, max_h;
    int32_t base_w, base_h, inc_w, inc_h;
    bool    has_min, has_max, has_inc, has_base;
    int32_t asp_min_num, asp_min_den, asp_max_num, asp_max_den;
    bool    has_aspect;
    int32_t win_gravity;
    bool    has_gravity;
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

/* A layout implementation a DE can add from the public API (§7).
 * The built-ins (below) use the same shape.  An impl lives in the
 * DE's translation unit and is registered per session -- no global
 * registry, no dlopen, no ABI surface for plugins. */
typedef struct oriel_layout_impl {
    const char *name;    /* "fib", "bsp", "deck", ... */
    /* Two-phase tile computation (§1 item 4): with tiles == NULL /
     * max_tiles == 0, return the number of tiles NEEDED; otherwise
     * write up to max_tiles and return how many were written.  The
     * input is oriel_session_arrange's surface snapshot, already
     * filtered by the workspace model. */
    size_t (*arrange)(oriel_layout_surf *surfs, size_t n,
                      const oriel_layout_params *p, oriel_rect area,
                      oriel_tile *tiles, size_t max_tiles);
} oriel_layout_impl;

/* The built-ins, as oriel_layout_impl (§7). */
extern const oriel_layout_impl oriel_layout_master_stack;
extern const oriel_layout_impl oriel_layout_bsp;
extern const oriel_layout_impl oriel_layout_columns;
extern const oriel_layout_impl oriel_layout_rows;
extern const oriel_layout_impl oriel_layout_fibonacci;
extern const oriel_layout_impl oriel_layout_floating;
/* Built-in lookup by name (NULL when unknown). */
const oriel_layout_impl *oriel_layout_builtin(const char *name);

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
/* Set the BSP split ratio (0.05..0.95, values outside are clamped). */
void oriel_layout_bsp_split(oriel_rect in, bool horizontal, oriel_rect *a, oriel_rect *b);

/* Interactive adjustment used by WM keybindings. */
void oriel_layout_set_mfact(oriel_layout_params *p, float mfact);
/* Master count for the master-stack layout (the remaining surfaces stack right). */
void oriel_layout_set_nmaster(oriel_layout_params *p, int nmaster);
/* Rotate the session's layout kind (rows -> columns -> stacked -> master-stack -> full -> rows). */
void oriel_layout_cycle_kind(oriel_layout_params *p); /* next layout */

#ifdef __cplusplus
}
#endif

#endif
