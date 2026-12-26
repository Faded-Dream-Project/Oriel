/* Oriel role objects (§2.1/§5) — toplevel, popup, layer surface.
 *
 * A session surface gains EXACTLY ONE role (NULL before binding);
 * role objects are children of the surface: destroying the surface
 * destroys them, and every role object carries a destroy signal
 * (fired while the object is still intact, §2.4).
 *
 * The X11 backend reports a toplevel role for every managed window,
 * so DE code branches on role without #ifdefs.  Popups are children
 * of their parent surface (they never own a session surface); layer
 * surfaces are the §6.1 chrome.
 */
#ifndef ORIEL_ROLES_H
#define ORIEL_ROLES_H

#include <stdbool.h>
#include <stdint.h>

#include "oriel/object.h"
#include "oriel/signal.h"

#ifdef __cplusplus
extern "C" {
#endif

struct oriel_surface;
struct oriel_output;

/* Concrete shapes: a backend embeds these and keeps the public
 * fields fresh; the getters below read only these fields, so DE
 * code never branches on the backend. */
typedef struct oriel_toplevel {
    oriel_object          obj;    /* destroy signal base (§2.1) */
    struct oriel_surface *sf;     /* owner; NULL once it died */
} oriel_toplevel;

typedef struct oriel_popup {
    oriel_object          obj;
    struct oriel_surface *parent;  /* the toplevel it sits on */
    int32_t x, y, w, h;             /* positioner geometry */
} oriel_popup;

typedef struct oriel_layer_surface {
    oriel_object          obj;
    struct oriel_surface *sf;        /* the DOCK-role chrome */
    struct oriel_output  *output;    /* fixed at bind time */
    int                   layer;      /* BACKGROUND..OVERLAY */
    uint32_t              anchors;    /* ZWLR anchor bits */
    int32_t               zone;       /* exclusive zone, px */
    bool                  kb;         /* keyboard interactivity */
} oriel_layer_surface;

typedef enum {
    ORIEL_ROLE_KIND_NONE = 0,
    ORIEL_ROLE_KIND_TOPLEVEL,
    ORIEL_ROLE_KIND_POPUP,
    ORIEL_ROLE_KIND_LAYER,
} oriel_role_kind;

/* The role of a session surface (NONE when it has no role object).
 * X11 managed windows report TOPLEVEL; comp toplevels TOPLEVEL; layer
 * chrome LAYER. */
oriel_role_kind oriel_surface_role_kind(const struct oriel_surface *sf);

/* The typed role object of a surface, NULL when it has none of that
 * kind.  (A surface has at most one role; at most one call returns
 * non-NULL.) */
oriel_toplevel *oriel_surface_toplevel(const struct oriel_surface *sf);
oriel_layer_surface *oriel_surface_layer(const struct oriel_surface *sf);

/* Popups never own a session surface: reach them from the parent. */
oriel_popup *oriel_surface_first_popup(const struct oriel_surface *sf);
oriel_popup *oriel_popup_next(const oriel_popup *p);

/* ---- every role object ----------------------------------------------------- */

/* Destroy signal (§2.1): fired while the object is intact; a listener
 * may destroy anything, including the owning surface (§2.4). */
oriel_signal *oriel_toplevel_destroy_signal(oriel_toplevel *t);
oriel_signal *oriel_popup_destroy_signal(oriel_popup *p);
oriel_signal *oriel_layer_surface_destroy_signal(oriel_layer_surface *l);

/* The surface this role belongs to (NULL after it died). */
struct oriel_surface *oriel_toplevel_surface(const oriel_toplevel *t);
struct oriel_surface *oriel_popup_surface(const oriel_popup *p);
struct oriel_surface *oriel_layer_surface_surface(const oriel_layer_surface *l);

/* ---- oriel_toplevel (xdg_toplevel: what a window IS) ------------------------ */

const char *oriel_toplevel_title(const oriel_toplevel *t);
const char *oriel_toplevel_app_id(const oriel_toplevel *t);
/* The toplevel's minimum size hints (0 = unset). */
void oriel_toplevel_min_size(const oriel_toplevel *t,
                             int32_t *w, int32_t *h);
/* The toplevel's maximum size hints (0 = unset). */
void oriel_toplevel_max_size(const oriel_toplevel *t,
                             int32_t *w, int32_t *h);

/* ---- oriel_popup (xdg_popup: a child of its parent) ------------------------- */

/* The parent's session surface (the toplevel this popup sits on). */
struct oriel_surface *oriel_popup_parent(const oriel_popup *p);
/* The positioner-anchored geometry, parent-relative. */
void oriel_popup_geometry(const oriel_popup *p,
                         int32_t *x, int32_t *y, int32_t *w, int32_t *h);

/* ---- oriel_layer_surface (§6.1 chrome) -------------------------------------- */

/* The output fixed at bind time (§5/§6.1: never follows a workspace). */
struct oriel_output *oriel_layer_surface_output(const oriel_layer_surface *l);
/* BACKGROUND=0, BOTTOM=1, TOP=2, OVERLAY=3 (wlr-layer-shell). */
int oriel_layer_surface_layer(const oriel_layer_surface *l);
/* ZWLR anchor bits: TOP=1 BOTTOM=2 LEFT=4 RIGHT=8. */
uint32_t oriel_layer_surface_anchors(const oriel_layer_surface *l);
/* px; -1 = none of its own (§6.1 reserves positive zones). */
int32_t oriel_layer_surface_exclusive_zone(const oriel_layer_surface *l);
/* True when the layer chrome asked for exclusive keyboard interactivity (recorded; v0.4 never focuses chrome). */
bool oriel_layer_surface_keyboard_interactive(const oriel_layer_surface *l);

#ifdef __cplusplus
}
#endif
#endif /* ORIEL_ROLES_H */
