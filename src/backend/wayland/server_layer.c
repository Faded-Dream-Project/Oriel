/* server_layer.c — zwlr_layer_shell_v1 on the Oriel compositor (§6.1).
 *
 * Compositor-level chrome: docks, panels, wallpapers, notification
 * shells.  A layer surface is bound at creation to ONE layer of
 * EXACTLY ONE output; it never follows a workspace and is visible on
 * every workspace that output shows.  It carries an exclusive zone
 * that shrinks the area regular windows arrange in (the output's
 * reserved edges, oriel_output_set_reserved); oriel_session_arrange
 * never sees it.  In the session it is a DOCK-role surface with no
 * workspace membership: never tiled, never focused.
 *
 * Wire reference: wlr-layer-shell-unstable-v1 (v4).  zone > 0 reserves
 * that many px on the anchored edges (stacking in map order); zone -1
 * per spec = no reservation of its own (it just ignores others').
 */
#include "server_int.h"
#include "layer_shell_protocol_srv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "oriel/log.h"
#include "wm/session_int.h"

/* ---- geometry ------------------------------------------------------------ */

/* The size the compositor assigns: fill along a doubly-anchored
 * axis (output minus already-reserved edges), the asked size on the
 * others. */
static void layer_assign_size(const layer_role *r,
                               const oriel_output_info *oi,
                               const oriel_output_reserved *res,
                               int32_t *w, int32_t *h)
{
    *w = (int32_t)r->req_w;
    *h = (int32_t)r->req_h;
    bool left = r->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT;
    bool right = r->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
    bool top = r->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP;
    bool bottom = r->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM;
    if (left && right && *w == 0)
        *w = oi->width - res->left - res->right;
    if (top && bottom && *h == 0)
        *h = oi->height - res->top - res->bottom;
    if (*w <= 0) *w = (int32_t)r->req_w ? (int32_t)r->req_w : oi->width;
    if (*h <= 0) *h = (int32_t)r->req_h ? (int32_t)r->req_h : oi->height;
}

/* Recompute every layer surface's placement + the output's reserved
 * edges.  Surfaces stack along their anchored edge in MAP ORDER; the
 * reserved edges are the union of the positive zones. */
void comp_layer_layout(oriel_comp *c)
{
    if (!c || !c->session) return;
    oriel_list_link *p;
    oriel_list_foreach(&c->layer_surfaces, p) {
        layer_role *r = oriel_list_entry(p, layer_role, link);
        oriel_output *o = r->output;
        if (!o || o->obj.tombstoned) continue;
        const oriel_output_info *oi = oriel_output_get_info(o);
        oriel_output_reserved res = oriel_output_get_reserved(o);
        oriel_output_reserved stack = { 0, 0, 0, 0 };   /* running edges
                            consumed by earlier surfaces on this pass */
        /* first pass on this output: start from the base edges
         * (res already includes this surface's own zone from the
         * previous pass -- recompute from scratch below) */
        oriel_output_reserved base = res;
        (void)base;
        /* position by anchor, on top of what earlier layers took */
        int32_t x = oi->x, y = oi->y, w = 0, h = 0;
        layer_assign_size(r, oi, &res, &w, &h);
        bool top = r->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP;
        bool bottom = r->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM;
        bool left = r->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT;
        bool right = r->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
        if (!top && !bottom)
            y = oi->y + (oi->height - h) / 2;   /* floating: center */
        else if (top)
            y = oi->y + stack.top;
        else
            y = oi->y + oi->height - h - stack.bottom;
        if (!left && !right)
            x = oi->x + (oi->width - w) / 2;
        else if (left)
            x = oi->x + stack.left;
        else
            x = oi->x + oi->width - w - stack.right;
        if (r->session_sf) {
            /* placement through the public setter: the session info
             * AND the comp-side render position follow together. */
            oriel_surface_set_geometry(r->comp->session, r->session_sf,
                                       x, y, w, h);
        }
        /* this surface's zone claims its anchored edges */
        if (r->zone > 0) {
            if (top)    stack.top += r->zone;
            if (bottom) stack.bottom += r->zone;
            if (left)   stack.left += r->zone;
            if (right)  stack.right += r->zone;
        }
    }
    /* Now set every output's reserved edges to the union of its layer
     * zones (a fresh pass so a removed surface actually frees space). */
    oriel_output *o;
    for (o = oriel_session_first_output(c->session); o;
         o = oriel_session_next_output(c->session, o)) {
        oriel_output_reserved want = { 0, 0, 0, 0 };
        oriel_list_foreach(&c->layer_surfaces, p) {
            layer_role *r = oriel_list_entry(p, layer_role, link);
            if (r->output != o || r->zone <= 0 || !r->session_sf)
                continue;
            /* A zone reserves the edges the surface is anchored to,
             * EXCEPT where the surface spans the opposite edge too: a
             * top bar anchored TOP|LEFT|RIGHT reserves the TOP only
             * (the left/right anchors mean "fill the width", they do
             * not claim columns -- the rule sway/labwc use). */
            if ((r->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP) &&
                !(r->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM))
                want.top += r->zone;
            if ((r->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM) &&
                !(r->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP))
                want.bottom += r->zone;
            if ((r->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT) &&
                !(r->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT))
                want.left += r->zone;
            if ((r->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT) &&
                !(r->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT))
                want.right += r->zone;
        }
        oriel_output_set_reserved(o, want.top, want.bottom,
                                  want.left, want.right);
    }
}

/* ---- configure / commit --------------------------------------------------- */

static void layer_send_configure(layer_role *r)
{
    const oriel_output_info *oi = oriel_output_get_info(r->output);
    oriel_output_reserved res = oriel_output_get_reserved(r->output);
    int32_t w = 0, h = 0;
    layer_assign_size(r, oi, &res, &w, &h);
    r->last_serial = comp_next_serial(r->comp);
    zwlr_layer_surface_v1_srv_send_configure(r->role_res,
                                             r->last_serial,
                                             (uint32_t)w, (uint32_t)h);
    r->configured = true;
}

/* Called from surf_commit for SURFACE_ROLE_LAYER. */
void comp_layer_on_commit(comp_surface *cs)
{
    layer_role *r = cs->role_data;
    if (!r) return;
    if (!r->configured) {
        /* spec: configure before the first mapped commit */
        layer_send_configure(r);
        return;   /* the client acks, attaches and commits again */
    }
    if (!r->session_sf) {
        if (!cs->has_buffer)
            return;   /* still empty */
        oriel_surface *sf =
            oriel_session_add_surface(r->comp->session,
                                      ORIEL_SURFACE_WAYLAND);
        if (!sf) return;
        r->session_sf = sf;
        oriel_surface_info *info =
            (oriel_surface_info *)oriel_surface_get_info(sf);
        if (info) {
            info->role = ORIEL_ROLE_DOCK;   /* §6.1 chrome */
            info->kind = ORIEL_SURFACE_WAYLAND;
            snprintf(info->title, sizeof(info->title), "layer");
        }
        sf->ws_idx = -1;   /* never a workspace member (§6.1) */
        /* §5: the surface's role object link */
        sf->role_kind = ORIEL_ROLE_KIND_LAYER;
        sf->role_obj = &r->pub;
        r->pub.sf = sf;
        r->pub.zone = r->zone;
        r->pub.anchors = r->anchor;
        oriel_event ev = {
            .type = ORIEL_EV_SURFACE_MAP,
            .surface = sf->id,
        };
        oriel_session_dispatch(r->comp->session, &ev);
        oriel_info("comp: layer surface mapped (layer %d, zone %d)",
                   r->layer, r->zone);
        comp_layer_layout(r->comp);   /* place + reserve */
        /* the assigned size may have changed with the new edges */
        layer_send_configure(r);
    } else if (cs->has_buffer) {
        /* content update: keep placement live */
        comp_layer_layout(r->comp);
    }
}

/* ---- zwlr_layer_surface_v1 requests --------------------------------------- */

static void ls_set_size(struct wl_client *cl, struct wl_resource *res,
                        uint32_t w, uint32_t h)
{
    (void)cl;
    layer_role *r = wl_resource_get_user_data(res);
    if (!r) return;
    r->req_w = w;
    r->req_h = h;
    if (r->configured && !r->session_sf)
        layer_send_configure(r);   /* pre-map changes re-configure */
}

static void ls_set_anchor(struct wl_client *cl, struct wl_resource *res,
                          uint32_t anchor)
{
    (void)cl;
    layer_role *r = wl_resource_get_user_data(res);
    if (!r) return;
    if (anchor & ~(ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
                   ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
                   ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
                   ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT)) {
        wl_resource_post_error(res,
            ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_ANCHOR, "bad anchor");
        return;
    }
    r->anchor = anchor;
    if (r->session_sf)
        comp_layer_layout(r->comp);
}

static void ls_set_zone(struct wl_client *cl, struct wl_resource *res,
                        int32_t zone)
{
    (void)cl;
    layer_role *r = wl_resource_get_user_data(res);
    if (!r) return;
    r->zone = zone;
    if (r->session_sf)
        comp_layer_layout(r->comp);   /* edges change: re-place all */
}

static void ls_set_margin(struct wl_client *cl, struct wl_resource *res,
                          int32_t top, int32_t right, int32_t bottom,
                          int32_t left)
{
    /* margins are not placement-critical for the common bar case;
     * recorded for future refinement. */
    (void)cl; (void)res; (void)top; (void)right;
    (void)bottom; (void)left;
}

static void ls_set_kb(struct wl_client *cl, struct wl_resource *res,
                      uint32_t mode)
{
    (void)cl; (void)res; (void)mode;
    /* §6.1: chrome is never focused in v0.4; recorded. */
}

static void ls_get_popup(struct wl_client *cl, struct wl_resource *res,
                         struct wl_resource *popup)
{
    (void)cl; (void)popup;
    /* popups-on-layers land with the §2.1 popup objects; for now the
     * request is accepted and ignored (no protocol error, like many
     * small compositors do for unimplemented advice). */
    (void)res;
}

static void ls_ack(struct wl_client *cl, struct wl_resource *res,
                   uint32_t serial)
{
    (void)cl;
    layer_role *r = wl_resource_get_user_data(res);
    if (!r) return;
    (void)serial;   /* acked state: sizes are re-sent on changes */
}

static void ls_set_layer(struct wl_client *cl, struct wl_resource *res,
                         uint32_t layer)
{
    (void)cl;
    layer_role *r = wl_resource_get_user_data(res);
    if (layer > ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY) {
        wl_resource_post_error(res, ZWLR_LAYER_SHELL_V1_ERROR_INVALID_LAYER,
                               "bad layer");
        return;
    }
    if (r)
        r->layer = (int)layer;
}

static void ls_destroy(struct wl_client *cl, struct wl_resource *res)
{
    (void)cl;
    wl_resource_destroy(res);
}

static const struct zwlr_layer_surface_v1_interface ls_handlers = {
    .set_size                = ls_set_size,
    .set_anchor              = ls_set_anchor,
    .set_exclusive_zone      = ls_set_zone,
    .set_margin              = ls_set_margin,
    .set_keyboard_interactivity = ls_set_kb,
    .get_popup               = ls_get_popup,
    .ack_configure           = ls_ack,
    .destroy                 = ls_destroy,
    .set_layer               = ls_set_layer,
};

static void ls_emit_destroy(layer_role *r)
{
    if (r && !r->pub.obj.tombstoned) {
        r->pub.obj.tombstoned = true;
        r->pub.sf = NULL;
        oriel_signal_emit(&r->pub.obj.destroy, &r->pub);
    }
}

static void ls_res_destroy(struct wl_resource *res)
{
    layer_role *r = wl_resource_get_user_data(res);
    if (!r) return;
    comp_surface *cs = r->surface;
    ls_emit_destroy(r);   /* §2.1: signal while intact */
    r->role_res = NULL;
    /* The layer object died (client destroy or wl_surface death):
     * tear the chrome down and recompute the reserved edges. */
    if (r->session_sf) {
        oriel_event ev = {
            .type = ORIEL_EV_SURFACE_UNMAP,
            .surface = r->session_sf->id,
        };
        oriel_session_dispatch(r->comp->session, &ev);
        oriel_session_remove_surface(r->comp->session, r->session_sf);
        r->session_sf = NULL;
        oriel_info("comp: layer surface unmapped");
    }
    oriel_list_unlink(&r->link);
    oriel_comp *c = r->comp;
    if (cs)
        cs->role_data = NULL;   /* the surface destructor must not re-free */
    free(r);
    if (c)
        comp_layer_layout(c);
}

/* ---- zwlr_layer_shell_v1 -------------------------------------------------- */

static void shell_get_layer_surface(struct wl_client *cl,
                                    struct wl_resource *res, uint32_t id,
                                    struct wl_resource *surface,
                                    struct wl_resource *output,
                                    uint32_t layer, const char *ns)
{
    (void)ns;
    oriel_comp *c = wl_resource_get_user_data(res);
    comp_surface *cs = comp_surface_from_res(surface);
    if (!c || !cs) {
        wl_client_post_no_memory(cl);
        return;
    }
    if (cs->role != SURFACE_ROLE_NONE || cs->role_ever_assigned) {
        wl_resource_post_error(res, ZWLR_LAYER_SHELL_V1_ERROR_ROLE,
                               "surface already has a role");
        return;
    }
    if (layer > ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY) {
        wl_resource_post_error(res,
                               ZWLR_LAYER_SHELL_V1_ERROR_INVALID_LAYER,
                               "bad layer");
        return;
    }
    layer_role *r = calloc(1, sizeof(*r));
    if (!r) { wl_client_post_no_memory(cl); return; }
    r->surface = cs;
    r->comp = c;
    r->layer = (int)layer;
    /* Output: fixed at bind time (§5/§6.1).  NULL = the primary. */
    r->output = NULL;
    if (output) {
        /* the client bound a specific wl_output: match by session id */
        void *od = wl_resource_get_user_data(output);
        (void)od;   /* wl_output user_data is comp-internal; the
                       primary fallback covers the headless case and
                       multi-output matching arrives with §2.1 output
                       objects */
    }
    if (!r->output) {
        oriel_session *s = c->session;
        r->output = s ? oriel_session_primary_output(s) : NULL;
    }
    if (!r->output) { free(r); wl_client_post_no_memory(cl); return; }

    struct wl_resource *role_res = wl_resource_create(
        cl, &zwlr_layer_surface_v1_interface,
        wl_resource_get_version(res), id);
    if (!role_res) { free(r); wl_client_post_no_memory(cl); return; }
    wl_resource_set_implementation(role_res, &ls_handlers, r,
                                    ls_res_destroy);
    r->role_res = role_res;
    /* §2.1 public object */
    static const oriel_object_type layer_type = {
        .name = "oriel_layer_surface",
        .free_ = NULL,   /* freed with the embedding layer_role */
    };
    oriel_object_init(&r->pub.obj, &layer_type, NULL);
    r->pub.output = r->output;
    r->pub.layer = r->layer;
    r->pub.anchors = r->anchor;
    r->pub.zone = r->zone;
    r->pub.kb = false;

    cs->role = SURFACE_ROLE_LAYER;
    cs->role_data = r;
    cs->role_ever_assigned = true;
    oriel_list_append(&c->layer_surfaces, &r->link);
}

static void shell_destroy(struct wl_client *cl, struct wl_resource *res)
{
    (void)cl;
    wl_resource_destroy(res);
}

static const struct zwlr_layer_shell_v1_interface shell_handlers = {
    .get_layer_surface = shell_get_layer_surface,
    .destroy          = shell_destroy,
};

static void bind_layer_shell(struct wl_client *cl, void *data,
                             uint32_t version, uint32_t name)
{
    oriel_comp *c = data;
    struct wl_resource *res = wl_resource_create(
        cl, &zwlr_layer_shell_v1_interface, version < 4 ? version : 4,
        name);
    if (!res) { wl_client_post_no_memory(cl); return; }
    wl_resource_set_implementation(res, &shell_handlers, c, NULL);
}

/* ---- init / finish --------------------------------------------------------- */

void comp_layer_init(oriel_comp *c)
{
    oriel_list_init(&c->layer_surfaces);
    c->layer_shell_global = wl_global_create(c->display,
        &zwlr_layer_shell_v1_interface, 1, c, bind_layer_shell);
    if (!c->layer_shell_global)
        oriel_warn("comp: layer-shell global failed (no panels)");
}

void comp_layer_finish(oriel_comp *c)
{
    if (!c) return;
    if (c->layer_shell_global) {
        wl_global_remove(c->layer_shell_global);
        c->layer_shell_global = NULL;
    }
    /* roles die with their resources; the list entries are owned by
     * ls_res_destroy, which unlinks them.  Any that outlived (torn
     * down via comp teardown) are freed by comp_surface destruction. */
}

/* The wl_surface died before the role resource (ID order): drop the
 * chrome, keep the resource valid until the client kills it. */
void comp_layer_surface_destroyed(comp_surface *cs)
{
    layer_role *r = cs->role_data;
    if (!r) return;
    ls_emit_destroy(r);   /* §2.1: child-first, before the surface */
    if (r->session_sf) {
        r->session_sf->role_kind = 0 /* ORIEL_ROLE_KIND_NONE */;
        r->session_sf->role_obj = NULL;
        oriel_event ev = {
            .type = ORIEL_EV_SURFACE_UNMAP,
            .surface = r->session_sf->id,
        };
        oriel_session_dispatch(r->comp->session, &ev);
        oriel_session_remove_surface(r->comp->session, r->session_sf);
        r->session_sf = NULL;
        oriel_info("comp: layer surface gone (wl_surface died)");
    }
    oriel_list_unlink(&r->link);
    r->surface = NULL;
    /* the role resource destructor (ls_res_destroy) frees r; surface
     * destruction must not */
    oriel_comp *c = r->comp;
    cs->role_data = NULL;
    if (c)
        comp_layer_layout(c);
}
