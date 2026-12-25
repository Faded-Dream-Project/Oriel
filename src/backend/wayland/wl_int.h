/* Oriel Wayland internals — NOT installed, NOT public.
 *
 * Thin state around a libwayland-client connection. */
#ifndef ORIEL_WL_INT_H
#define ORIEL_WL_INT_H

#include <wayland-client.h>

#include "oriel/wayland.h"
#include "wm/session_priv.h"   /* oriel_object base + §2.4 ctx */
#include "oriel/list.h"
#include "oriel/map.h"
#include "oriel/util.h"

/* One discovered global. */
typedef struct oriel_wl_global_ent {
    oriel_wl_global g;
    oriel_list_link link;
} oriel_wl_global_ent;

/* Per-bound-wl_output state (v0.3): full geometry/scale/transform. */
typedef struct wl_out_state {
    struct _oriel_wl_conn *conn;   /* backpointer (fwd decl)        */
    void               *output;    /* struct wl_output*             */
    int32_t             x, y, pw, ph;
    int32_t             transform;
    int32_t             scale;
    char               make[32], model[32];
    bool               have_mode;
    oriel_list_link    link;   /* owned by conn->outputs list */
} wl_out_state;

/* One *bound* global proxy (v0.3: wl_shm, wl_seat, xdg_wm_base,
 * zwlr_layer_shell_v1, wl_compositor). */
typedef struct oriel_wl_bound {
    char              *iface;   /* owned */
    uint32_t           version;
    void              *proxy;  /* wl_proxy* */
    oriel_list_link    link;
} oriel_wl_bound;

/* window.c: free every still-pending frame request (§3.1). */
void oriel_wl_frame_reqs_finish(oriel_wl_conn *c);

typedef struct wl_seat_ctx {
    oriel_wl_conn  *conn;
    struct wl_seat *seat;
    struct wl_pointer *pointer;
    struct wl_keyboard *keyboard;
    struct wl_touch *touch;
    uint32_t mods;         /* ORIEL_MOD_* */
    uint32_t serial;       /* last input serial            */
    int32_t  pointer_x, pointer_y;
    uint32_t focus_surface; /* oriel surface id with keyboard focus */
} wl_seat_ctx;

struct oriel_wl_conn {
    oriel_object         obj;      /* base: destroy + tombstone    */
    oriel_grave          grave;
    wl_seat_ctx          seat;    /* §3.1: per-connection seat      */
    struct frame_req   **frame_reqs;  /* in-flight frame requests   */
    size_t               n_frame_reqs;
    struct wl_display  *display;
    struct wl_registry *registry;
    oriel_list          globals;
    size_t              nglobals;
    oriel_wl_globals_cb globals_cb;
    void               *globals_ud;

    /* wl_output mode events (installed by session glue). */
    oriel_wl_output_mode_cb mode_cb;
    void                   *mode_ud;
    /* Public API hook (wayland.h): fires alongside the internal one. */
    oriel_wl_output_mode_cb user_mode_cb;
    void                   *user_mode_ud;

    /* v0.3 client toolkit state. */
    void               *session;    /* oriel_session*, set by glue  */
    oriel_list          bound;      /* oriel_wl_bound entries       */
    oriel_list          outputs;    /* wl_out_state entries         */
};

/* wire.c: registry glue; the public API calls through from wayland.h. */
void oriel_wl__conn_set_session(oriel_wl_conn *c, void *session);
void *oriel_wl_bind_versioned(oriel_wl_conn *c, const char *iface,
                              uint32_t version);

/* client.c: session glue uses these. */
void oriel_wl__conn_set_mode_handler(oriel_wl_conn *c,
                                      oriel_wl_output_mode_cb cb, void *ud);
void oriel_wl__bind_outputs(oriel_wl_conn *c);

/* shm.c: anonymous-RAM fd (memfd with /dev/shm fallback), CLOEXEC,
 * sized to 'len'; screencopy.c shares it.  -1 on failure. */
int oriel_wl__memfd(size_t len);

#endif
