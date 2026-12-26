/* Oriel Wayland client layer — libwayland-client implementation.
 *
 * Connection handling, registry discovery and roundtrips are delegated to
 * libwayland (the known-good implementation); Oriel keeps the same small
 * public surface (oriel/wayland.h) so WM/DE code stays backend-agnostic.
 */
#include "wl_int.h"
#include "wayland-client.h"
#include "xdg_shell_protocol.h"
#include "layer_shell_protocol.h"
#include "screencopy_protocol.h"

#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "oriel/log.h"
#include "oriel/util.h"

/* ---- connection --------------------------------------------------------- */

static void registry_global(void *data, struct wl_registry *registry,
                            uint32_t name, const char *iface, uint32_t version);
static void registry_global_remove(void *data, struct wl_registry *registry,
                                   uint32_t name);

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_global_remove,
};

__attribute__((visibility("hidden"))) void oriel_wl__conn_set_session(oriel_wl_conn *c, void *session)
{
    if (c) c->session = session;
}

/* Public API: route client-toolkit events into a session. */
void oriel_wl_conn_set_session(oriel_wl_conn *c, oriel_session *s)
{
    oriel_wl__conn_set_session(c, s);
}

/* Bind (once) the first global with the given interface name, capped to
 * 'version'.  Returns the proxy or NULL.  v0.3: used for wl_shm, wl_seat,
 * wl_compositor, xdg_wm_base, zwlr_layer_shell_v1. */
void *oriel_wl_bind_versioned(oriel_wl_conn *c, const char *iface,
                              uint32_t version)
{
    if (!c || !iface) return NULL;
    oriel_list_link *p;
    oriel_list_foreach(&c->bound, p) {
        oriel_wl_bound *b = oriel_list_entry(p, oriel_wl_bound, link);
        if (strcmp(b->iface, iface) == 0)
            return b->proxy;
    }
    oriel_wl_global_ent *found = NULL;
    oriel_list_foreach(&c->globals, p) {
        oriel_wl_global_ent *g = oriel_list_entry(p, oriel_wl_global_ent, link);
        if (strcmp(g->g.iface, iface) == 0) {
            found = g;
            break;
        }
    }
    if (!found) {
        oriel_debug("wl: no global '%s' to bind", iface);
        return NULL;
    }
    uint32_t ver = found->g.version < version ? found->g.version : version;
    uint32_t name = found->g.id;
    const struct wl_interface *wi = NULL;
    if (strcmp(iface, "wl_output") == 0) wi = &wl_output_interface;
    else if (strcmp(iface, "wl_shm") == 0) wi = &wl_shm_interface;
    else if (strcmp(iface, "wl_seat") == 0) wi = &wl_seat_interface;
    else if (strcmp(iface, "wl_compositor") == 0) wi = &wl_compositor_interface;
    else if (strcmp(iface, "xdg_wm_base") == 0) wi = &xdg_wm_base_interface;
    else if (strcmp(iface, "zwlr_layer_shell_v1") == 0)
        wi = &zwlr_layer_shell_v1_interface;
    else if (strcmp(iface, "zwlr_screencopy_manager_v1") == 0)
        wi = &zwlr_screencopy_manager_v1_interface;
    if (!wi) {
        oriel_warn("wl: bind_versioned: no interface struct for %s", iface);
        return NULL;
    }
    struct wl_proxy *proxy = wl_registry_bind(c->registry, name, wi, ver);
    if (!proxy) return NULL;
    oriel_wl_bound *b = oriel_xcalloc(1, sizeof(*b));
    if (!b) return NULL;
    b->iface = oriel_xstrdup(iface);
    b->version = ver;
    b->proxy = proxy;
    oriel_list_append(&c->bound, &b->link);
    oriel_debug("wl: bound %s v%u", iface, ver);
    return b->proxy;
}

oriel_wl_conn *oriel_wl_connect(const char *socket_name)
{
    struct wl_display *display = wl_display_connect(socket_name);
    if (!display) {
        oriel_debug("wl: cannot connect to '%s'",
                    socket_name ? socket_name : "(default)");
        return NULL;
    }
    return oriel_wl_connect_fd(display);
}

static void wl_conn_obj_free(void *p) { free(p); }
static const oriel_object_type wl_conn_type =
    { "oriel_wl_conn", wl_conn_obj_free };

oriel_wl_conn *oriel_wl_connect_fd(void *display_ptr)
{
    struct wl_display *display = display_ptr;
    if (!display) return NULL;
    oriel_wl_conn *c = oriel_xcalloc(1, sizeof(*c));
    oriel_object_init(&c->obj, &wl_conn_type, NULL);   /* standalone */
    c->display = display;
    oriel_list_init(&c->globals);
    oriel_list_init(&c->bound);
    oriel_list_init(&c->outputs);

    c->registry = wl_display_get_registry(display);
    wl_registry_add_listener(c->registry, &registry_listener, c);
    return c;
}

oriel_signal *oriel_wl_destroy_signal(oriel_wl_conn *c)
{
    return c ? &c->obj.destroy : NULL;
}

void oriel_wl_disconnect(oriel_wl_conn *c)
{
    if (!c) return;
    if (c->obj.tombstoned) return;
    oriel_object_begin_destroy(&c->obj);
    oriel_wl_frame_reqs_finish(c);   /* pending frame reqs die with it */
    oriel_list_link *p, *tmp;
    oriel_list_foreach_safe(&c->globals, p, tmp) {
        oriel_wl_global_ent *g = oriel_list_entry(p, oriel_wl_global_ent, link);
        free((void *)g->g.iface);
        free(g);
    }
    oriel_list_foreach_safe(&c->bound, p, tmp) {
        oriel_wl_bound *b = oriel_list_entry(p, oriel_wl_bound, link);
        free(b->iface);
        free(b);
    }
    oriel_list_foreach_safe(&c->outputs, p, tmp) {
        wl_out_state *st = oriel_list_entry(p, wl_out_state, link);
        free(st);
    }
    if (c->registry)
        wl_registry_destroy(c->registry);
    wl_display_disconnect(c->display);
    oriel_object_release(&c->obj, &c->grave);
}

int oriel_wl_fd(const oriel_wl_conn *c)
{
    return c ? wl_display_get_fd((struct wl_display *)c->display) : -1;
}

int oriel_wl_flush(oriel_wl_conn *c)
{
    if (!c) return -1;
    /* Push queued requests to the compositor.  Requests otherwise sit
     * in the connection buffer until the next dispatch -- a nested
     * compositor whose host sends nothing unprompted would never get
     * its first commit (and thus never map) without an explicit flush.
     * EAGAIN (full socket buffer) is not an error: a later dispatch
     * retries. */
    if (wl_display_flush(c->display) < 0 && errno != EAGAIN) {
        oriel_error("wl: flush failed (errno %d)", errno);
        return -1;
    }
    return 0;
}

int oriel_wl_dispatch(oriel_wl_conn *c)
{
    if (!c) return -1;
    /* Read the socket into the default queue and dispatch (blocking
     * until at least one event batch arrives).  Use
     * oriel_wl_dispatch_pending() for non-blocking pumps. */
    if (wl_display_dispatch(c->display) < 0) {
        int err = wl_display_get_error(c->display);
        uint32_t ifc_id = 0;
        const struct wl_interface *bad = NULL;
        wl_display_get_protocol_error(c->display, &bad, &ifc_id);
        oriel_error("wl: dispatch failed (errno %d, interface id %u, "
                    "interface %s)", err, ifc_id,
                    bad ? bad->name : "?");
        return -1;
    }
    return 0;
}

int oriel_wl_dispatch_pending(oriel_wl_conn *c)
{
    if (!c) return -1;
    if (wl_display_dispatch_pending(c->display) < 0) {
        int err = wl_display_get_error(c->display);
        uint32_t ifc_id = 0;
        const struct wl_interface *bad = NULL;
        wl_display_get_protocol_error(c->display, &bad, &ifc_id);
        oriel_error("wl: dispatch failed (errno %d, interface id %u, "
                    "interface %s)", err, ifc_id,
                    bad ? bad->name : "?");
        return -1;
    }
    if (wl_display_flush(c->display) < 0) {
        oriel_error("wl: flush failed");
        return -1;
    }
    return 0;
}

int oriel_wl_roundtrip(oriel_wl_conn *c)
{
    if (!c) return -1;
    if (wl_display_roundtrip(c->display) < 0) {
        oriel_error("wl: roundtrip failed");
        return -1;
    }
    return 0;
}

/* ---- registry ------------------------------------------------------------- */

static void registry_global(void *data, struct wl_registry *registry,
                           uint32_t name, const char *iface, uint32_t version)
{
    oriel_wl_conn *c = data;
    ORIEL_UNUSED(registry);
    oriel_wl_global_ent *ent = oriel_xcalloc(1, sizeof(*ent));
    ent->g.id = name;
    ent->g.iface = oriel_xstrdup(iface);
    ent->g.version = version;
    oriel_list_append(&c->globals, &ent->link);
    c->nglobals++;
    if (c->globals_cb)
        c->globals_cb(&ent->g, c->globals_ud);
}

static void registry_global_remove(void *data, struct wl_registry *registry,
                                   uint32_t name)
{
    oriel_wl_conn *c = data;
    ORIEL_UNUSED(registry);
    oriel_list_link *p, *tmp;
    oriel_list_foreach_safe(&c->globals, p, tmp) {
        oriel_wl_global_ent *g = oriel_list_entry(p, oriel_wl_global_ent, link);
        if (g->g.id == name) {
            oriel_list_unlink(&g->link);
            free((void *)g->g.iface);
            free(g);
            c->nglobals--;
            return;
        }
    }
}

void oriel_wl_set_globals_handler(oriel_wl_conn *c, oriel_wl_globals_cb cb, void *ud)
{
    if (!c) return;
    c->globals_cb = cb;
    c->globals_ud = ud;
}

size_t oriel_wl_global_count(const oriel_wl_conn *c)
{
    return c ? c->nglobals : 0;
}

const oriel_wl_global *oriel_wl_global_at(const oriel_wl_conn *c, size_t i)
{
    if (!c || i >= c->nglobals) return NULL;
    oriel_list_link *p = c->globals.next;
    for (size_t k = 0; k < i; k++)
        p = p->next;
    return &oriel_list_entry(p, oriel_wl_global_ent, link)->g;
}

/* ---- wl_output events ------------------------------------------------------- */

static void output_geometry(void *data, struct wl_output *output,
                            int32_t x, int32_t y,
                            int32_t pw, int32_t ph, int32_t subpixel,
                            const char *make, const char *model, int32_t transform)
{
    wl_out_state *st = data;
    ORIEL_UNUSED(subpixel);
    ORIEL_UNUSED(output);
    st->x = x; st->y = y; st->pw = pw; st->ph = ph;
    st->transform = transform;
    if (make)
        snprintf(st->make, sizeof(st->make), "%s", make);
    if (model)
        snprintf(st->model, sizeof(st->model), "%s", model);
}

static void output_mode(void *data, struct wl_output *output,
                        uint32_t flags, int32_t width, int32_t height, int32_t refresh)
{
    wl_out_state *st = data;
    if (flags & WL_OUTPUT_MODE_CURRENT) {
        oriel_wl_conn *c = (oriel_wl_conn *)st->conn;
        if (c->mode_cb)
            c->mode_cb(c, output, width, height, refresh, c->mode_ud);
        /* Public API hook (oriel_wl_set_output_mode_handler). */
        if (c->user_mode_cb)
            c->user_mode_cb(c, output, width, height, refresh,
                            c->user_mode_ud);
        st->have_mode = true;
    }
}

static void output_done(void *data, struct wl_output *output)
{
    /* 'done' finalizes a batch of output events; v0.3 keeps per-event
     * behavior (mode events fire through mode_cb as they arrive). */
    ORIEL_UNUSED(data);
    ORIEL_UNUSED(output);
}

static void output_scale(void *data, struct wl_output *output, int32_t factor)
{
    wl_out_state *st = data;
    ORIEL_UNUSED(output);
    st->scale = factor;
}

static const struct wl_output_listener output_listener = {
    .geometry = output_geometry,
    .mode = output_mode,
    .done = output_done,
    .scale = output_scale,
};

/* Public API (wayland.h): the user-mode output hook.  This was
 * declared in the public header with NO implementation -- a stub
 * declaration (roadmap rule: if it is not implemented, it is not
 * declared). */
void oriel_wl_set_output_mode_handler(oriel_wl_conn *c,
                                      oriel_wl_output_mode_cb cb, void *ud)
{
    if (!c) return;
    c->user_mode_cb = cb;
    c->user_mode_ud = ud;
}

__attribute__((visibility("hidden"))) void oriel_wl__conn_set_mode_handler(oriel_wl_conn *c,
                                     oriel_wl_output_mode_cb cb, void *ud)
{
    if (!c) return;
    c->mode_cb = cb;
    c->mode_ud = ud;
}

/* Bind every wl_output global so mode events flow. */
__attribute__((visibility("hidden"))) void oriel_wl__bind_outputs(oriel_wl_conn *c)
{
    if (!c) return;
    oriel_list_link *p;
    oriel_list_foreach(&c->globals, p) {
        oriel_wl_global_ent *g = oriel_list_entry(p, oriel_wl_global_ent, link);
        if (strcmp(g->g.iface, "wl_output") == 0) {
            /* Advertised version: libwayland's listener is v3-capable. */
            uint32_t ver = g->g.version < 3 ? g->g.version : 3;
            struct wl_output *out = wl_registry_bind(c->registry, g->g.id,
                                                     &wl_output_interface, ver);
            if (out) {
                wl_out_state *st = oriel_xcalloc(1, sizeof(*st));
                st->conn = (struct _oriel_wl_conn *)c;
                st->output = out;
                st->scale = 1;
                oriel_list_append(&c->outputs, &st->link);
                wl_output_add_listener(out, &output_listener, st);
                oriel_debug("wl: bound wl_output %u (v%u)", g->g.id, ver);
            }
        }
    }
}

/* Bind any global (public hook for advanced users). */
void *oriel_wl_bind(oriel_wl_conn *c, const oriel_wl_global *g)
{
    if (!c || !g) return NULL;
    /* Only wl_output is meaningful today; more interfaces arrive per the
     * roadmap (xdg-shell etc. in v0.3). */
    if (strcmp(g->iface, "wl_output") != 0) {
        oriel_debug("wl: bind of %s not supported yet", g->iface);
        return NULL;
    }
    /* The output listener's data must be a wl_out_state (its handlers
     * dereference st->conn / write st->have_mode): the old public bind
     * passed the conn itself and corrupted memory on the first mode
     * event.  Same setup as the internal path above. */
    uint32_t ver = g->version < 3 ? g->version : 3;
    struct wl_output *out = wl_registry_bind(c->registry, g->id,
                                              &wl_output_interface, ver);
    if (out) {
        wl_out_state *st = oriel_xcalloc(1, sizeof(*st));
        st->conn = (struct _oriel_wl_conn *)c;
        st->output = out;
        st->scale = 1;
        oriel_list_append(&c->outputs, &st->link);
        wl_output_add_listener(out, &output_listener, st);
        oriel_debug("wl: bound wl_output %u (v%u)", g->id, ver);
    }
    return out;
}
