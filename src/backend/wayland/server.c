/* Oriel Wayland compositor — core server (v0.4).
 *
 * libwayland-server owns the wire (demarshal, object maps, client
 * bookkeeping); this file implements the core globals on top:
 * wl_compositor (-> wl_surface, wl_region), the built-in wl_shm
 * (wl_display_init_shm: pools + buffer mapping by libwayland itself),
 * and wl_output.  The display socket is created by libwayland; its
 * event loop fd (which multiplexes every client connection) is watched
 * by the oriel_loop, so a compositor built on Oriel keeps its single
 * poll(2) loop and stays fully event-driven.
 */
#include "server_int.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "oriel/log.h"
#include "oriel/util.h"
#include "oriel/loop.h"
#include "wm/session_int.h"

/* The shim's header declares this with an int return; libwayland's
 * public API documents it as returning 0 on success, -1 on failure. */
extern int wl_display_init_shm(struct wl_display *display);

/* ---- helpers ---------------------------------------------------------------- */

comp_client *comp_find_client(oriel_comp *c, struct wl_client *wl)
{
    if (!c || !wl) return NULL;
    oriel_list_link *p;
    oriel_list_foreach(&c->clients, p) {
        comp_client *cl = oriel_list_entry(p, comp_client, link);
        if (cl->wl == wl)
            return cl;
    }
    return NULL;
}

uint32_t comp_next_serial(oriel_comp *c)
{
    return c ? ++c->serial : 0;
}

void comp_protocol_error(struct wl_resource *res, uint32_t code,
                         const char *msg)
{
    oriel_error("comp: protocol error: %s", msg);
    wl_resource_post_error(res, code, "%s", msg);
}

/* ---- surface bookkeeping ---------------------------------------------------- */

/* A watched wl_buffer died (wl_buffer_destroy, or client teardown in
 * id order): forget the reference instead of dereferencing freed
 * memory later.  Runs before libwayland's own shm buffer destructor,
 * so the mapping fields are simply dropped. */
static void buf_watch_destroyed(struct wl_listener *l, void *data)
{
    comp_buf_watch *w = (comp_buf_watch *)l;   /* listener is first */
    ORIEL_UNUSED(data);
    wl_list_remove(&w->listener.link);
    wl_list_init(&w->listener.link);
    if (w->pending) {
        if (w->cs && w->cs->pending_buffer == w->res)
            w->cs->pending_buffer = NULL;
    } else if (w->sub) {
        if (w->sub->cached_buffer == w->res)
            w->sub->cached_buffer = NULL;
    } else {
        comp_surface *cs = w->cs;
        if (cs) {
            cs->buffer.shm_buffer = NULL;
            cs->buffer.data = NULL;
            cs->has_buffer = false;
            comp_surface_drop_pixbuf(cs);
        }
    }
    w->res = NULL;
}

void comp_buf_watch_init(comp_buf_watch *w, comp_surface *cs,
                         comp_subsurface *sub, bool pending)
{
    w->cs = cs;
    w->sub = sub;
    w->pending = pending;
    w->res = NULL;
    w->listener.notify = buf_watch_destroyed;
    wl_list_init(&w->listener.link);
}

void comp_buf_watch_set(comp_buf_watch *w, struct wl_resource *res)
{
    if (w->res == res)
        return;
    if (w->res) {
        wl_list_remove(&w->listener.link);
        wl_list_init(&w->listener.link);
        w->res = NULL;
    }
    if (res) {
        w->res = res;
        wl_resource_add_destroy_listener(res, &w->listener);
    }
}

/* Drop the pixbuf wrapper of the current buffer.  The wrapper header is
 * compositor-owned (the pixels belong to the client's pool mapping and
 * are not freed here); it must be dropped whenever the buffer goes
 * away, or the wrapper dangles and every re-wrap leaks the old one. */
void comp_surface_drop_pixbuf(comp_surface *cs)
{
    if (cs->as_pixbuf) {
        oriel_pixbuf_destroy(cs->as_pixbuf);
        cs->as_pixbuf = NULL;
    }
    cs->pixbuf_valid = false;
}

/* Release the current buffer back to the client (it may reuse the wl
 * buffer for the next frame). */
void comp_surface_release_buffer(comp_surface *cs)
{
    if (cs->buffer.shm_buffer) {
        wl_buffer_send_release(cs->buffer.shm_buffer);
        cs->buffer.shm_buffer = NULL;
    }
    comp_buf_watch_set(&cs->cur_watch, NULL);
    cs->buffer.data = NULL;
    cs->has_buffer = false;
    comp_surface_drop_pixbuf(cs);
}

/* Detach pending state (attach-before-commit ordering). */
static void surface_detach_pending(comp_surface *cs)
{
    if (cs->pending_buffer) {
        wl_buffer_send_release(cs->pending_buffer);
        cs->pending_buffer = NULL;
    }
    comp_buf_watch_set(&cs->pend_watch, NULL);
    cs->pending_dx = cs->pending_dy = 0;
}

/* The wl_surface resource destructor: runs on client destroy of the
 * surface, on wl_surface.destroy, and at client disconnect.  Resources
 * created later (xdg_surface, toplevel/popup) may outlive this destroy
 * by ID order, so their user_data pointers are cleared before free. */
static void surface_res_destroy(struct wl_resource *res)
{
    comp_surface *cs = wl_resource_get_user_data(res);
    if (!cs) return;
    oriel_comp *c = cs->comp;
    if (cs->role == SURFACE_ROLE_LAYER)
        comp_layer_surface_destroyed(cs);   /* §6.1 chrome teardown */
    else if (cs->role != SURFACE_ROLE_NONE)
        comp_xdg_surface_destroyed(cs);   /* role + session teardown */
    comp_glue_surface_unmapped(cs);
    /* Subsurface teardown: detach from the parent tree and free the
     * child entries; each wl_subsurface resource destructor frees its
     * own comp_subsurface, so only orphaned entries remain. */
    comp_subsurface_surface_destroyed(cs);
    surface_detach_pending(cs);
    comp_surface_release_buffer(cs);
    comp_surface_drop_pixbuf(cs);   /* last wrapper header, if any */
    /* Later-dying resources must not see freed memory. */
    if (cs->xdg_surface_res)
        wl_resource_set_user_data(cs->xdg_surface_res, NULL);
    oriel_list_unlink(&cs->link);
    oriel_list_unlink(&cs->global_link);
    free(cs);
    ORIEL_UNUSED(c);
}

/* Public: kill a surface's resources immediately (compositor close). */
void comp_surface_destroyed(comp_surface *cs)
{
    if (!cs) return;
    comp_glue_surface_unmapped(cs);
    wl_resource_set_user_data(cs->res, NULL);  /* destructor no-op now */
    surface_res_destroy(cs->res);
}

comp_surface *comp_surface_from_res(struct wl_resource *res)
{
    return wl_resource_get_user_data(res);
}

/* ---- wl_surface handlers ------------------------------------------------------ */

static void surf_destroy(struct wl_client *client, struct wl_resource *res)
{
    ORIEL_UNUSED(client);
    wl_resource_destroy(res);   /* surface_res_destroy runs */
}

static void surf_attach(struct wl_client *client, struct wl_resource *res,
                        struct wl_resource *buffer, int32_t dx, int32_t dy)
{
    ORIEL_UNUSED(client);
    comp_surface *cs = wl_resource_get_user_data(res);
    if (!cs) return;
    if (cs->pending_buffer)
        wl_buffer_send_release(cs->pending_buffer);
    cs->pending_buffer = buffer;
    comp_buf_watch_set(&cs->pend_watch, buffer);
    cs->pending_dx = dx;
    cs->pending_dy = dy;
    /* attach(NULL) detaches at the next commit: the surface unmaps
     * (the role stays; a later attach re-maps). */
    cs->pending_detach = (buffer == NULL);
}

/* surface damage -> bounding box (matches the pixbuf damage model) */
static void surf_damage(struct wl_client *client, struct wl_resource *res,
                        int32_t x, int32_t y, int32_t w, int32_t h)
{
    ORIEL_UNUSED(client);
    comp_surface *cs = wl_resource_get_user_data(res);
    if (!cs) return;
    if (!cs->damage_valid) {
        cs->damage_x = x; cs->damage_y = y;
        cs->damage_w = w; cs->damage_h = h;
        cs->damage_valid = true;
    } else {
        int x2 = cs->damage_x + cs->damage_w;
        int y2 = cs->damage_y + cs->damage_h;
        if (x < cs->damage_x) cs->damage_x = x;
        if (y < cs->damage_y) cs->damage_y = y;
        if (x + w > x2) x2 = x + w;
        if (y + h > y2) y2 = y + h;
        cs->damage_w = x2 - cs->damage_x;
        cs->damage_h = y2 - cs->damage_y;
    }
}

static void surf_frame(struct wl_client *client, struct wl_resource *res,
                       uint32_t id)
{
    comp_surface *cs = wl_resource_get_user_data(res);
    if (!cs) return;
    frame_cb *cb = oriel_xcalloc(1, sizeof(*cb));
    struct wl_resource *cb_res =
        wl_resource_create(client, &wl_callback_interface, 1, id);
    if (!cb_res) { free(cb); wl_client_post_no_memory(client); return; }
    wl_resource_set_destructor(cb_res, comp_frame_cb_destroy);
    cb->res = cb_res;
    wl_resource_set_user_data(cb_res, cb);
    wl_list_insert(cs->comp->frame_callbacks.prev, &cb->link);
}

static void surf_set_opaque_region(struct wl_client *client,
                                   struct wl_resource *res,
                                   struct wl_resource *region)
{
    ORIEL_UNUSED(client); ORIEL_UNUSED(res); ORIEL_UNUSED(region);
    /* v0.4: opaque/input regions recorded but the software compositor
     * blits everything; scanout hints matter with a GPU backend. */
}

static void surf_set_input_region(struct wl_client *client,
                                  struct wl_resource *res,
                                  struct wl_resource *region)
{
    ORIEL_UNUSED(client); ORIEL_UNUSED(res); ORIEL_UNUSED(region);
}

static void surf_commit(struct wl_client *client, struct wl_resource *res)
{
    ORIEL_UNUSED(client);
    comp_surface *cs = wl_resource_get_user_data(res);
    if (!cs) return;
    oriel_comp *c = cs->comp;

    /* NULL buffer committed: unmap (spec: a commit after attach(NULL)
     * makes the surface empty -- previously it was a no-op and the
     * window stayed on screen with stale pixels). */
    if (cs->pending_detach) {
        cs->pending_detach = false;
        if (cs->sub && cs->sub->sync) {
            /* Subsurface sync mode: hold the detach like a held
             * buffer -- the child's unmap becomes visible only when
             * the parent commits (spec).  It used to unmap a frame
             * early (audit C7). */
            cs->sub->cached_detach = true;
        } else {
            comp_surface_release_buffer(cs);
            comp_glue_surface_unmapped(cs);
            c->fb_dirty = true;
        }
    }

    /* Buffer becomes current (wl_shm mapping provided by libwayland). */
    if (cs->pending_buffer) {
        /* Subsurface sync mode: hold this attach until the parent
         * commits; the visible buffer stays until then. */
        if (comp_subsurface_child_attach(cs, &cs->pending_buffer,
                                         &cs->pending_dx, &cs->pending_dy)) {
            /* Captured (the subsurface's own watch tracks it now):
             * nothing to promote at this commit. */
            comp_buf_watch_set(&cs->pend_watch, NULL);
        } else {
            struct wl_shm_buffer *shm = wl_shm_buffer_get(cs->pending_buffer);
            if (!shm) {
                comp_protocol_error(res, 0, "only wl_shm buffers are supported");
                return;
            }
            /* Release the old buffer, adopt the new one. */
            comp_surface_release_buffer(cs);
            cs->buffer.shm_buffer = cs->pending_buffer;
            cs->buffer.width  = wl_shm_buffer_get_width(shm);
            cs->buffer.height = wl_shm_buffer_get_height(shm);
            cs->buffer.stride = wl_shm_buffer_get_stride(shm);
            cs->buffer.format = wl_shm_buffer_get_format(shm);
            cs->buffer.data   = wl_shm_buffer_get_data(shm);
            cs->has_buffer = true;
            cs->pixbuf_valid = false;
            comp_buf_watch_set(&cs->cur_watch, cs->buffer.shm_buffer);
            cs->pending_buffer = NULL;
            comp_buf_watch_set(&cs->pend_watch, NULL);
        }
    }
    if (cs->has_buffer && !cs->damage_valid) {
        cs->damage_x = 0; cs->damage_y = 0;
        cs->damage_w = cs->buffer.width;
        cs->damage_h = cs->buffer.height;
        cs->damage_valid = true;
    }

    /* Role commit: xdg configure/ack state machine + session mapping.
     * §6.1 layer chrome has its own (simpler) state machine. */
    if (cs->role == SURFACE_ROLE_LAYER)
        comp_layer_on_commit(cs);
    else
        comp_xdg_on_commit(cs);

    /* Subsurface tree: apply positions, release sync-mode caches. */
    comp_subsurface_parent_committed(cs);

    cs->damage_valid = false;   /* damage consumed by this commit */
    cs->damage_w = cs->damage_h = 0;
    c->fb_dirty = true;
}

static void surf_set_buffer_transform(struct wl_client *client,
                                      struct wl_resource *res, int32_t t)
{
    ORIEL_UNUSED(client); ORIEL_UNUSED(res); ORIEL_UNUSED(t);
}

static void surf_set_buffer_scale(struct wl_client *client,
                                  struct wl_resource *res, int32_t s)
{
    ORIEL_UNUSED(client); ORIEL_UNUSED(res); ORIEL_UNUSED(s);
}

static void surf_damage_buffer(struct wl_client *client,
                               struct wl_resource *res,
                               int32_t x, int32_t y, int32_t w, int32_t h)
{
    /* v0.4: scale 1, transform normal — buffer space == surface space. */
    surf_damage(client, res, x, y, w, h);
}

static void surf_offset(struct wl_client *client, struct wl_resource *res,
                        int32_t x, int32_t y)
{
    ORIEL_UNUSED(client); ORIEL_UNUSED(res); ORIEL_UNUSED(x); ORIEL_UNUSED(y);
}

static const struct wl_surface_interface surface_handlers = {
    .destroy               = surf_destroy,
    .attach                = surf_attach,
    .damage                = surf_damage,
    .frame                 = surf_frame,
    .set_opaque_region     = surf_set_opaque_region,
    .set_input_region      = surf_set_input_region,
    .commit                = surf_commit,
    .set_buffer_transform  = surf_set_buffer_transform,
    .set_buffer_scale      = surf_set_buffer_scale,
    .damage_buffer         = surf_damage_buffer,
    .offset                = surf_offset,
};

/* ---- wl_region ---------------------------------------------------------------------- */

typedef struct comp_region {
    int32_t x, y, w, h;
} comp_region;

static void region_res_destroy(struct wl_resource *res)
{
    comp_region *r = wl_resource_get_user_data(res);
    free(r);
    wl_resource_set_user_data(res, NULL);
}

static void region_destroy(struct wl_client *client, struct wl_resource *res)
{
    ORIEL_UNUSED(client);
    wl_resource_destroy(res);   /* region_res_destroy runs */
}

static void region_add(struct wl_client *client, struct wl_resource *res,
                       int32_t x, int32_t y, int32_t w, int32_t h)
{
    ORIEL_UNUSED(client);
    comp_region *r = wl_resource_get_user_data(res);
    if (!r) return;
    if (r->w > 0 || r->h > 0) {
        int x2 = r->x + r->w, y2 = r->y + r->h;
        if (x < r->x) r->x = x;
        if (y < r->y) r->y = y;
        if (x + w > x2) x2 = x + w;
        if (y + h > y2) y2 = y + h;
        r->w = x2 - r->x; r->h = y2 - r->y;
    } else {
        r->x = x; r->y = y; r->w = w; r->h = h;
    }
}

static void region_subtract(struct wl_client *client, struct wl_resource *res,
                            int32_t x, int32_t y, int32_t w, int32_t h)
{
    /* v0.4 keeps bounding-box regions; subtraction is accepted and
     * recorded as a no-op (no known client relies on exact subtraction
     * for compositing correctness — only for opaque hint precision). */
    ORIEL_UNUSED(client); ORIEL_UNUSED(res);
    ORIEL_UNUSED(x); ORIEL_UNUSED(y); ORIEL_UNUSED(w); ORIEL_UNUSED(h);
}

static const struct wl_region_interface region_handlers = {
    .destroy   = region_destroy,
    .add       = region_add,
    .subtract  = region_subtract,
};

/* ---- wl_compositor ------------------------------------------------------------ */

static void compositor_create_surface(struct wl_client *client,
                                      struct wl_resource *res, uint32_t id)
{
    oriel_comp *c = wl_resource_get_user_data(res);
    if (!c) return;
    comp_client *cl = comp_find_client(c, client);
    if (!cl) return;
    struct wl_resource *surf_res =
        wl_resource_create(client, &wl_surface_interface,
                           wl_resource_get_version(res), id);
    if (!surf_res) { wl_client_post_no_memory(client); return; }
    comp_surface *cs = oriel_xcalloc(1, sizeof(*cs));
    cs->res = surf_res;
    cs->client = cl;
    cs->comp = c;
    oriel_list_init(&cs->subsurfaces);
    comp_buf_watch_init(&cs->pend_watch, cs, NULL, true);
    comp_buf_watch_init(&cs->cur_watch, cs, NULL, false);
    oriel_list_append(&cl->surfaces, &cs->link);
    oriel_list_append(&c->all_surfaces, &cs->global_link);
    wl_resource_set_implementation(surf_res, &surface_handlers, cs,
                                   surface_res_destroy);
}

static void compositor_create_region(struct wl_client *client,
                                     struct wl_resource *res, uint32_t id)
{
    ORIEL_UNUSED(res);
    comp_region *r = oriel_xcalloc(1, sizeof(*r));
    struct wl_resource *rres =
        wl_resource_create(client, &wl_region_interface, 1, id);
    if (!rres) { free(r); wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(rres, &region_handlers, r,
                                   region_res_destroy);
}

static const struct wl_compositor_interface compositor_handlers = {
    .create_surface = compositor_create_surface,
    .create_region  = compositor_create_region,
};

static void bind_compositor(struct wl_client *client, void *data,
                            uint32_t version, uint32_t name)
{
    oriel_comp *c = data;
    struct wl_resource *res =
        wl_resource_create(client, &wl_compositor_interface, version, name);
    if (!res) { wl_client_post_no_memory(client); return; }
    /* The compositor rides in the resource's user data: handlers need
     * it without any wl_client user-data API (1.22 has none). */
    wl_resource_set_implementation(res, &compositor_handlers, c, NULL);
}

/* ---- wl_output -------------------------------------------------------------------- */

static void bind_output(struct wl_client *client, void *data,
                        uint32_t version, uint32_t name)
{
    oriel_comp *c = data;
    struct wl_resource *res =
        wl_resource_create(client, &wl_output_interface, version, name);
    if (!res) { wl_client_post_no_memory(client); return; }
    /* Headless logical output: fixed physical size, no name event at
     * this version cap (v3); name/description arrive with v4 binds. */
    wl_output_send_geometry(res, 0, 0, 300, 190,
                            WL_OUTPUT_SUBPIXEL_UNKNOWN,
                            "Oriel", "headless",
                            WL_OUTPUT_TRANSFORM_NORMAL);
    wl_output_send_mode(res, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED,
                        c->out_w, c->out_h, c->out_refresh);
    if (version >= 2)
        wl_output_send_scale(res, 1);
    if (version >= 2)
        wl_output_send_done(res);
}

/* ---- frame callbacks ------------------------------------------------------------ */

/* wl_callback resource destructor: unlink + free. */
void comp_frame_cb_destroy(struct wl_resource *res)
{
    frame_cb *cb = wl_resource_get_user_data(res);
    if (!cb) return;
    wl_list_remove(&cb->link);
    free(cb);
    wl_resource_set_user_data(res, NULL);
}

void comp_send_frame_done_all(oriel_comp *c)
{
    if (!c) return;
    frame_cb *cb, *cb_tmp;
    wl_list_for_each_safe(cb, cb_tmp, &c->frame_callbacks, link) {
        wl_callback_send_done(cb->res, comp_next_serial(c));
        /* done is the callback's only event and its lifecycle ENDS
         * here: destroy the resource server-side (the destructor
         * unlinks and frees) instead of relying on the client to do
         * it.  A client that keeps the object around would otherwise
         * receive done again on the next frame -- one done per
         * callback is the contract. */
        wl_resource_destroy(cb->res);
    }
}

/* ---- client lifecycle ------------------------------------------------------------ */

/* The wl_display of a compositor (tests drive it manually). */
struct wl_display *comp_display(oriel_comp *c)
{
    return c ? c->display : NULL;
}

static void on_client_destroy(struct wl_listener *l, void *data)
{
    ORIEL_UNUSED(data);
    comp_client *cl = wl_container_of(l, cl, destroy_listener);
    /* Early destroy: libwayland tears the client's resources down
     * right after this signal (their destructors free the
     * comp_surfaces and unlink from cl->surfaces).  Mark the client
     * dead and drop the wl_client pointer; the bookkeeping itself is
     * freed by sweep_dead_clients once the surfaces are gone -- never
     * here, inside the destroy-signal emit.
     *
     * (libwayland 1.22 has neither wl_client_set_user_data nor
     * destroy_late listeners; the sweep replaces both.) */
    cl->dead = true;
    cl->wl = NULL;
}

static void client_free(oriel_comp *c, comp_client *cl)
{
    oriel_list_unlink(&cl->link);
    c->nclients--;
    oriel_debug("comp: client gone (%zu left)", c->nclients);
    free(cl);
}

/* Free dead clients whose surfaces are all torn down.  Called after
 * every event-loop batch and at display teardown -- always outside the
 * client destroy-signal emit. */
void comp_sweep_dead_clients(oriel_comp *c)
{
    oriel_list_link *p, *tmp;
    oriel_list_foreach_safe(&c->clients, p, tmp) {
        comp_client *cl = oriel_list_entry(p, comp_client, link);
        if (cl->dead && oriel_list_empty(&cl->surfaces))
            client_free(c, cl);
    }
}

/* libwayland fires this for each accepted client. */
static void on_client_created(struct wl_listener *l, void *data)
{
    ORIEL_UNUSED(l);
    struct wl_client *wl = data;
    /* The compositor rides in the per-display "client_created" listener
     * stored INSIDE oriel_comp (wl_container_of recovers it). */
    oriel_comp *c = wl_container_of(l, c, client_created_listener);
    comp_client *cl = oriel_xcalloc(1, sizeof(*cl));
    cl->wl = wl;
    cl->comp = c;
    oriel_list_init(&cl->surfaces);
    cl->destroy_listener.notify = on_client_destroy;
    wl_client_add_destroy_listener(wl, &cl->destroy_listener);
    oriel_list_append(&c->clients, &cl->link);
    c->nclients++;
    oriel_debug("comp: client connected (%zu total)", c->nclients);
}

/* ---- socket + loop bridge --------------------------------------------------------- */

/* libwayland's loop fd is readable: pump all pending work (new client
 * accepts, client requests, idles) without blocking, then flush. */
static void on_evloop_ready(int fd, uint32_t revents, void *ud)
{
    oriel_comp *c = ud;
    ORIEL_UNUSED(fd);
    if (revents & (POLLHUP | POLLERR)) return;
    wl_event_loop_dispatch(c->evloop, 0);
    wl_display_flush_clients(c->display);
    comp_sweep_dead_clients(c);
}

/* ---- lifecycle ----------------------------------------------------------------------- */

static void comp_obj_free(void *p) { free(p); }
static const oriel_object_type comp_type = { "oriel_comp", comp_obj_free };

oriel_comp *oriel_comp_new(const oriel_comp_config *cfg_in)
{
    oriel_comp_config cfg = {0};
    if (cfg_in) cfg = *cfg_in;
    if (cfg.mode != ORIEL_COMP_MODE_NESTED)
        cfg.mode = ORIEL_COMP_MODE_HEADLESS;
    if (cfg.width <= 0)  cfg.width = 64;
    if (cfg.height <= 0) cfg.height = 64;
    if (cfg.refresh_hz <= 0) cfg.refresh_hz = 60000;
    if (cfg.nworkspaces <= 0) cfg.nworkspaces = 9;

    oriel_comp *c = oriel_xcalloc(1, sizeof(*c));
    oriel_object_init(&c->obj, &comp_type, NULL);   /* standalone */
    c->cfg = cfg;
    c->session = oriel_session_new(ORIEL_BACKEND_NONE);
    c->loop = oriel_session_loop(c->session);
    if (cfg.nworkspaces != 9)
        oriel_session_set_workspace_count(c->session, cfg.nworkspaces);

    /* The headless output is a first-class session output. */
    oriel_output_info info = {0};
    snprintf(info.name, sizeof(info.name), "WL-1");
    info.width = cfg.width;
    info.height = cfg.height;
    info.primary = true;
    info.id = 1;
    oriel_session_add_output(c->session, &info);
    c->out_w = cfg.width;
    c->out_h = cfg.height;
    c->out_refresh = cfg.refresh_hz;

    /* Software framebuffer the compositor composes into. */
    c->fb = oriel_pixbuf_new(cfg.width, cfg.height);
    oriel_clear(c->fb, 0xff202020);
    wl_list_init(&c->frame_callbacks);
    oriel_list_init(&c->clients);
    oriel_list_init(&c->all_surfaces);

    c->display = wl_display_create();
    if (!c->display) goto fail;
    c->evloop = wl_display_get_event_loop(c->display);

    /* Globals: compositor/region/surface (v1 cap — wl_surface v6 fields
     * are ignored by this implementation anyway), built-in shm, output
     * (v3 cap: no name/description events needed). */
    c->compositor_global = wl_global_create(c->display,
        &wl_compositor_interface, 1, c, bind_compositor);
    c->output_global = wl_global_create(c->display,
        &wl_output_interface, 3, c, bind_output);
    if (!c->compositor_global || !c->output_global)
        goto fail;
    /* Built-in wl_shm: libwayland advertises the pool/buffer machinery
     * and maps client buffers; Oriel reads them via wl_shm_buffer_*. */
    wl_display_init_shm(c->display);

    /* Hooks that need the compositor pointer before any client binds. */
    c->client_created_listener.notify = on_client_created;
    wl_display_add_client_created_listener(c->display,
                                           &c->client_created_listener);

    comp_xdg_init(c);
    comp_layer_init(c);   /* §6.1 chrome (layer-shell global) */
    comp_subsurface_init(c);
    comp_input_init(c);
    comp_glue_install(c);

    if (cfg.mode == ORIEL_COMP_MODE_HEADLESS) {
        const char *name = cfg.socket_name;
        char auto_name[32];
        if (!name || !*name) {
            snprintf(auto_name, sizeof(auto_name), "oriel-%d", (int)getpid());
            name = auto_name;
        }
        if (wl_display_add_socket(c->display, name) < 0) {
            oriel_error("comp: cannot create display socket '%s': %s",
                        name, strerror(errno));
            goto fail;
        }
        snprintf(c->socket_name, sizeof(c->socket_name), "%s", name);
        c->socket_created = true;
    } else if (cfg.mode == ORIEL_COMP_MODE_NESTED) {
        if (!comp_nested_init(c, cfg.host_socket))
            goto fail;
    }

    /* Bridge libwayland's loop fd into ours: one poll(2) for everything. */
    c->evloop_watch = oriel_loop_watch_fd(
        c->loop, wl_event_loop_get_fd(c->evloop), POLLIN, on_evloop_ready, c);

    oriel_info("comp: compositor up (%s %dx%d, socket %s)",
               c->cfg.mode == ORIEL_COMP_MODE_NESTED ? "nested" : "headless",
               cfg.width, cfg.height, c->socket_name);
    return c;

fail:
    oriel_error("comp: startup failed");
    oriel_comp_destroy(c);
    return NULL;
}

oriel_signal *oriel_comp_destroy_signal(oriel_comp *c)
{
    return c ? &c->obj.destroy : NULL;
}

void oriel_comp_destroy(oriel_comp *c)
{
    if (!c) return;
    if (c->obj.tombstoned) return;
    oriel_object_begin_destroy(&c->obj);
    comp_nested_finish(c);
    /* Seat/pointer-constraint/relative-pointer globals and the served
     * keymap memfd (audit C10: this used to leak one fd per comp). */
    comp_input_finish(c);
    if (c->evloop_watch && c->loop) {
        oriel_loop_unwatch_fd(c->loop, c->evloop_watch);
        c->evloop_watch = 0;
    }
    if (c->display) {
        wl_display_destroy_clients(c->display);
        wl_display_destroy(c->display);
        comp_sweep_dead_clients(c);   /* last dead clients out */
    }
    if (c->session) {
        oriel_session_destroy(c->session);   /* glue uninstall via teardown */
        c->session = NULL;
    }
    if (c->fb)
        oriel_pixbuf_destroy(c->fb);
    oriel_object_release(&c->obj, &c->grave);
}

oriel_session *oriel_comp_session(oriel_comp *c)
{
    return c ? c->session : NULL;
}

oriel_loop *oriel_comp_loop(oriel_comp *c)
{
    return c ? c->loop : NULL;
}

const char *oriel_comp_socket(oriel_comp *c)
{
    return c ? c->socket_name : NULL;
}

/* ---- introspection -------------------------------------------------------------------- */

size_t oriel_comp_client_count(oriel_comp *c)
{
    return c ? c->nclients : 0;
}

oriel_comp_client *oriel_comp_first_client(oriel_comp *c)
{
    if (!c || oriel_list_empty(&c->clients)) return NULL;
    return oriel_list_entry(c->clients.next, comp_client, link);
}

oriel_comp_client *oriel_comp_next_client(oriel_comp *c, oriel_comp_client *cl)
{
    if (!c || !cl || cl->link.next == &c->clients) return NULL;
    return oriel_list_entry(cl->link.next, comp_client, link);
}

const char *oriel_comp_client_appid(const oriel_comp_client *cl)
{
    return cl ? cl->appid : NULL;
}

const char *oriel_comp_client_title(const oriel_comp_client *cl)
{
    return cl ? cl->title : NULL;
}

oriel_surface *oriel_comp_client_surface(oriel_comp_client *cl)
{
    return cl ? cl->session_sf : NULL;
}

oriel_comp_client *oriel_comp_client_from_surface(oriel_comp *c, oriel_surface *sf)
{
    if (!c || !sf) return NULL;
    oriel_list_link *p;
    oriel_list_foreach(&c->clients, p) {
        comp_client *cl = oriel_list_entry(p, comp_client, link);
        if (cl->session_sf == sf)
            return cl;
    }
    return NULL;
}
