/* Oriel Wayland internals — NOT installed. */
#ifndef ORIEL_WL_WIRE_H
#define ORIEL_WL_WIRE_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#include "oriel/wayland.h"
#include "oriel/buffer.h"
#include "oriel/list.h"
#include "oriel/map.h"
#include "oriel/util.h"

/* Fixed object ids (protocol): wl_display is always 1. */
#define ORIEL_WL_REGISTRY_ID 2u

/* Registry global entry (internal). */
typedef struct oriel_wl_global_ent {
    oriel_wl_global g;
    oriel_list_link link;
} oriel_wl_global_ent;

/* A received event. */
typedef struct oriel_wl_event {
    uint32_t object;
    uint32_t opcode;
    const uint8_t *data;   /* payload after the 8-byte header */
    size_t   size;
} oriel_wl_event;

/* Per-object event handler. */
typedef void (*oriel_wl_event_cb)(oriel_wl_conn *c, const oriel_wl_event *ev, void *ud);

typedef struct oriel_wl_event_ent {
    oriel_wl_event_cb cb;
    void *ud;
} oriel_wl_event_ent;

/* wire.c (exported to client.c and later the compositor). */
void oriel_wl_set_event_handler(oriel_wl_conn *c, uint32_t object,
                                 oriel_wl_event_cb cb, void *ud);

/* Test hooks (used by tests/test_wire.c; not part of the public API). */
oriel_wl_conn *oriel_wl_test_connect_fd(int fd);
uint32_t       oriel_wl_test_new_id(uint32_t next);

#endif
