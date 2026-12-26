/* Oriel Wayland compositor — session glue (v0.4).
 *
 * The compositor is a backend for oriel_session: commit cycles call the
 * ops implemented here.  apply_geometry pushes the WM's layout decision
 * to the client as an xdg_toplevel.configure; set_visible drives xdg
 * state and input focus; the frame pass composites visible client
 * buffers (wl_shm mappings, zero-copy via oriel_pixbuf_wrap) into the
 * output framebuffer in session order (bottom of focus order first).
 */
#include "server_int.h"
#include "xdg_shell_protocol_srv.h"

#include <string.h>

#include "oriel/log.h"
#include "oriel/util.h"
#include "oriel/render.h"
#include "wm/session_int.h"
#include "wm/session_priv.h"

/* The xdg_role owning this session surface (NULL when none -- a
 * LAYER surface's chrome is not an xdg_role). */
static xdg_role *role_of_sf(oriel_comp *c, oriel_surface *sf)
{
    comp_surface *cs = comp_surface_for_sf(c, sf);
    return comp_xdg_of(cs);
}

/* ---- backend ops -------------------------------------------------------------- */

/* Push geometry/state to a toplevel (configure) unless identical to
 * what was last sent.  xdg-shell uses configure both for resizing and
 * for state changes (fullscreen, maximized, activated). */
static void glue_push_configure(oriel_session *s, oriel_surface *sf)
{
    oriel_comp *c = oriel_session_backend_priv(s);
    if (!c || !sf) return;
    comp_surface *cs = comp_surface_for_sf(c, sf);
    xdg_role *r = comp_xdg_of(cs);
    if (!r || r->role_kind != ROLE_KIND_TOPLEVEL) return;

    uint32_t bits = comp_xdg_state_bits(c, cs, sf);
    if (r->configured &&
        r->pending_w == sf->info.w && r->pending_h == sf->info.h &&
        r->pending_states == bits)
        return;
    r->pending_w = sf->info.w;
    r->pending_h = sf->info.h;
    r->pending_states = bits;

    comp_xdg_configure_session_surface(s, sf, sf->info.w, sf->info.h);
}

static void glue_push_configure_cs(oriel_comp *c, comp_surface *cs)
{
    if (!c || !cs || cs->comp != c) return;
    xdg_role *r = comp_xdg_of(cs);
    if (!r || r->role_kind != ROLE_KIND_TOPLEVEL || !r->session_sf) return;
    glue_push_configure(c->session, r->session_sf);
}

/* Layout moved a window: tell the client its new size (configure). */
static void glue_apply_geometry(oriel_session *s, oriel_surface *sf)
{
    glue_push_configure(s, sf);
}

/* Workspace visibility: activation state + focus follow. */
static void glue_set_visible(oriel_session *s, oriel_surface *sf, bool vis)
{
    oriel_comp *c = oriel_session_backend_priv(s);
    if (!c || !sf) return;
    xdg_role *r = role_of_sf(c, sf);
    if (!r) return;

    /* v0.4 keeps clients running when hidden (their frames are not
     * composited); activation state reflects visibility+focus. */
    comp_surface *cs = comp_surface_for_sf(c, sf);
    comp_surface *old = c->seat.kb_focus;
    if (vis) {
        /* Top of the focus order that just became visible gets kbd
         * -- but only real windows: §6.1 chrome is never focused. */
        if (cs && comp_xdg_of(cs))
            comp_seat_set_kb_focus(c, cs);
    } else if (c->seat.kb_focus && cs == c->seat.kb_focus) {
        comp_seat_set_kb_focus(c, NULL);
    }
    if (old && old != c->seat.kb_focus)
        glue_push_configure_cs(c, old);
    if (cs)
        glue_push_configure_cs(c, cs);
    if (c->seat.kb_focus && c->seat.kb_focus != cs)
        glue_push_configure_cs(c, c->seat.kb_focus);
}

/* Workspace switches never leave client-side residue (no X11 props). */
static void glue_surface_workspace(oriel_session *s, oriel_surface *sf, int ws)
{
    ORIEL_UNUSED(s); ORIEL_UNUSED(sf); ORIEL_UNUSED(ws);
}

static void glue_desktop_changed(oriel_session *s, int current)
{
    ORIEL_UNUSED(s); ORIEL_UNUSED(current);
}

/* Compositor-side polite close: xdg_toplevel.close to the client. */
static void glue_close_surface(oriel_session *s, oriel_surface *sf)
{
    oriel_comp *c = oriel_session_backend_priv(s);
    if (!c || !sf) return;
    comp_surface *cs = comp_surface_for_sf(c, sf);
    xdg_role *r = comp_xdg_of(cs);
    if (!r || r->role_kind != ROLE_KIND_TOPLEVEL) return;
    xdg_toplevel_srv_send_close(r->role_res);
}

/* Session focus order moved: the seat's keyboard focus follows, and
 * both old and new toplevels get a configure reflecting ACTIVATED. */
static void glue_focus_surface(oriel_session *s, oriel_surface *sf)
{
    oriel_comp *c = oriel_session_backend_priv(s);
    if (!c || !sf) return;
    comp_surface *cs = comp_surface_for_sf(c, sf);
    comp_surface *old = c->seat.kb_focus;
    /* §6.1: chrome is never focused -- only real windows. */
    if (cs && comp_xdg_of(cs))
        comp_seat_set_kb_focus(c, cs);
    if (old && old != c->seat.kb_focus)
        glue_push_configure_cs(c, old);
    if (c->seat.kb_focus)
        glue_push_configure_cs(c, c->seat.kb_focus);
}

/* §4 state grants: xdg encodes the answer in the next configure
 * (state array + restored/sized geometry). */
static void glue_surface_state(oriel_session *s, oriel_surface *sf)
{
    glue_push_configure(s, sf);
}

static const oriel_backend_ops comp_backend_ops = {
    .apply_geometry     = glue_apply_geometry,
    .set_visible        = glue_set_visible,
    .surface_workspace  = glue_surface_workspace,
    .desktop_changed    = glue_desktop_changed,
    .close_surface      = glue_close_surface,
    .focus_surface      = glue_focus_surface,
    .surface_state      = glue_surface_state,
};

/* ---- mapping hooks (called from server.c / server_xdg.c) ------------------------ */

void comp_glue_surface_mapped(comp_surface *cs)
{
    /* xdg roles install themselves in comp_xdg_on_commit; nothing else
     * needs to happen at map time. */
    ORIEL_UNUSED(cs);
}

void comp_glue_surface_unmapped(comp_surface *cs)
{
    if (!cs || !cs->comp) return;
    if (cs->role == SURFACE_ROLE_LAYER) {
        /* §6.1: the chrome's session surface is owned by the layer
         * role, not by the xdg_role read below. */
        comp_layer_surface_destroyed(cs);
        return;
    }
    oriel_comp *c = cs->comp;
    xdg_role *r = cs->role_data;
    if (r && r->session_sf) {
        oriel_event ev = {
            .type = ORIEL_EV_SURFACE_UNMAP,
            .surface = r->session_sf->id,
        };
        oriel_session_dispatch(c->session, &ev);
        oriel_session_remove_surface(c->session, r->session_sf);
        r->session_sf = NULL;
        if (cs->client) {
            cs->client->session_sf = NULL;
            cs->client->has_toplevel = false;
        }
    }
    /* Clear focus references to this surface. */
    if (c->seat.kb_focus == cs) c->seat.kb_focus = NULL;
    if (c->seat.ptr_focus == cs) c->seat.ptr_focus = NULL;
}

/* ---- composition ---------------------------------------------------------------- */

/* Zero-copy pixbuf view of the surface's committed wl_shm buffer. */
static oriel_pixel_buffer *surface_pixbuf(comp_surface *cs)
{
    if (!cs || !cs->has_buffer || !cs->buffer.data)
        return NULL;
    if (!cs->pixbuf_valid) {
        comp_surface_drop_pixbuf(cs);   /* free the stale wrapper header */
        oriel_pixel_buffer *pb = oriel_pixbuf_wrap(
            cs->buffer.data, cs->buffer.width, cs->buffer.height,
            (size_t)cs->buffer.stride);
        if (!pb) return NULL;
        cs->as_pixbuf = pb;      /* wrap allocates the pixbuf header */
        cs->pixbuf_valid = true;
    }
    return cs->as_pixbuf;
}

/* Compose all visible session surfaces into the output framebuffer,
 * bottom-of-focus-order first so the top surface wins overlapping
 * pixels.  Frame callbacks fire for every client that asked. */
void comp_glue_render_frame(oriel_comp *c)
{
    if (!c || !c->fb) return;

    /* Clear to the workspace background. */
    oriel_clear(c->fb, 0xff202020);

    /* The session's surface list is in focus order: the FIRST entry is
     * the bottom; iterate in order and let later surfaces overwrite. */
    oriel_surface *sf = oriel_session_first_surface(c->session);
    while (sf) {
        comp_surface *cs = comp_surface_for_sf(c, sf);
        if (cs && sf->visible && cs->has_buffer) {
            oriel_pixel_buffer *src = surface_pixbuf(cs);
            if (src) {
                const oriel_surface_info *info = oriel_surface_get_info(sf);
                if (info) {
                    /* Composition reads the client's pool mapping: a
                     * client that truncated its pool would SIGBUS the
                     * compositor mid-read.  The access pair lets
                     * libwayland swap zero pages over the truncated
                     * region instead. */
                    struct wl_shm_buffer *shm =
                        wl_shm_buffer_get(cs->buffer.shm_buffer);
                    if (shm)
                        wl_shm_buffer_begin_access(shm);
                    if (info->w == src->width && info->h == src->height) {
                        oriel_blit(c->fb, src, info->x, info->y);
                    } else {
                        oriel_blit_scaled(c->fb, src,
                                          info->x, info->y, info->w, info->h);
                    }
                    if (shm)
                        wl_shm_buffer_end_access(shm);
                    /* Subsurface tree renders on top of its parent.
                     * (Outside the parent's access: libwayland allows
                     * only one accessed pool at a time; each child
                     * wraps its own blit.) */
                    comp_subsurface_render(c, c->fb, cs,
                                           info->x, info->y);
                }
            }
        }
        sf = oriel_session_next_surface(c->session, sf);
    }
    c->fb_dirty = false;
}

/* ---- public frame API ------------------------------------------------------------ */

void oriel_comp_frame(oriel_comp *c)
{
    if (!c) return;
    oriel_session_commit(c->session);
    comp_glue_render_frame(c);
    comp_send_frame_done_all(c);
    if (c->display)
        wl_display_flush_clients(c->display);
}

oriel_pixel_buffer *oriel_comp_framebuffer(oriel_comp *c)
{
    return c ? c->fb : NULL;
}

/* ---- install/uninstall -------------------------------------------------------------- */

void comp_glue_teardown(oriel_session *s);

void comp_glue_install(oriel_comp *c)
{
    oriel_session_set_backend_priv(c->session, c);
    oriel_session_set_backend_ops(c->session, &comp_backend_ops);
    oriel_session_set_teardown(c->session, comp_glue_teardown);
}

void comp_glue_uninstall(oriel_comp *c)
{
    /* no-op: uninstall happens through the session teardown hook. */
    ORIEL_UNUSED(c);
}

void comp_glue_teardown(oriel_session *s)
{
    /* The compositor owns the session; destroying the session (via
     * oriel_comp_destroy) reaches here.  Nothing backend-side leaks:
     * client resources die with wl_display_destroy. */
    ORIEL_UNUSED(s);
}
