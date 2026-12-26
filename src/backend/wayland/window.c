/* oriel_wl_window (v0.3): xdg-shell toplevels/popups and wlr-layer-shell
 * surfaces wrapped in one backend-neutral window type.
 *
 * Events flow into the connection's session as ORIEL_EV_*:
 *   xdg_toplevel.configure / layer.configure  -> SURFACE_GEOM (after ack()
 *                                               the app redraws)
 *   xdg_toplevel.close                        -> SURFACE_STATE CLOSE flag
 *   xdg_wm_base.ping                          -> automatic pong
 *   frame callback                            -> oriel_wl_frame_cb
 */
#include "wl_int.h"

#include <stdlib.h>
#include <string.h>

#include "xdg_shell_protocol.h"
#include "layer_shell_protocol.h"

#include "oriel/log.h"
#include "oriel/event.h"

struct oriel_wl_window {
    oriel_wl_conn    *conn;
    int              role;
    struct wl_surface *surface;
    struct wl_callback *frame_cb;      /* pending frame callback      */
    oriel_wl_frame_cb frame_cb_fn;
    void            *frame_cb_ud;
    bool             frame_pending;

    /* role object (exactly one) */
    union {
        struct xdg_toplevel      *toplevel;
        struct xdg_popup         *popup;
        struct zwlr_layer_surface_v1 *layer;
    } r;

    struct xdg_wm_base *wm_base;
    struct xdg_surface *xdg_surface;

    /* configure bookkeeping */
    int  cfg_w, cfg_h;
    bool have_configure;   /* got at least one; ack pending */
    bool ack_pending;
    bool closed;
    uint32_t state_flags;  /* ORIEL_STATE_* */
};

/* ---- xdg_wm_base: ping/pong --------------------------------------------- */

static void wm_base_ping(void *data, struct xdg_wm_base *wm, uint32_t serial)
{
    ORIEL_UNUSED(data);
    xdg_wm_base_pong(wm, serial);
}

static const xdg_wm_base_listener wm_base_listener = {
    .ping = wm_base_ping,
};

/* ---- frame callbacks ------------------------------------------------------ */

static void frame_done(void *data, struct wl_callback *cb, uint32_t t)
{
    oriel_wl_window *w = data;
    ORIEL_UNUSED(t);
    if (w->frame_cb != cb)
        return;
    wl_callback_destroy(cb);
    w->frame_cb = NULL;
    w->frame_pending = false;
    if (w->frame_cb_fn)
        w->frame_cb_fn(w->frame_cb_ud);
}

static const struct wl_callback_listener frame_listener = {
    .done = frame_done,
};

/* Frame callbacks requested without a window wrapper, tracked per
 * connection (§3.1: was a file-scope static capped at 32) behind a
 * growable pointer array.  Each frame_req is heap-allocated so the
 * wl_callback's user data stays stable across growth.  Linear scan:
 * few at a time. */
typedef struct frame_req {
    struct wl_callback *cb;
    oriel_wl_frame_cb   fn;
    void               *ud;
    oriel_wl_conn      *conn;
} frame_req;

static void req_frame_done(void *data, struct wl_callback *cb, uint32_t t)
{
    ORIEL_UNUSED(t);
    frame_req *r = data;
    wl_callback_destroy(cb);
    oriel_wl_conn *c = r->conn;
    for (size_t i = 0; i < c->n_frame_reqs; i++) {
        if (c->frame_reqs[i] == r) {
            c->frame_reqs[i] = c->frame_reqs[c->n_frame_reqs - 1];
            c->n_frame_reqs--;
            break;
        }
    }
    if (r->fn)
        r->fn(r->ud);
    free(r);
}

/* Free every still-pending request (disconnect: the callbacks die
 * with the display). */
__attribute__((visibility("hidden"))) void oriel_wl_frame_reqs_finish(oriel_wl_conn *c)
{
    if (!c) return;
    for (size_t i = 0; i < c->n_frame_reqs; i++) {
        wl_callback_destroy(c->frame_reqs[i]->cb);
        free(c->frame_reqs[i]);
    }
    free(c->frame_reqs);
    c->frame_reqs = NULL;
    c->n_frame_reqs = 0;
}

static const struct wl_callback_listener req_frame_listener = {
    .done = req_frame_done,
};

bool oriel_wl_request_frame(void *wl_surface, oriel_wl_frame_cb cb, void *ud)
{
    if (!wl_surface || !cb) return false;
    struct wl_surface *s = wl_surface;
    /* the connection owns the request: the surface's user data is its
     * oriel_wl_window (set at window creation) */
    oriel_wl_window *win = wl_surface_get_user_data(s);
    if (!win || !win->conn) return false;
    struct wl_callback *c = wl_surface_frame(s);
    if (!c) return false;

    /* no cap: grow the per-connection pointer array */
    frame_req *r = oriel_xcalloc(1, sizeof(*r));
    r->cb  = c;
    r->fn  = cb;
    r->ud  = ud;
    r->conn = win->conn;
    win->conn->frame_reqs = oriel_xrealloc(
        win->conn->frame_reqs,
        (win->conn->n_frame_reqs + 1) * sizeof(frame_req *));
    win->conn->frame_reqs[win->conn->n_frame_reqs++] = r;
    wl_callback_add_listener(c, &req_frame_listener, r);
    return true;
}

/* ---- toplevel events ------------------------------------------------------ */

static void toplevel_configure(void *data, struct xdg_toplevel *t,
                                int32_t w, int32_t h, struct wl_array *states)
{
    oriel_wl_window *win = data;
    ORIEL_UNUSED(t);
    ORIEL_UNUSED(states);
    win->cfg_w = w;
    win->cfg_h = h;
    win->have_configure = true;
    win->ack_pending = true;
}

static void toplevel_close(void *data, struct xdg_toplevel *t)
{
    oriel_wl_window *win = data;
    ORIEL_UNUSED(t);
    win->closed = true;
    oriel_event e = {
        .type = ORIEL_EV_SURFACE_STATE,
        .u.state.flags = 0,   /* close signalled by the CLOSED query API */
    };
    if (win->conn->session)
        oriel_session_dispatch(win->conn->session, &e);
}

static const xdg_toplevel_listener toplevel_listener = {
    .configure = toplevel_configure,
    .close = toplevel_close,
};

/* ---- popup events --------------------------------------------------------- */

static void popup_configure(void *data, struct xdg_popup *p,
                             int32_t x, int32_t y, int32_t w, int32_t h)
{
    oriel_wl_window *win = data;
    ORIEL_UNUSED(p); ORIEL_UNUSED(x); ORIEL_UNUSED(y);
    win->cfg_w = w;
    win->cfg_h = h;
    win->have_configure = true;
    win->ack_pending = true;
}

static void popup_done(void *data, struct xdg_popup *p)
{
    oriel_wl_window *win = data;
    ORIEL_UNUSED(p);
    win->closed = true;
}

static const xdg_popup_listener popup_listener = {
    .configure = popup_configure,
    .popup_done = popup_done,
};

/* ---- xdg_surface (toplevel + popup) --------------------------------------- */

static void xdg_surface_configure(void *data, struct xdg_surface *xdg,
                                  uint32_t serial)
{
    oriel_wl_window *win = data;
    ORIEL_UNUSED(xdg);
    xdg_surface_ack_configure(win->xdg_surface, serial);
    win->ack_pending = false;
    oriel_event e = {
        .type = ORIEL_EV_SURFACE_GEOM,
        .u.geom = { .w = win->cfg_w, .h = win->cfg_h },
    };
    if (win->conn->session)
        oriel_session_dispatch(win->conn->session, &e);
}

static const xdg_surface_listener xdg_surface_listen = {
    .configure = xdg_surface_configure,
};

/* ---- layer-surface events --------------------------------------------------- */

static void layer_configure(void *data, struct zwlr_layer_surface_v1 *l,
                            uint32_t serial, uint32_t w, uint32_t h)
{
    oriel_wl_window *win = data;
    ORIEL_UNUSED(l);
    zwlr_layer_surface_v1_ack_configure(l, serial);
    win->cfg_w = (int)w;
    win->cfg_h = (int)h;
    win->have_configure = true;
    win->ack_pending = false;
    oriel_event e = {
        .type = ORIEL_EV_SURFACE_GEOM,
        .u.geom = { .w = w, .h = h },
    };
    if (win->conn->session)
        oriel_session_dispatch(win->conn->session, &e);
}

static void layer_closed(void *data, struct zwlr_layer_surface_v1 *l)
{
    oriel_wl_window *win = data;
    ORIEL_UNUSED(l);
    win->closed = true;
}

static const zwlr_layer_surface_v1_listener layer_listener = {
    .configure = layer_configure,
    .closed = layer_closed,
};

/* ---- creation -------------------------------------------------------------- */

/* set_opaque needs a wl_compositor; windows remember their conn so the
 * surface->window lookup goes through a small registry. */
#define OPAQUE_WIN_MAX 64
/* §3.1/§3.3: the opaque-region lookup is per surface via the
 * wl_surface's user data (set at window creation) — the old
 * file-scope OPAQUE_WINS[64] array was a shared cap across every
 * connection in the process. */

oriel_wl_window *oriel_wl_window_new(oriel_wl_conn *c,
                                     const oriel_wl_window_info *info)
{
    if (!c || !info) return NULL;
    struct wl_compositor *comp =
        oriel_wl_bind_versioned(c, "wl_compositor", 4);
    if (!comp) {
        oriel_warn("wl-window: no wl_compositor global");
        return NULL;
    }

    oriel_wl_window *w = oriel_xcalloc(1, sizeof(*w));
    if (!w) return NULL;
    w->conn = c;
    w->role = info->role;

    w->surface = wl_compositor_create_surface(comp);
    if (!w->surface) goto fail;
    wl_proxy_set_user_data((struct wl_proxy *)w->surface, w);

    switch (info->role) {
    case ORIEL_WL_ROLE_TOPLEVEL:
    case ORIEL_WL_ROLE_POPUP: {
        w->wm_base = oriel_wl_bind_versioned(c, "xdg_wm_base", 3);
        if (!w->wm_base) {
            oriel_warn("wl-window: no xdg_wm_base global");
            goto fail;
        }
        xdg_wm_base_add_listener(w->wm_base, &wm_base_listener, w);
        w->xdg_surface =
            xdg_wm_base_get_xdg_surface(w->wm_base, w->surface);
        if (!w->xdg_surface) goto fail;
        xdg_surface_add_listener(w->xdg_surface, &xdg_surface_listen, w);

        if (info->role == ORIEL_WL_ROLE_TOPLEVEL) {
            w->r.toplevel = xdg_surface_get_toplevel(w->xdg_surface);
            if (!w->r.toplevel) goto fail;
            xdg_toplevel_add_listener(w->r.toplevel, &toplevel_listener, w);
            if (info->title)
                xdg_toplevel_set_title(w->r.toplevel, info->title);
            if (info->app_id)
                xdg_toplevel_set_app_id(w->r.toplevel, info->app_id);
            if (info->width > 0 && info->height > 0)
                xdg_toplevel_set_min_size(w->r.toplevel,
                                          info->width, info->height);
        } else {
            /* popup: position at parent's pointer; requires a parent
             * xdg_surface — v0.3 scope: popups hang off the given output
             * toplevel via a positioner at (0,0).  The positioner must be
             * configured before get_popup. */
            struct xdg_positioner *pos =
                xdg_wm_base_create_positioner(w->wm_base);
            if (!pos) goto fail;
            xdg_positioner_set_size(pos,
                                    info->width > 0 ? info->width : 100,
                                    info->height > 0 ? info->height : 50);
            xdg_positioner_set_anchor_rect(pos, 0, 0, 1, 1);
            xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_BOTTOM_LEFT);
            xdg_positioner_set_gravity(pos,
                                       XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
            w->r.popup = xdg_surface_get_popup(w->xdg_surface, NULL, pos);
            xdg_positioner_destroy(pos);
            if (!w->r.popup) goto fail;
            xdg_popup_add_listener(w->r.popup, &popup_listener, w);
        }
        /* Initial commit; the first configure arrives with real size. */
        wl_surface_commit(w->surface);
        break;
    }
    case ORIEL_WL_ROLE_LAYER: {
        struct zwlr_layer_shell_v1 *ls =
            oriel_wl_bind_versioned(c, "zwlr_layer_shell_v1", 4);
        if (!ls) {
            oriel_warn("wl-window: no zwlr_layer_shell_v1 global "
                       "(compositor lacks layer-shell)");
            goto fail;
        }
        struct wl_output *out = info->wl_output;
        w->r.layer = zwlr_layer_shell_v1_get_layer_surface(
            ls, w->surface, out, info->layer & 3,
            info->title ? info->title : "oriel");
        if (!w->r.layer) goto fail;
        zwlr_layer_surface_v1_add_listener(w->r.layer, &layer_listener, w);
        zwlr_layer_surface_v1_set_anchor(w->r.layer, info->anchor);
        if (info->exclusive_zone >= -1)
            zwlr_layer_surface_v1_set_exclusive_zone(w->r.layer,
                                                    info->exclusive_zone);
        zwlr_layer_surface_v1_set_keyboard_interactivity(
            w->r.layer,
            info->keyboard_interactive
                ? ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE
                : ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
        /* 0 in a dimension means 'fill the anchored edges' — send
         * unconditionally so the compositor always gets a size hint. */
        zwlr_layer_surface_v1_set_size(w->r.layer,
                                       info->width, info->height);
        /* Initial commit; configure arrives with the assigned size. */
        wl_surface_commit(w->surface);
        break;
    }
    default:
        goto fail;
    }
    return w;

fail:
    oriel_wl_window_destroy(w);
    return NULL;
}

void oriel_wl_window_destroy(oriel_wl_window *w)
{
    if (!w) return;
    if (w->frame_cb)
        wl_callback_destroy(w->frame_cb);
    switch (w->role) {
    case ORIEL_WL_ROLE_TOPLEVEL:
        if (w->r.toplevel) xdg_toplevel_destroy(w->r.toplevel);
        break;
    case ORIEL_WL_ROLE_POPUP:
        if (w->r.popup) xdg_popup_destroy(w->r.popup);
        break;
    case ORIEL_WL_ROLE_LAYER:
        if (w->r.layer) zwlr_layer_surface_v1_destroy(w->r.layer);
        break;
    }
    if (w->xdg_surface) xdg_surface_destroy(w->xdg_surface);
    if (w->surface) wl_surface_destroy(w->surface);
    free(w);
}

void *oriel_wl_window_surface(oriel_wl_window *w)
{
    return w ? w->surface : NULL;
}

void oriel_wl_window_get_size(const oriel_wl_window *w, int *width, int *height)
{
    if (width)  *width  = w ? w->cfg_w : 0;
    if (height) *height = w ? w->cfg_h : 0;
}

void oriel_wl_window_ack_configure(oriel_wl_window *w)
{
    /* xdg_surface.configure handler acks automatically; layer configures
     * are acked in their handler too.  Kept for API compatibility. */
    ORIEL_UNUSED(w);
}

void oriel_wl_window_set_title(oriel_wl_window *w, const char *title)
{
    if (w && w->role == ORIEL_WL_ROLE_TOPLEVEL && title)
        xdg_toplevel_set_title(w->r.toplevel, title);
}

void oriel_wl_window_set_app_id(oriel_wl_window *w, const char *app_id)
{
    if (w && w->role == ORIEL_WL_ROLE_TOPLEVEL && app_id)
        xdg_toplevel_set_app_id(w->r.toplevel, app_id);
}

/* ---- per-window frame scheduling ------------------------------------------- */

__attribute__((visibility("hidden"))) bool oriel_wl_window_frame(oriel_wl_window *w, oriel_wl_frame_cb cb, void *ud)
{
    if (!w || !w->surface || !cb) return false;
    if (w->frame_pending)
        return true;   /* already scheduled */
    struct wl_callback *c = wl_surface_frame(w->surface);
    if (!c) return false;
    wl_callback_add_listener(c, &frame_listener, w);
    w->frame_cb = c;
    w->frame_cb_fn = cb;
    w->frame_cb_ud = ud;
    w->frame_pending = true;
    return true;
}

/* ---- opaque-region hints ------------------------------------------------------ */

void oriel_wl_surface_set_opaque(void *wl_surface, int w, int h)
{
    struct wl_surface *s = wl_surface;
    if (!s || w <= 0 || h <= 0) return;
    oriel_wl_window *win = wl_surface_get_user_data(s);
    if (!win) return;
    oriel_wl_conn *conn = win->conn;
    struct wl_compositor *comp = oriel_wl_bind_versioned(conn,
                                                          "wl_compositor", 4);
    if (!comp) return;
    struct wl_region *r = wl_compositor_create_region(comp);
    if (!r) return;
    wl_region_add(r, 0, 0, w, h);
    wl_surface_set_opaque_region(s, r);
    wl_region_destroy(r);
}
