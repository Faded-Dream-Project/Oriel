/* Oriel Wayland client layer — libwayland-client implementation.
 *
 * Connection handling, registry discovery and roundtrips are delegated to
 * libwayland (the known-good implementation); Oriel keeps the same small
 * public surface (oriel/wayland.h) so WM/DE code stays backend-agnostic.
 */
#include "wl_int.h"

#include <string.h>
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

oriel_wl_conn *oriel_wl_connect_fd(void *display_ptr)
{
    struct wl_display *display = display_ptr;
    if (!display) return NULL;
    oriel_wl_conn *c = oriel_xcalloc(1, sizeof(*c));
    c->display = display;
    oriel_list_init(&c->globals);

    c->registry = wl_display_get_registry(display);
    wl_registry_add_listener(c->registry, &registry_listener, c);
    return c;
}

void oriel_wl_disconnect(oriel_wl_conn *c)
{
    if (!c) return;
    oriel_list_link *p, *tmp;
    oriel_list_foreach_safe(&c->globals, p, tmp) {
        oriel_wl_global_ent *g = oriel_list_entry(p, oriel_wl_global_ent, link);
        free((void *)g->g.iface);
        free(g);
    }
    if (c->registry)
        wl_registry_destroy(c->registry);
    wl_display_disconnect(c->display);
    free(c);
}

int oriel_wl_fd(const oriel_wl_conn *c)
{
    return c ? wl_display_get_fd((struct wl_display *)c->display) : -1;
}

int oriel_wl_dispatch(oriel_wl_conn *c)
{
    if (!c) return -1;
    /* Drain the socket into libwayland's queue and dispatch the events.
     * Non-blocking: returns 0 when nothing was pending. */
    if (wl_display_dispatch_pending(c->display) < 0) {
        oriel_error("wl: dispatch failed");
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
    ORIEL_UNUSED(data); ORIEL_UNUSED(output);
    ORIEL_UNUSED(x); ORIEL_UNUSED(y); ORIEL_UNUSED(pw); ORIEL_UNUSED(ph);
    ORIEL_UNUSED(subpixel); ORIEL_UNUSED(make); ORIEL_UNUSED(model);
    ORIEL_UNUSED(transform);
}

static void output_mode(void *data, struct wl_output *output,
                        uint32_t flags, int32_t width, int32_t height, int32_t refresh)
{
    oriel_wl_conn *c = data;
    if ((flags & WL_OUTPUT_MODE_CURRENT) && c->mode_cb)
        c->mode_cb(c, output, width, height, refresh, c->mode_ud);
}

static void output_done(void *data, struct wl_output *output)
{
    ORIEL_UNUSED(data); ORIEL_UNUSED(output);
}

static void output_scale(void *data, struct wl_output *output, int32_t factor)
{
    ORIEL_UNUSED(data); ORIEL_UNUSED(output); ORIEL_UNUSED(factor);
}

static const struct wl_output_listener output_listener = {
    .geometry = output_geometry,
    .mode = output_mode,
    .done = output_done,
    .scale = output_scale,
};

void oriel_wl__conn_set_mode_handler(oriel_wl_conn *c,
                                     oriel_wl_output_mode_cb cb, void *ud)
{
    if (!c) return;
    c->mode_cb = cb;
    c->mode_ud = ud;
}

/* Bind every wl_output global so mode events flow. */
void oriel_wl__bind_outputs(oriel_wl_conn *c)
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
                wl_output_add_listener(out, &output_listener, c);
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
    uint32_t ver = g->version < 3 ? g->version : 3;
    struct wl_output *out = wl_registry_bind(c->registry, g->id,
                                              &wl_output_interface, ver);
    if (out)
        wl_output_add_listener(out, &output_listener, c);
    return out;
}
