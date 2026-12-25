/* Oriel Wayland compositor — subsurfaces (v0.4.1).
 *
 * wl_subcompositor + wl_subsurface: a child wl_surface rendered
 * relative to a parent, with protocol-correct commit semantics:
 *
 *  - set_position is PENDING until the parent's next commit (spec).
 *  - sync mode: the child's own commits are cached and only become
 *    visible when the parent commits; desync applies immediately.
 *
 * Subsurfaces are pure rendering tree nodes: they never map into the
 * session (only toplevels are windows) and composition walks the tree
 * parent -> children in list order (place_above/below reorders it).
 */
#include "server_int.h"

#include <string.h>

#include "oriel/log.h"
#include "oriel/util.h"

/* comp_subsurface is defined in server_int.h (shared with the surface
 * struct's typed back-pointer). */

/* ---- child commit application (the cached->visible step) --------------- */

/* Release a sync-held attach (event + unwatch). */
static void sub_release_cached(comp_subsurface *sub)
{
    if (sub->cached_buffer) {
        wl_buffer_send_release(sub->cached_buffer);
        sub->cached_buffer = NULL;
    }
    comp_buf_watch_set(&sub->cache_watch, NULL);
}

/* Promote the child's cached state (sync mode) after the parent
 * committed.  Mirrors wl_surface.attach+commit bookkeeping done in
 * server.c, but on the child surface. */
static void apply_cached_commit(comp_subsurface *sub)
{
    comp_surface *cs = sub->child;
    if (sub->cached_detach) {
        /* The held NULL attach applies now (audit C7). */
        sub->cached_detach = false;
        comp_surface_release_buffer(cs);
        comp_glue_surface_unmapped(cs);
        cs->comp->fb_dirty = true;
        return;
    }
    if (!sub->cached_buffer)
        return;   /* nothing was held */
    /* Release the currently-visible buffer, adopt the cached one. */
    comp_surface_release_buffer(cs);
    struct wl_shm_buffer *shm = wl_shm_buffer_get(sub->cached_buffer);
    if (shm) {
        cs->buffer.shm_buffer = sub->cached_buffer;
        cs->buffer.width  = wl_shm_buffer_get_width(shm);
        cs->buffer.height = wl_shm_buffer_get_height(shm);
        cs->buffer.stride = wl_shm_buffer_get_stride(shm);
        cs->buffer.format = wl_shm_buffer_get_format(shm);
        cs->buffer.data   = wl_shm_buffer_get_data(shm);
        cs->has_buffer = true;
        cs->pixbuf_valid = false;
        cs->pending_dx = sub->cached_dx;
        cs->pending_dy = sub->cached_dy;
        comp_buf_watch_set(&cs->cur_watch, sub->cached_buffer);
        sub->cached_buffer = NULL;
        comp_buf_watch_set(&sub->cache_watch, NULL);
        cs->comp->fb_dirty = true;
    } else {
        sub_release_cached(sub);
    }
}

/* ---- parent/child commit hooks (called from server.c) ------------------- */

void comp_subsurface_parent_committed(comp_surface *parent)
{
    if (!parent)
        return;
    oriel_list_link *p;
    oriel_list_foreach(&parent->subsurfaces, p) {
        comp_subsurface *sub =
            oriel_list_entry(p, comp_subsurface, link);
        /* Positions apply on parent commit (both modes). */
        sub->x = sub->pending_x;
        sub->y = sub->pending_y;
        /* Sync-mode children become visible now. */
        if (sub->sync)
            apply_cached_commit(sub);
    }
}

/* Sync-mode interception: called from server.c BEFORE the pending
 * buffer is promoted at commit time.  Returns true when the attach
 * was captured (server.c must then skip its own promotion). */
bool comp_subsurface_child_attach(comp_surface *child,
                                  struct wl_resource **buffer_io,
                                  int32_t *dx_io, int32_t *dy_io)
{
    if (!child || !child->sub || !child->sub->sync)
        return false;
    comp_subsurface *sub = child->sub;
    /* Hold the newly attached buffer; keep the visible one as-is.
     * A held detach is superseded by the new attach. */
    sub->cached_detach = false;
    sub_release_cached(sub);
    sub->cached_buffer = *buffer_io;
    comp_buf_watch_set(&sub->cache_watch, *buffer_io);
    sub->cached_dx = *dx_io;
    sub->cached_dy = *dy_io;
    /* Consumed: nothing must be promoted at this commit. */
    *buffer_io = NULL;
    return true;
}

/* ---- composition (called from server_glue.c) ---------------------------- */

void comp_subsurface_render(oriel_comp *c, oriel_pixel_buffer *fb,
                            const comp_surface *parent,
                            int32_t px, int32_t py)
{
    oriel_list_link *p;
    oriel_list_foreach(&parent->subsurfaces, p) {
        comp_subsurface *sub =
            oriel_list_entry(p, comp_subsurface, link);
        comp_surface *cs = sub->child;
        if (cs && cs->has_buffer && cs->buffer.data) {
            if (!cs->pixbuf_valid) {
                comp_surface_drop_pixbuf(cs);   /* stale wrapper header */
                oriel_pixel_buffer *pb = oriel_pixbuf_wrap(
                    cs->buffer.data, cs->buffer.width, cs->buffer.height,
                    (size_t)cs->buffer.stride);
                if (pb) {
                    cs->as_pixbuf = pb;
                    cs->pixbuf_valid = true;
                }
            }
            if (cs->as_pixbuf) {
                /* same truncated-pool protection as the parent blit */
                struct wl_shm_buffer *shm =
                    wl_shm_buffer_get(cs->buffer.shm_buffer);
                if (shm)
                    wl_shm_buffer_begin_access(shm);
                oriel_blit(fb, cs->as_pixbuf, px + sub->x, py + sub->y);
                if (shm)
                    wl_shm_buffer_end_access(shm);
            }
        }
        /* Nested subsurfaces render relative to their own parent. */
        if (cs)
            comp_subsurface_render(c, fb, cs, px + sub->x, py + sub->y);
    }
}

/* Surface teardown: free any orphaned child entries (their resources
 * die separately and clear their own user_data; entries whose
 * wl_subsurface resource still exists will be freed by its
 * destructor, so those are only detached here). */
void comp_subsurface_surface_destroyed(comp_surface *cs)
{
    if (!cs)
        return;
    oriel_list_link *p, *tmp;
    oriel_list_foreach_safe(&cs->subsurfaces, p, tmp) {
        comp_subsurface *sub =
            oriel_list_entry(p, comp_subsurface, link);
        if (sub->child)
            sub->child->sub = NULL;
        /* Drop the resource's back-pointer: its destructor must not
         * touch the (about to be freed) entry. */
        if (sub->res)
            wl_resource_set_user_data(sub->res, NULL);
        sub_release_cached(sub);
        oriel_list_unlink(&sub->link);
        free(sub);
    }
    oriel_list_init(&cs->subsurfaces);
    /* Detach from parent when this surface was a subsurface child. */
    if (cs->sub) {
        comp_subsurface *sub = cs->sub;
        sub->child = NULL;
        /* The wl_subsurface resource was created after the child
         * wl_surface, so it can outlive this destroy: its user_data
         * must not point at the entry being freed here. */
        if (sub->res)
            wl_resource_set_user_data(sub->res, NULL);
        sub_release_cached(sub);
        oriel_list_unlink(&sub->link);
        free(sub);
        cs->sub = NULL;
    }
}

/* ---- wl_subsurface requests ---------------------------------------------- */

static void sub_destroy(struct wl_client *client, struct wl_resource *res)
{
    ORIEL_UNUSED(client);
    wl_resource_destroy(res);
}

static void sub_set_position(struct wl_client *client, struct wl_resource *res,
                              int32_t x, int32_t y)
{
    ORIEL_UNUSED(client);
    comp_subsurface *sub = wl_resource_get_user_data(res);
    if (!sub) return;
    sub->pending_x = x;
    sub->pending_y = y;
}

static void sub_place_above(struct wl_client *client, struct wl_resource *res,
                            struct wl_resource *sibling)
{
    ORIEL_UNUSED(client);
    comp_subsurface *sub = wl_resource_get_user_data(res);
    /* The protocol passes the sibling's wl_surface resource: its user
     * data is the comp_surface; the subsurface hangs off cs->sub.  It
     * used to be dereferenced as comp_subsurface directly -- garbage
     * pointer comparisons, and place_above/below never worked. */
    comp_surface *sib_cs = sibling ? wl_resource_get_user_data(sibling) : NULL;
    comp_subsurface *sib = sib_cs ? sib_cs->sub : NULL;
    if (!sub || !sib || sub == sib || sub->parent != sib->parent)
        return;   /* sub == sib would unlink the node and relink through
                   * its own prev/next (self-linked): the subsurface is
                   * silently dropped from the parent's list (audit C9) */
    /* Move 'sub' directly before 'sib' in the parent's child list
     * (the list renders in order, so earlier = below). */
    oriel_list_unlink(&sub->link);
    sub->link.prev = sib->link.prev;
    sub->link.next = &sib->link;
    sib->link.prev->next = &sub->link;
    sib->link.prev = &sub->link;
}

static void sub_place_below(struct wl_client *client, struct wl_resource *res,
                            struct wl_resource *sibling)
{
    ORIEL_UNUSED(client);
    comp_subsurface *sub = wl_resource_get_user_data(res);
    comp_surface *sib_cs = sibling ? wl_resource_get_user_data(sibling) : NULL;
    comp_subsurface *sib = sib_cs ? sib_cs->sub : NULL;
    if (!sub || !sib || sub == sib || sub->parent != sib->parent)
        return;   /* audit C9: same as place_above */
    oriel_list_unlink(&sub->link);
    sub->link.next = sib->link.next;
    sub->link.prev = &sib->link;
    sib->link.next->prev = &sub->link;
    sib->link.next = &sub->link;
}

static void sub_set_sync(struct wl_client *client, struct wl_resource *res)
{
    ORIEL_UNUSED(client);
    comp_subsurface *sub = wl_resource_get_user_data(res);
    if (sub)
        sub->sync = true;
}

static void sub_set_desync(struct wl_client *client, struct wl_resource *res)
{
    ORIEL_UNUSED(client);
    comp_subsurface *sub = wl_resource_get_user_data(res);
    if (!sub)
        return;
    sub->sync = false;
    apply_cached_commit(sub);   /* held state becomes visible now */
}

static const struct wl_subsurface_interface subsurface_handlers = {
    .destroy      = sub_destroy,
    .set_position = sub_set_position,
    .place_above  = sub_place_above,
    .place_below  = sub_place_below,
    .set_sync     = sub_set_sync,
    .set_desync   = sub_set_desync,
};

static void subsurface_res_destroy(struct wl_resource *res)
{
    comp_subsurface *sub = wl_resource_get_user_data(res);
    if (!sub) return;
    sub_release_cached(sub);
    if (sub->child) {
        sub->child->sub = NULL;
        /* The child wl_surface may outlive the wl_subsurface object. */
    }
    oriel_list_unlink(&sub->link);
    free(sub);
    wl_resource_set_user_data(res, NULL);
}

/* ---- wl_subcompositor ------------------------------------------------------ */

static void subcomp_destroy(struct wl_client *client, struct wl_resource *res)
{
    ORIEL_UNUSED(client);
    wl_resource_destroy(res);
}

static void subcomp_get_subsurface(struct wl_client *client,
                                   struct wl_resource *res, uint32_t id,
                                   struct wl_resource *surface,
                                   struct wl_resource *parent_res)
{
    comp_surface *child = surface ? wl_resource_get_user_data(surface) : NULL;
    comp_surface *parent =
        parent_res ? wl_resource_get_user_data(parent_res) : NULL;
    if (!child || !parent) {
        wl_resource_post_error(res,
            WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE,
            "get_subsurface needs real surfaces");
        return;
    }
    if (child->sub) {
        wl_resource_post_error(res,
            WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE,
            "surface already has a role (subsurface assigned)");
        return;
    }
    struct wl_resource *sres =
        wl_resource_create(client, &wl_subsurface_interface,
                           wl_resource_get_version(res), id);
    if (!sres) { wl_client_post_no_memory(client); return; }
    comp_subsurface *sub = oriel_xcalloc(1, sizeof(*sub));
    sub->res = sres;
    sub->parent = parent;
    sub->child = child;
    sub->sync = true;   /* spec default */
    comp_buf_watch_init(&sub->cache_watch, NULL, sub, false);
    child->sub = sub;
    oriel_list_append(&parent->subsurfaces, &sub->link);
    wl_resource_set_implementation(sres, &subsurface_handlers, sub,
                                   subsurface_res_destroy);
}

static const struct wl_subcompositor_interface subcompositor_handlers = {
    .destroy       = subcomp_destroy,
    .get_subsurface = subcomp_get_subsurface,
};

static void bind_subcompositor(struct wl_client *client, void *data,
                               uint32_t version, uint32_t name)
{
    ORIEL_UNUSED(data);
    struct wl_resource *res =
        wl_resource_create(client, &wl_subcompositor_interface, version, name);
    if (!res) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &subcompositor_handlers, NULL, NULL);
}

/* ---- init ------------------------------------------------------------------- */

void comp_subsurface_init(oriel_comp *c)
{
    c->subcompositor_global = wl_global_create(c->display,
        &wl_subcompositor_interface, 1, c, bind_subcompositor);
}
