/* roles.c — the §2.1/§5 role-object accessors.
 *
 * The getters read only the public shapes in roles.h; the backends
 * (comp: xdg_role/layer_role; X11: one toplevel per managed window)
 * embed those shapes and keep them fresh.
 */
#include "oriel/roles.h"
#include "oriel/session.h"

#include "wm/session_priv.h"

/* comp-side popup iteration (server_xdg.c); NULL when not a comp
 * surface or the surface has no popups. */
oriel_popup *comp_surface_first_popup(const oriel_surface *sf);

oriel_role_kind oriel_surface_role_kind(const oriel_surface *sf)
{
    return sf ? (oriel_role_kind)sf->role_kind : ORIEL_ROLE_KIND_NONE;
}

oriel_toplevel *oriel_surface_toplevel(const oriel_surface *sf)
{
    if (!sf || sf->role_kind != ORIEL_ROLE_KIND_TOPLEVEL)
        return NULL;
    return sf->role_obj;
}

oriel_layer_surface *oriel_surface_layer(const oriel_surface *sf)
{
    if (!sf || sf->role_kind != ORIEL_ROLE_KIND_LAYER)
        return NULL;
    return sf->role_obj;
}

oriel_popup *oriel_surface_first_popup(const oriel_surface *sf)
{
    if (!sf || !sf->session || sf->session->backend != ORIEL_BACKEND_WAYLAND)
        return NULL;   /* X11 has no xdg popups (menus are OR windows) */
    return comp_surface_first_popup(sf);
}

oriel_popup *oriel_popup_next(const oriel_popup *p)
{
    /* popup chains (popup-of-popup) walk via the comp's surface list;
     * v1 exposes each popup individually, so next() returns NULL and
     * parents enumerate their popups with first_popup. */
    (void)p;
    return NULL;
}

oriel_signal *oriel_toplevel_destroy_signal(oriel_toplevel *t)
{
    return t ? &t->obj.destroy : NULL;
}

oriel_signal *oriel_popup_destroy_signal(oriel_popup *p)
{
    return p ? &p->obj.destroy : NULL;
}

oriel_signal *oriel_layer_surface_destroy_signal(oriel_layer_surface *l)
{
    return l ? &l->obj.destroy : NULL;
}

oriel_surface *oriel_toplevel_surface(const oriel_toplevel *t)
{
    return t ? t->sf : NULL;
}

oriel_surface *oriel_popup_surface(const oriel_popup *p)
{
    /* a popup never owns a session surface; its parent's is the one
     * it renders within. */
    return p ? p->parent : NULL;
}

oriel_surface *oriel_layer_surface_surface(const oriel_layer_surface *l)
{
    return l ? l->sf : NULL;
}

const char *oriel_toplevel_title(const oriel_toplevel *t)
{
    if (!t || !t->sf) return NULL;
    const oriel_surface_info *si = oriel_surface_get_info(t->sf);
    return si ? si->title : NULL;
}

const char *oriel_toplevel_app_id(const oriel_toplevel *t)
{
    if (!t || !t->sf) return NULL;
    const oriel_surface_info *si = oriel_surface_get_info(t->sf);
    return si ? si->appid : NULL;
}

void oriel_toplevel_min_size(const oriel_toplevel *t, int32_t *w, int32_t *h)
{
    if (w) *w = 0;
    if (h) *h = 0;
    if (!t || !t->sf) return;
    const oriel_surface_info *si = oriel_surface_get_info(t->sf);
    if (si) {
        if (w) *w = si->min_w;
        if (h) *h = si->min_h;
    }
}

void oriel_toplevel_max_size(const oriel_toplevel *t, int32_t *w, int32_t *h)
{
    if (w) *w = 0;
    if (h) *h = 0;
    if (!t || !t->sf) return;
    const oriel_surface_info *si = oriel_surface_get_info(t->sf);
    if (si) {
        if (w) *w = si->max_w;
        if (h) *h = si->max_h;
    }
}

oriel_surface *oriel_popup_parent(const oriel_popup *p)
{
    return p ? p->parent : NULL;
}

void oriel_popup_geometry(const oriel_popup *p,
                          int32_t *x, int32_t *y, int32_t *w, int32_t *h)
{
    if (x) *x = p ? p->x : 0;
    if (y) *y = p ? p->y : 0;
    if (w) *w = p ? p->w : 0;
    if (h) *h = p ? p->h : 0;
}

oriel_output *oriel_layer_surface_output(const oriel_layer_surface *l)
{
    return l ? l->output : NULL;
}

int oriel_layer_surface_layer(const oriel_layer_surface *l)
{
    return l ? l->layer : 0;
}

uint32_t oriel_layer_surface_anchors(const oriel_layer_surface *l)
{
    return l ? l->anchors : 0;
}

int32_t oriel_layer_surface_exclusive_zone(const oriel_layer_surface *l)
{
    return l ? l->zone : 0;
}

bool oriel_layer_surface_keyboard_interactive(const oriel_layer_surface *l)
{
    return l ? l->kb : false;
}
