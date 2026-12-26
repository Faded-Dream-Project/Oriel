/* Oriel Wayland compositor — xdg-shell server side (v0.4).
 *
 * The xdg state machine maps a wl_surface onto the oriel_session model:
 * a toplevel becomes an oriel_surface the same way an X11 window does
 * (ORIEL_EV_SURFACE_MAP on first commit, layouts apply, focus orders).
 * Configure flows compositor -> client: the session's backend ops push
 * geometry, which becomes an xdg_toplevel.configure event; the client
 * acks, which is tracked for the next commit.
 *
 * State machine notes (the protocol's sharp edges):
 *  - A role (toplevel/popup) may only be assigned once per xdg_surface.
 *  - The first configure MUST arrive before the first commit with a
 *    buffer; clients wait for it.
 *  - ack_configure must match the LAST configure serial.
 *  - ping/pong liveness for unresponsive clients (close after timeout).
 */
#include "server_int.h"
#include "xdg_shell_protocol_srv.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "oriel/log.h"
#include "oriel/util.h"
#include "wm/session_int.h"

/* ---- positioner -------------------------------------------------------------- */

typedef struct comp_positioner {
    struct wl_resource *res;
    int32_t x, y, rw, rh;       /* anchor rect                    */
    int32_t w, h;               /* size (set_size)                */
    int32_t ax, ay;             /* anchor point within rect       */
    int32_t gx, gy;             /* gravity direction              */
    int32_t ox, oy;             /* offset                         */
    int32_t cs_w, cs_h;         /* constraint/parent size         */
    bool     has_size, has_anchor;
} comp_positioner;

/* handler tables + destructors defined below, used by constructors. */
static const struct xdg_toplevel_interface toplevel_handlers;
static void toplevel_res_destroy(struct wl_resource *res);
static const struct xdg_popup_interface popup_handlers;
static void popup_res_destroy(struct wl_resource *res);

static void pos_destroy(struct wl_client *client, struct wl_resource *res)
{
    ORIEL_UNUSED(client);
    wl_resource_destroy(res);
}

static void pos_set_size(struct wl_client *client, struct wl_resource *res,
                        int32_t w, int32_t h)
{
    ORIEL_UNUSED(client);
    comp_positioner *p = wl_resource_get_user_data(res);
    if (!p) return;
    if (w <= 0 || h <= 0) {
        comp_protocol_error(res, XDG_POSITIONER_ERROR_INVALID_INPUT,
                            "positioner size must be positive");
        return;
    }
    p->w = w; p->h = h;
    p->has_size = true;
}

static void pos_set_anchor_rect(struct wl_client *client, struct wl_resource *res,
                                int32_t x, int32_t y, int32_t w, int32_t h)
{
    ORIEL_UNUSED(client);
    comp_positioner *p = wl_resource_get_user_data(res);
    if (!p) return;
    if (w <= 0 || h <= 0) {
        comp_protocol_error(res, XDG_POSITIONER_ERROR_INVALID_INPUT,
                            "anchor rect must be positive");
        return;
    }
    p->x = x; p->y = y; p->rw = w; p->rh = h;
    p->has_anchor = true;
}

static void pos_set_anchor(struct wl_client *client, struct wl_resource *res,
                           enum xdg_positioner_anchor a)
{
    ORIEL_UNUSED(client);
    comp_positioner *p = wl_resource_get_user_data(res);
    if (p) p->ax = (int32_t)a;
}

static void pos_set_gravity(struct wl_client *client, struct wl_resource *res,
                            enum xdg_positioner_gravity g)
{
    ORIEL_UNUSED(client);
    comp_positioner *p = wl_resource_get_user_data(res);
    if (p) p->gy = (int32_t)g;
}

static void pos_set_constraint(struct wl_client *client, struct wl_resource *res,
                               enum xdg_positioner_constraint_adjustment ca)
{
    ORIEL_UNUSED(client); ORIEL_UNUSED(res); ORIEL_UNUSED(ca);
    /* v0.4: popups clamp into the output; fine adjustment later. */
}

static void pos_set_offset(struct wl_client *client, struct wl_resource *res,
                           int32_t x, int32_t y)
{
    ORIEL_UNUSED(client);
    comp_positioner *p = wl_resource_get_user_data(res);
    if (p) { p->ox = x; p->oy = y; }
}

static void pos_set_reactive(struct wl_client *client, struct wl_resource *res)
{
    ORIEL_UNUSED(client); ORIEL_UNUSED(res);
}

static void pos_set_parent_size(struct wl_client *client, struct wl_resource *res,
                                int32_t w, int32_t h)
{
    ORIEL_UNUSED(client); ORIEL_UNUSED(res); ORIEL_UNUSED(w); ORIEL_UNUSED(h);
}

static void pos_set_parent_configure(struct wl_client *client,
                                     struct wl_resource *res, uint32_t serial)
{
    ORIEL_UNUSED(client); ORIEL_UNUSED(res); ORIEL_UNUSED(serial);
}

static void pos_res_destroy(struct wl_resource *res)
{
    comp_positioner *p = wl_resource_get_user_data(res);
    free(p);
    wl_resource_set_user_data(res, NULL);
}

static const struct xdg_positioner_interface positioner_handlers = {
    .destroy                 = pos_destroy,
    .set_size                = pos_set_size,
    .set_anchor_rect         = pos_set_anchor_rect,
    .set_anchor              = pos_set_anchor,
    .set_gravity             = pos_set_gravity,
    .set_constraint_adjustment = pos_set_constraint,
    .set_offset              = pos_set_offset,
    .set_reactive            = pos_set_reactive,
    .set_parent_size         = pos_set_parent_size,
    .set_parent_configure    = pos_set_parent_configure,
};

/* ---- §2.1 public role objects --------------------------------------------- */

static const oriel_object_type comp_toplevel_type = {
    .name = "oriel_toplevel",
    .free_ = NULL,   /* freed by role_free with the embedding xdg_role */
};
static const oriel_object_type comp_popup_type = {
    .name = "oriel_popup",
    .free_ = NULL,
};

/* ---- xdg_surface / role glue --------------------------------------------------- */

/* Session-surface -> xdg role lookup helper (the role owns the pointer).
 * ROLE-CHECKED: role_data is a layer_role* for LAYER surfaces (same
 * field, different type) -- casting it to xdg_role* reads past the
 * smaller allocation.  Found by the exit-gate ASan run of
 * e2e_compositor (heap-buffer-overflow in this file). */
xdg_role *comp_xdg_role_of(comp_surface *cs)
{
    if (!cs || (cs->role != SURFACE_ROLE_XDG_TOPLEVEL &&
                cs->role != SURFACE_ROLE_XDG_POPUP))
        return NULL;
    return cs->role_data ? (xdg_role *)cs->role_data : NULL;
}

/* §2.1/§5: popups of a session surface, in comp-surface order. */
oriel_popup *comp_surface_first_popup(const oriel_surface *sf)
{
    if (!sf) return NULL;
    xdg_role *owner = (sf->role_kind == ORIEL_ROLE_KIND_TOPLEVEL)
                          ? sf->role_obj : NULL;
    if (!owner || !owner->surface || !owner->surface->res)
        return NULL;
    oriel_comp *c = owner->comp;
    oriel_list_link *p;
    oriel_list_foreach(&c->all_surfaces, p) {
        comp_surface *cs = oriel_list_entry(p, comp_surface, global_link);
        if (cs->role != SURFACE_ROLE_XDG_POPUP)
            continue;
        xdg_role *r = comp_xdg_role_of(cs);
        if (r && r->parent_popup == owner->surface->res)
            return &r->pub_pp;
    }
    return NULL;
}

/* Free the role.  Resource teardown order is by object id: a
 * wl_surface can die BEFORE its toplevel/popup role resource.  In
 * that case comp_xdg_surface_destroyed() already detached the role
 * from the surface (role_data cleared); here the surface pointer may
 * be stale, so it is never dereferenced — only cleared when the
 * surface is still alive (surface_alive == false). */
/* §2.1: fire the role's destroy signal once, while intact. */
static void role_emit_destroy(xdg_role *r)
{
    if (!r) return;
    if (r->role_kind == ROLE_KIND_POPUP) {
        if (!r->pub_pp.obj.tombstoned) {
            r->pub_pp.obj.tombstoned = true;
            oriel_signal_emit(&r->pub_pp.obj.destroy, &r->pub_pp);
        }
    } else {
        if (!r->pub_tl.obj.tombstoned) {
            r->pub_tl.obj.tombstoned = true;
            r->pub_tl.sf = NULL;
            oriel_signal_emit(&r->pub_tl.obj.destroy, &r->pub_tl);
        }
    }
}

static void role_free(xdg_role *r, bool surface_alive)
{
    if (!r) return;
    /* §2.1: the role's destroy signal fires while it is intact --
     * BEFORE the owning surface's (child-first).  Tombstone makes the
     * two teardown orders (surface-first, resource-first) idempotent. */
    if (surface_alive && r->surface) {
        r->surface->role = SURFACE_ROLE_NONE;
        r->surface->role_data = NULL;
    }
    if (r->session_sf) {
        r->session_sf->role_kind = 0 /* ORIEL_ROLE_KIND_NONE */;
        r->session_sf->role_obj = NULL;
    }
    role_emit_destroy(r);
    /* The popup's positioner is a role-owned copy (the client may
     * destroy the positioner resource any time after get_popup). */
    free(r->positioner_data);
    r->positioner_data = NULL;
    free(r);
}

/* State mask carried by the next xdg_toplevel.configure.  XDG state
 * values are powers of two, so the mask can be compared for dedup. */
uint32_t comp_xdg_state_bits(oriel_comp *c, comp_surface *cs,
                             oriel_surface *sf)
{
    uint32_t bits = 0;
    if (sf && sf->info.maximized)
        bits |= 1u << XDG_TOPLEVEL_STATE_MAXIMIZED;
    if (sf && sf->info.fullscreen)
        bits |= 1u << XDG_TOPLEVEL_STATE_FULLSCREEN;
    /* xdg-shell: "activated: the surface is currently active" -- the
     * keyboard focus, not merely visibility. */
    if (cs && c && c->seat.kb_focus == cs)
        bits |= 1u << XDG_TOPLEVEL_STATE_ACTIVATED;
    return bits;
}

/* Send a toplevel configure reflecting the session's committed geometry
 * and state.  xdg-shell: configure "asks the client to resize its
 * toplevel surface or to change its state"; fullscreen/maximized are
 * carried in the state array alongside the output-sized geometry. */
static void toplevel_send_configure(oriel_comp *c, xdg_role *r)
{
    oriel_surface *sf = r->session_sf;
    int32_t w = sf ? sf->info.w : 0;
    int32_t h = sf ? sf->info.h : 0;
    if (!r->configured) {
        /* First configure: send current size (0 = client picks). */
    }
    uint32_t bits = comp_xdg_state_bits(c, r->surface, sf);
    struct wl_array states;
    wl_array_init(&states);
    if (bits & (1u << XDG_TOPLEVEL_STATE_MAXIMIZED)) {
        uint32_t *st = wl_array_add(&states, sizeof(uint32_t));
        if (st) *st = XDG_TOPLEVEL_STATE_MAXIMIZED;
    }
    if (bits & (1u << XDG_TOPLEVEL_STATE_FULLSCREEN)) {
        uint32_t *st = wl_array_add(&states, sizeof(uint32_t));
        if (st) *st = XDG_TOPLEVEL_STATE_FULLSCREEN;
    }
    if (bits & (1u << XDG_TOPLEVEL_STATE_ACTIVATED)) {
        uint32_t *st = wl_array_add(&states, sizeof(uint32_t));
        if (st) *st = XDG_TOPLEVEL_STATE_ACTIVATED;
    }
    r->pending_w = w;
    r->pending_h = h;
    r->pending_states = bits;
    r->last_configure_serial = comp_next_serial(c);
    xdg_toplevel_srv_send_configure(r->role_res, w, h, &states);
    xdg_surface_srv_send_configure(r->xdg_surface, r->last_configure_serial);
    wl_array_release(&states);
    r->configured = true;
    r->acked = false;
}

/* Send a popup configure at its positioner-computed position. */
static void popup_send_configure(oriel_comp *c, xdg_role *r)
{
    ORIEL_UNUSED(c);
    comp_positioner *p = r->positioner_data;
    /* §2.1 public popup object: the parent link + the geometry this
     * configure will use (resolved once; popups do not move). */
    if (!r->pub_pp.parent && r->parent_popup) {
        comp_surface *parent_cs = comp_surface_from_res(r->parent_popup);
        if (parent_cs) {
            xdg_role *pr = comp_xdg_role_of(parent_cs);
            if (pr && pr->session_sf)
                r->pub_pp.parent = pr->session_sf;
        }
    }
    int32_t x = 0, y = 0, w = 0, h = 0;
    if (p) {
        /* Anchor inside the anchor rect per anchor enum, gravity shifts
         * the popup outwards; v0.4 uses the simple center-bottom default
         * plus offset, clamped to the output. */
        x = p->x + p->ox;
        y = p->y + p->rh + p->oy;   /* default: below the anchor rect */
        w = p->w; h = p->h;
        if (x < 0) x = 0;
        if (y < 0) y = 0;
    }
    r->last_configure_serial = comp_next_serial(c);
    xdg_popup_srv_send_configure(r->role_res, x, y, w, h);
    xdg_surface_srv_send_configure(r->xdg_surface, r->last_configure_serial);
    r->configured = true;
    r->acked = false;
}

/* ---- xdg_surface handlers ------------------------------------------------------- */

static void xg_destroy(struct wl_client *client, struct wl_resource *res)
{
    ORIEL_UNUSED(client);
    wl_resource_destroy(res);
}

static void xg_get_toplevel(struct wl_client *client, struct wl_resource *res,
                           uint32_t id)
{
    comp_surface *cs = wl_resource_get_user_data(res);
    if (!cs) return;
    if (cs->role != SURFACE_ROLE_NONE) {
        comp_protocol_error(res, XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED,
                            "xdg_surface already has a role");
        return;
    }
    struct wl_resource *tl_res =
        wl_resource_create(client, &xdg_toplevel_interface,
                           wl_resource_get_version(res), id);
    if (!tl_res) { wl_client_post_no_memory(client); return; }
    xdg_role *r = oriel_xcalloc(1, sizeof(*r));
    r->surface = cs;
    r->comp = cs->comp;
    r->client = cs->client;
    r->role_res = tl_res;
    r->xdg_surface = res;
    r->role_kind = ROLE_KIND_TOPLEVEL;
    oriel_object_init(&r->pub_tl.obj, &comp_toplevel_type, NULL);
    r->pub_tl.sf = NULL;   /* set at map, cleared at teardown */
    cs->role = SURFACE_ROLE_XDG_TOPLEVEL;
    cs->role_data = r;
    wl_resource_set_implementation(tl_res, &toplevel_handlers, r, toplevel_res_destroy);
}

static void xg_get_popup(struct wl_client *client, struct wl_resource *res,
                         uint32_t id, struct wl_resource *parent,
                         struct wl_resource *positioner)
{
    comp_surface *cs = wl_resource_get_user_data(res);
    comp_positioner *p = positioner ? wl_resource_get_user_data(positioner) : NULL;
    if (!cs) return;
    if (cs->role != SURFACE_ROLE_NONE) {
        comp_protocol_error(res, XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED,
                            "xdg_surface already has a role");
        return;
    }
    if (!p || !p->has_size || !p->has_anchor) {
        comp_protocol_error(res, XDG_WM_BASE_ERROR_INVALID_POSITIONER,
                            "positioner needs size and anchor rect");
        return;
    }
    struct wl_resource *pop_res =
        wl_resource_create(client, &xdg_popup_interface,
                           wl_resource_get_version(res), id);
    if (!pop_res) { wl_client_post_no_memory(client); return; }
    xdg_role *r = oriel_xcalloc(1, sizeof(*r));
    r->surface = cs;
    r->comp = cs->comp;
    r->client = cs->client;
    r->role_res = pop_res;
    r->xdg_surface = res;
    r->parent_popup = parent;
    /* Deep-copy the positioner state: the wl_resource the client passed
     * can be destroyed at any time while the popup lives. */
    comp_positioner *pc = oriel_xcalloc(1, sizeof(*pc));
    *pc = *p;
    r->positioner_data = pc;
    r->role_kind = ROLE_KIND_POPUP;
    oriel_object_init(&r->pub_pp.obj, &comp_popup_type, NULL);
    r->pub_pp.parent = NULL;   /* resolved at first configure */
    r->pub_pp.x = pc->ox;
    r->pub_pp.y = pc->oy;
    r->pub_pp.w = pc->w;
    r->pub_pp.h = pc->h;
    cs->role = SURFACE_ROLE_XDG_POPUP;
    cs->role_data = r;
    wl_resource_set_implementation(pop_res, &popup_handlers, r, popup_res_destroy);
}

static void xg_set_window_geometry(struct wl_client *client,
                                   struct wl_resource *res,
                                   int32_t x, int32_t y, int32_t w, int32_t h)
{
    ORIEL_UNUSED(client);
    comp_surface *cs = wl_resource_get_user_data(res);
    if (!cs) return;
    xdg_role *r = comp_xdg_role_of(cs);
    if (!r || !r->session_sf) return;
    /* The window-geometry request describes where the actual window
     * (excluding shadows) lives in surface space.  v0.4 records it as
     * the surface's visible size. */
    r->win_x = x; r->win_y = y; r->win_w = w; r->win_h = h;
    oriel_surface_info *info = (oriel_surface_info *)
        oriel_surface_get_info(r->session_sf);
    if (info && w > 0 && h > 0) {
        info->w = w;
        info->h = h;
    }
}

static void xg_ack_configure(struct wl_client *client, struct wl_resource *res,
                             uint32_t serial)
{
    ORIEL_UNUSED(client);
    comp_surface *cs = wl_resource_get_user_data(res);
    if (!cs) return;
    xdg_role *r = comp_xdg_role_of(cs);
    if (!r) return;
    if (serial != r->last_configure_serial) {
        /* The protocol allows acking an older configure only if no
         * newer one was sent; track the latest ack. */
        oriel_debug("comp: xdg ack %u (last %u)", serial,
                    r->last_configure_serial);
    }
    r->acked = true;
    r->acked_serial = serial;
}

static const struct xdg_surface_interface xdg_surface_handlers = {
    .destroy              = xg_destroy,
    .get_toplevel         = xg_get_toplevel,
    .get_popup            = xg_get_popup,
    .set_window_geometry  = xg_set_window_geometry,
    .ack_configure        = xg_ack_configure,
};

/* ---- toplevel handlers ------------------------------------------------------------ */

static void tl_destroy(struct wl_client *client, struct wl_resource *res)
{
    ORIEL_UNUSED(client);
    wl_resource_destroy(res);
}

static void tl_set_title(struct wl_client *client, struct wl_resource *res,
                         const char *title)
{
    ORIEL_UNUSED(client);
    xdg_role *r = wl_resource_get_user_data(res);
    if (!r || !title) return;
    snprintf(r->title, sizeof(r->title), "%s", title);
    if (r->session_sf) {
        oriel_surface_info *info = (oriel_surface_info *)
            oriel_surface_get_info(r->session_sf);
        if (info) {
            snprintf(info->title, sizeof(info->title), "%s", title);
            oriel_session *s = r->session_sf->session;
            oriel_event ev = {
                .type = ORIEL_EV_SURFACE_TITLE,
                .surface = r->session_sf->id,
            };
            oriel_session_dispatch(s, &ev);
        }
    }
    comp_client *cl = r->surface ? r->surface->client : NULL;
    if (cl)
        snprintf(cl->title, sizeof(cl->title), "%s", title);
}

static void tl_set_app_id(struct wl_client *client, struct wl_resource *res,
                          const char *app_id)
{
    ORIEL_UNUSED(client);
    xdg_role *r = wl_resource_get_user_data(res);
    if (!r || !app_id) return;
    snprintf(r->appid, sizeof(r->appid), "%s", app_id);
    if (r->session_sf) {
        oriel_surface_info *info = (oriel_surface_info *)
            oriel_surface_get_info(r->session_sf);
        if (info) {
            snprintf(info->appid, sizeof(info->appid), "%s", app_id);
            oriel_session *s = r->session_sf->session;
            oriel_event ev = {
                .type = ORIEL_EV_SURFACE_APPID,
                .surface = r->session_sf->id,
            };
            oriel_session_dispatch(s, &ev);
        }
    }
    comp_client *cl = r->surface ? r->surface->client : NULL;
    if (cl)
        snprintf(cl->appid, sizeof(cl->appid), "%s", app_id);
}

/* §4 (API.md): xdg requests become ORIEL_EV_SURFACE_REQUEST the DE
 * answers -- nothing is applied by default.  Granting shows up in the
 * next xdg_toplevel.configure; refusing means it never does. */
static void xdg_request(xdg_role *r, oriel_request rq)
{
    if (!r || !r->session_sf || !r->surface || !r->surface->comp ||
        !r->surface->comp->session)
        return;
    oriel_session_request(r->surface->comp->session, r->session_sf, &rq);
}

/* §4: xdg move/resize are "begin interactive drag" REQUESTS.  The
 * serial of the triggering input rides along; granting means the DE
 * calls oriel_surface_begin_move / begin_resize.  The (deprecated)
 * seat parameter is ignored. */
static void tl_move(struct wl_client *client, struct wl_resource *res,
                    struct wl_resource *seat, uint32_t serial)
{
    ORIEL_UNUSED(client); ORIEL_UNUSED(seat);
    xdg_request(wl_resource_get_user_data(res),
               (oriel_request){ .kind = ORIEL_REQUEST_MOVE,
                                .serial = serial });
}

static void tl_resize(struct wl_client *client, struct wl_resource *res,
                      struct wl_resource *seat, uint32_t serial,
                      enum xdg_toplevel_resize_edge edges)
{
    ORIEL_UNUSED(client); ORIEL_UNUSED(seat);
    xdg_request(wl_resource_get_user_data(res),
               (oriel_request){ .kind = ORIEL_REQUEST_RESIZE,
                                .serial = serial,
                                .edges = (uint32_t)edges });
}

static void tl_show_window_menu(struct wl_client *client, struct wl_resource *res,
                                struct wl_resource *seat, uint32_t serial,
                                int32_t x, int32_t y)
{
    ORIEL_UNUSED(client); ORIEL_UNUSED(seat); ORIEL_UNUSED(serial);
    ORIEL_UNUSED(res); ORIEL_UNUSED(x); ORIEL_UNUSED(y);
}

static void tl_set_max_size(struct wl_client *client, struct wl_resource *res,
                            int32_t w, int32_t h)
{
    ORIEL_UNUSED(client);
    xdg_role *r = wl_resource_get_user_data(res);
    if (!r) return;
    r->max_w = w; r->max_h = h;
    if (r->session_sf) {
        oriel_surface_info *info = (oriel_surface_info *)
            oriel_surface_get_info(r->session_sf);
        if (info) { info->max_w = w; info->max_h = h; }
    }
}

static void tl_set_min_size(struct wl_client *client, struct wl_resource *res,
                            int32_t w, int32_t h)
{
    ORIEL_UNUSED(client);
    xdg_role *r = wl_resource_get_user_data(res);
    if (!r) return;
    r->min_w = w; r->min_h = h;
    if (r->session_sf) {
        oriel_surface_info *info = (oriel_surface_info *)
            oriel_surface_get_info(r->session_sf);
        if (info) { info->min_w = w; info->min_h = h; }
    }
}

static void tl_set_maximized(struct wl_client *client, struct wl_resource *res)
{
    ORIEL_UNUSED(client);
    xdg_request(wl_resource_get_user_data(res),
               (oriel_request){ .kind = ORIEL_REQUEST_MAXIMIZE,
                                .action = ORIEL_REQUEST_ON });
}

static void tl_unset_maximized(struct wl_client *client, struct wl_resource *res)
{
    ORIEL_UNUSED(client);
    xdg_request(wl_resource_get_user_data(res),
               (oriel_request){ .kind = ORIEL_REQUEST_MAXIMIZE,
                                .action = ORIEL_REQUEST_OFF });
}

static void tl_set_fullscreen(struct wl_client *client, struct wl_resource *res,
                              struct wl_resource *output)
{
    ORIEL_UNUSED(client); ORIEL_UNUSED(output);
    xdg_role *r = wl_resource_get_user_data(res);
    if (r) r->fullscreen_requested = true;
    xdg_request(r, (oriel_request){ .kind = ORIEL_REQUEST_FULLSCREEN,
                                    .action = ORIEL_REQUEST_ON });
}

static void tl_unset_fullscreen(struct wl_client *client, struct wl_resource *res)
{
    ORIEL_UNUSED(client);
    xdg_role *r = wl_resource_get_user_data(res);
    if (r) r->fullscreen_requested = false;
    xdg_request(r, (oriel_request){ .kind = ORIEL_REQUEST_FULLSCREEN,
                                    .action = ORIEL_REQUEST_OFF });
}

static void tl_set_minimized(struct wl_client *client, struct wl_resource *res)
{
    ORIEL_UNUSED(client);
    xdg_request(wl_resource_get_user_data(res),
               (oriel_request){ .kind = ORIEL_REQUEST_MINIMIZE });
}

static void tl_set_parent(struct wl_client *client, struct wl_resource *res,
                          struct wl_resource *parent)
{
    ORIEL_UNUSED(client); ORIEL_UNUSED(res); ORIEL_UNUSED(parent);
}

static const struct xdg_toplevel_interface toplevel_handlers = {
    .destroy            = tl_destroy,
    .set_parent         = tl_set_parent,
    .set_title          = tl_set_title,
    .set_app_id         = tl_set_app_id,
    .show_window_menu   = tl_show_window_menu,
    .move               = tl_move,
    .resize             = tl_resize,
    .set_max_size       = tl_set_max_size,
    .set_min_size       = tl_set_min_size,
    .set_maximized      = tl_set_maximized,
    .unset_maximized    = tl_unset_maximized,
    .set_fullscreen     = tl_set_fullscreen,
    .unset_fullscreen   = tl_unset_fullscreen,
    .set_minimized      = tl_set_minimized,
};

/* ---- popup handlers ------------------------------------------------------------ */

static void pop_destroy(struct wl_client *client, struct wl_resource *res)
{
    ORIEL_UNUSED(client);
    wl_resource_destroy(res);
}

static void pop_grab(struct wl_client *client, struct wl_resource *res,
                     struct wl_resource *seat, uint32_t serial)
{
    ORIEL_UNUSED(client); ORIEL_UNUSED(res);
    ORIEL_UNUSED(seat); ORIEL_UNUSED(serial);
    /* v0.4: popups are positioning-only (menus stay with the client). */
}

static void pop_reposition(struct wl_client *client, struct wl_resource *res,
                           struct wl_resource *positioner, uint32_t token)
{
    ORIEL_UNUSED(client); ORIEL_UNUSED(positioner); ORIEL_UNUSED(token);
    ORIEL_UNUSED(res);
}

static const struct xdg_popup_interface popup_handlers = {
    .destroy    = pop_destroy,
    .grab       = pop_grab,
    .reposition = pop_reposition,
};

/* ---- resource destructors (roles die with their resources) ------------------------ */

static void toplevel_res_destroy(struct wl_resource *res)
{
    xdg_role *r = wl_resource_get_user_data(res);
    if (!r) return;
    /* The wl_surface may already be gone (lower id destroys first):
     * all teardown goes through r->comp/r->client, never r->surface. */
    if (r->session_sf) {
        oriel_session_remove_surface(r->comp->session, r->session_sf);
        r->session_sf = NULL;
    }
    if (r->client && r->client->session_sf)
        r->client->session_sf = NULL;
    role_free(r, r->surface != NULL);
    wl_resource_set_user_data(res, NULL);
}

static void popup_res_destroy(struct wl_resource *res)
{
    xdg_role *r = wl_resource_get_user_data(res);
    if (!r) return;
    role_free(r, r->surface != NULL);
    wl_resource_set_user_data(res, NULL);
}

static void xdg_surface_res_destroy(struct wl_resource *res)
{
    /* The xdg_surface resource holds no private state of its own: the
     * role (toplevel/popup) owns everything and is freed by its own
     * destructor.  Clear the back-pointer in the surface. */
    comp_surface *cs = wl_resource_get_user_data(res);
    if (cs)
        cs->xdg_surface_res = NULL;
}

/* ---- xdg_wm_base handlers ---------------------------------------------------------- */

static void base_destroy(struct wl_client *client, struct wl_resource *res)
{
    ORIEL_UNUSED(client);
    wl_resource_destroy(res);
}

static void base_create_positioner(struct wl_client *client,
                                   struct wl_resource *res, uint32_t id)
{
    ORIEL_UNUSED(res);
    comp_positioner *p = oriel_xcalloc(1, sizeof(*p));
    struct wl_resource *pres =
        wl_resource_create(client, &xdg_positioner_interface,
                           wl_resource_get_version(res), id);
    if (!pres) { free(p); wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(pres, &positioner_handlers, p,
                                   pos_res_destroy);
}

static void base_get_xdg_surface(struct wl_client *client,
                                 struct wl_resource *res, uint32_t id,
                                 struct wl_resource *surface)
{
    comp_surface *cs = surface ? wl_resource_get_user_data(surface) : NULL;
    if (!cs) {
        wl_resource_post_error(res, XDG_WM_BASE_ERROR_INVALID_SURFACE_STATE,
                               "xdg surface requires a wl_surface");
        return;
    }
    struct wl_resource *xres =
        wl_resource_create(client, &xdg_surface_interface,
                           wl_resource_get_version(res), id);
    if (!xres) { wl_client_post_no_memory(client); return; }
    cs->xdg_surface_res = xres;
    wl_resource_set_implementation(xres, &xdg_surface_handlers, cs,
                                   xdg_surface_res_destroy);
}

static void base_pong(struct wl_client *client, struct wl_resource *res,
                      uint32_t serial)
{
    ORIEL_UNUSED(client);
    xdg_role *r = wl_resource_get_user_data(res);
    if (r)
        r->last_pong_serial = serial;
}

static const struct xdg_wm_base_interface wm_base_handlers = {
    .destroy            = base_destroy,
    .create_positioner  = base_create_positioner,
    .get_xdg_surface    = base_get_xdg_surface,
    .pong               = base_pong,
};

static void bind_xdg_wm_base(struct wl_client *client, void *data,
                             uint32_t version, uint32_t name)
{
    ORIEL_UNUSED(data);
    struct wl_resource *res =
        wl_resource_create(client, &xdg_wm_base_interface, version, name);
    if (!res) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &wm_base_handlers, NULL, NULL);
}

/* ---- init / commit hook ------------------------------------------------------------- */

void comp_xdg_init(oriel_comp *c)
{
    c->xdg_wm_base_global = wl_global_create(c->display,
        &xdg_wm_base_interface, 1, c, bind_xdg_wm_base);
}

void comp_xdg_finish(oriel_comp *c)
{
    if (!c || !c->xdg_wm_base_global) return;
    wl_global_remove(c->xdg_wm_base_global);
    c->xdg_wm_base_global = NULL;
}

/* wl_surface.commit with a role: the first commit maps the session
 * surface (after ensuring a configure was sent); later commits are
 * damage updates the compositor renders. */
void comp_xdg_on_commit(comp_surface *cs)
{
    if (cs->role == SURFACE_ROLE_NONE)
        return;   /* plain wl_surface: not a window; render later */
    xdg_role *r = comp_xdg_role_of(cs);   /* role-checked: LAYER
                                           * surfaces never reach
                                           * here (their own commit
                                           * hook), but a NULL role
                                           * data must not crash */
    if (!r)
        return;
    oriel_comp *c = cs->comp;

    if (!r->configured) {
        /* Protocol: a role surface must receive a configure before its
         * first commit.  The client committed early — this is an error
         * per spec, but we are liberal and configure now. */
        if (r->role_kind == ROLE_KIND_TOPLEVEL)
            toplevel_send_configure(c, r);
        else
            popup_send_configure(c, r);
    }

    if (!r->session_sf) {
        if (!cs->has_buffer)
            return;   /* committing with no buffer: stays unmapped */
        if (r->role_kind != ROLE_KIND_TOPLEVEL)
            return;   /* popups render inside their parent; they are
                         not WM windows and never get session surfaces */
        oriel_surface *sf =
            oriel_session_add_surface(c->session, ORIEL_SURFACE_WAYLAND);
        /* Mark the surface for a visibility push: oriel_session_commit
         * then calls the backend set_visible(true), which gives the
         * new window keyboard focus (enter).  Without this, only a
         * workspace switch or a manual focus call ever reached the
         * seat -- a client that bound wl_keyboard before mapping never
         * received enter. */
        sf->map_dirty = true;
        r->session_sf = sf;
        cs->client->session_sf = sf;
        cs->client->has_toplevel = true;
        /* §5: the surface's role object link (public accessors) */
        sf->role_kind = ORIEL_ROLE_KIND_TOPLEVEL;
        sf->role_obj = &r->pub_tl;
        r->pub_tl.sf = sf;
        oriel_surface_info *info = (oriel_surface_info *)
            oriel_surface_get_info(sf);
        if (info) {
            info->w = cs->buffer.width;
            info->h = cs->buffer.height;
            snprintf(info->title, sizeof(info->title), "%s", r->title);
            snprintf(info->appid, sizeof(info->appid), "%s", r->appid);
            info->kind = ORIEL_SURFACE_WAYLAND;
            info->min_w = r->min_w; info->min_h = r->min_h;
            info->max_w = r->max_w; info->max_h = r->max_h;
        }
        oriel_event ev = {
            .type = ORIEL_EV_SURFACE_MAP,
            .surface = sf->id,
        };
        oriel_session_dispatch(c->session, &ev);
        oriel_info("comp: wl client mapped (%ux%u '%s')",
                   (unsigned)cs->buffer.width, (unsigned)cs->buffer.height,
                   r->title[0] ? r->title : "(untitled)");
        /* First real geometry follows the layout's decision at commit. */
        oriel_session_arrange(c->session);
        toplevel_send_configure(c, r);
    } else if (cs->has_buffer) {
        /* Content update: geometry may have changed via buffer size. */
        oriel_surface *sf = r->session_sf;
        oriel_surface_info *info = (oriel_surface_info *)
            oriel_surface_get_info(sf);
        if (info &&
            (info->w != cs->buffer.width || info->h != cs->buffer.height)) {
            info->w = cs->buffer.width;
            info->h = cs->buffer.height;
            oriel_event ev = {
                .type = ORIEL_EV_SURFACE_GEOM,
                .surface = sf->id,
            };
            oriel_session_dispatch(c->session, &ev);
        }
    }
}

/* The session asked (via backend ops) to reconfigure this surface. */
void comp_xdg_configure_session_surface(oriel_session *s, oriel_surface *sf,
                                        int32_t w, int32_t h)
{
    oriel_comp *c = oriel_session_backend_priv(s);
    if (!c || !sf) return;
    /* Find the role owning this session surface. */
    oriel_list_link *p;
    oriel_list_foreach(&c->all_surfaces, p) {
        comp_surface *cs = oriel_list_entry(p, comp_surface, global_link);
        xdg_role *r = comp_xdg_role_of(cs);   /* role-checked */
        if (r && r->session_sf == sf) {
            if (r->role_kind == ROLE_KIND_TOPLEVEL) {
                /* Reflect the new geometry into the session info now;
                 * the client acks and attaches a new buffer at commit. */
                oriel_surface_info *info = (oriel_surface_info *)
                    oriel_surface_get_info(sf);
                if (info && w > 0 && h > 0) {
                    info->w = w;
                    info->h = h;
                }
                toplevel_send_configure(c, r);
            }
            break;
        }
    }
}

bool comp_xdg_has_role(const oriel_surface *sf)
{
    return sf != NULL;
}

/* Surface teardown (wl_surface destructor path): the role resource may
 * outlive the surface (higher object id), so detach here and leave
 * role_free to the role's own resource destructor. */
void comp_xdg_surface_destroyed(comp_surface *cs)
{
    xdg_role *r = cs->role_data;
    if (!r) return;
    /* §2.1/§5: children destroy first -- the role's destroy signal
     * fires while the object is intact, BEFORE the session surface's
     * own destroy.  The role's MEMORY is freed later by its own
     * resource destructor (id order); the tombstone makes that
     * role_emit_destroy a no-op, and role_free there does the free. */
    role_emit_destroy(r);
    if (r->session_sf) {
        r->session_sf->role_kind = 0 /* ORIEL_ROLE_KIND_NONE */;
        r->session_sf->role_obj = NULL;
        r->pub_tl.sf = NULL;
        oriel_session_remove_surface(r->comp->session, r->session_sf);
        r->session_sf = NULL;
    }
    if (r->client && r->client->session_sf)
        r->client->session_sf = NULL;
    cs->role = SURFACE_ROLE_NONE;
    cs->role_data = NULL;
    r->surface = NULL;   /* role destructor must not touch the surface */
}
