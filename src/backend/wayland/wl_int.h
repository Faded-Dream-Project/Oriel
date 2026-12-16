/* Oriel Wayland internals — NOT installed, NOT public.
 *
 * Thin state around a libwayland-client connection. */
#ifndef ORIEL_WL_INT_H
#define ORIEL_WL_INT_H

#include <wayland-client.h>

#include "oriel/wayland.h"
#include "oriel/list.h"
#include "oriel/map.h"
#include "oriel/util.h"

/* One discovered global. */
typedef struct oriel_wl_global_ent {
    oriel_wl_global g;
    oriel_list_link link;
} oriel_wl_global_ent;

struct oriel_wl_conn {
    struct wl_display  *display;
    struct wl_registry *registry;
    oriel_list          globals;
    size_t              nglobals;
    oriel_wl_globals_cb globals_cb;
    void               *globals_ud;

    /* wl_output mode events (installed by session glue). */
    oriel_wl_output_mode_cb mode_cb;
    void                   *mode_ud;
};

/* client.c: session glue uses these. */
void oriel_wl__conn_set_mode_handler(oriel_wl_conn *c,
                                      oriel_wl_output_mode_cb cb, void *ud);
void oriel_wl__bind_outputs(oriel_wl_conn *c);

#endif
