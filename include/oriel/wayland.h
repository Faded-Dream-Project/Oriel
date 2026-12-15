/* Oriel Wayland foundation — a from-scratch implementation of the
 * Wayland wire protocol (no libwayland).
 *
 * Wayland is the *second* citizen in Oriel.  This foundation gives:
 *
 *   1. A complete wire-protocol marshalling layer (object ids, new-id
 *      allocation, file-descriptor passing over SCM_RIGHTS) — usable by
 *      any client, including a nested compositor.
 *   2. A client connection to any Wayland compositor: connect to
 *      $WAYLAND_DISPLAY, handshake, wl_registry discovery and globals
 *      enumeration — the toolkit a DE author needs to write panels,
 *      tray clients, XDG launcher surfaces and nested compositors today.
 *   3. The compositor side is roadmap (see Roadmap.md): the same wire
 *      layer will serve as the base for Oriel's own server implementation
 *      in a later milestone.
 *
 * Why from scratch?  libwayland is one more build+link dependency, its
 * scanner-generated code is heavy, and owning the wire lets Oriel enforce
 * its zero-dependency policy and keep the hot path allocation-free.
 */
#ifndef ORIEL_WAYLAND_H
#define ORIEL_WAYLAND_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#include "oriel/session.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==== Connection ======================================================== */

typedef struct oriel_wl_conn oriel_wl_conn;

/* Connect to a compositor.  socket_name: NULL = $WAYLAND_DISPLAY or
 * "wayland-0".  Returns NULL on failure. */
oriel_wl_conn *oriel_wl_connect(const char *socket_name);
void oriel_wl_disconnect(oriel_wl_conn *c);

int  oriel_wl_fd(const oriel_wl_conn *c);   /* for poll() */

/* Dispatch pending messages until the roundtrip completes or would block.
 * Calls the globals handler for each new global.  Returns -1 on error. */
int oriel_wl_dispatch(oriel_wl_conn *c);

/* Block until all outgoing requests have been answered (wl_display.roundtrip
 * equivalent: sync callback with a NULL handler). */
int oriel_wl_roundtrip(oriel_wl_conn *c);

/* ==== Globals =========================================================== */

typedef struct oriel_wl_global {
    uint32_t    id;        /* wl_registry name */
    const char *iface;    /* interface name, e.g. "wl_output" (static) */
    uint32_t    version;   /* advertised version */
} oriel_wl_global;

/* Called for every global in the registry (during dispatch/roundtrip). */
typedef void (*oriel_wl_globals_cb)(const oriel_wl_global *g, void *ud);

void oriel_wl_set_globals_handler(oriel_wl_conn *c, oriel_wl_globals_cb cb, void *ud);

/* All globals discovered so far (array is owned by the connection). */
size_t oriel_wl_global_count(const oriel_wl_conn *c);
const oriel_wl_global *oriel_wl_global_at(const oriel_wl_conn *c, size_t i);

/* ==== Wire marshalling ================================================== */

/* An outgoing request buffer. */
typedef struct oriel_wl_request {
    oriel_wl_conn *conn;
    uint32_t       object;
    uint32_t       opcode;
    uint32_t       buf[64];   /* fixed small-request arena */
    size_t         len;       /* bytes appended so far (after header) */
    int            fds[8];
    size_t         nfds;
} oriel_wl_request;

/* Build a request: oriel_wl_req(c, obj, opcode) then append args:
 *   oriel_wl_put_int / oriel_wl_put_fixed / oriel_wl_put_string /
 *   oriel_wl_put_array / oriel_wl_put_new_id / oriel_wl_put_fd
 * then oriel_wl_send(req). */
oriel_wl_request *oriel_wl_req(oriel_wl_conn *c, uint32_t object, uint32_t opcode);
void oriel_wl_put_int(oriel_wl_request *r, int32_t v);
void oriel_wl_put_fixed(oriel_wl_request *r, double v);
void oriel_wl_put_string(oriel_wl_request *r, const char *s);
void oriel_wl_put_array(oriel_wl_request *r, const void *data, size_t len);
void oriel_wl_put_new_id(oriel_wl_request *r, uint32_t id);
/* Attach a file descriptor to the request (sent as SCM_RIGHTS). */
void oriel_wl_put_fd(oriel_wl_request *r, int fd);

/* Actually write the request (with any FDs) to the socket. */
int oriel_wl_send(oriel_wl_request *r);

/* New object ids (proxy-style, client side: allocation starts at
 * SERVER_ID_LIMIT and grows). */
uint32_t oriel_wl_new_id(oriel_wl_conn *c);

/* Fixed-point helpers (wl_fixed, 1/256 steps). */
static inline int32_t oriel_wl_double_to_fixed(double d)
{
    return (int32_t)(d * 256.0);
}

static inline double oriel_wl_fixed_to_double(int32_t f)
{
    return f / 256.0;
}

/* ==== Test hooks (internal, used by the test suite) ==================== */
/* NOT part of the stable API: they expose wire internals for testing. */
oriel_wl_conn *oriel_wl_test_connect_fd(int fd);
uint32_t       oriel_wl_test_new_id(uint32_t next);

/* ==== Session integration (client role) ================================= */

/* Connect a session to a Wayland compositor (fills outputs via wl_output,
 * registers the loop watch).  socket_name: NULL = $WAYLAND_DISPLAY. */
bool oriel_wl_session_connect(oriel_session *s, const char *socket_name);
void oriel_wl_session_disconnect(oriel_session *s);

#ifdef __cplusplus
}
#endif

#endif
