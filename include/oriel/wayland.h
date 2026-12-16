/* Oriel Wayland support — built on libwayland-client.
 *
 * Wayland is the *second* citizen in Oriel (X11-first by design), but the
 * client side uses the standard, known-good libwayland-client library
 * rather than a hand-rolled wire implementation.  Oriel's job here is the
 * same as everywhere else: wrap the plumbing so a DE/WM author writes
 * policy, not protocol.
 *
 * This layer provides:
 *
 *   1. A connection wrapper: connect to $WAYLAND_DISPLAY, registry
 *      discovery with globals handed to a simple callback, roundtrip.
 *   2. The session glue: wl_output geometry/mode -> oriel_output entries,
 *      loop integration through the shared oriel event loop.
 *
 * Compositor-side Wayland (Oriel as a server) is roadmap material and
 * would use libwayland-server the same way.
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

/* Wrap an already-connected libwayland display (takes ownership of
 * 'display': oriel_wl_disconnect closes it).  Advanced use: sockets
 * obtained by the caller, tests, nested setups. */
oriel_wl_conn *oriel_wl_connect_fd(void *display);

int  oriel_wl_fd(const oriel_wl_conn *c);   /* for poll() */

/* Dispatch pending events (non-blocking): calls the globals handler for
 * each new global.  Returns -1 on error, else the number of events. */
int oriel_wl_dispatch(oriel_wl_conn *c);

/* Block until all outgoing requests have been answered
 * (wl_display_roundtrip equivalent). */
int oriel_wl_roundtrip(oriel_wl_conn *c);

/* ==== Globals =========================================================== */

typedef struct oriel_wl_global {
    uint32_t    id;        /* wl_registry name */
    const char *iface;     /* interface name, e.g. "wl_output" (owned) */
    uint32_t    version;   /* advertised version */
} oriel_wl_global;

/* Called for every global in the registry (during dispatch/roundtrip). */
typedef void (*oriel_wl_globals_cb)(const oriel_wl_global *g, void *ud);

void oriel_wl_set_globals_handler(oriel_wl_conn *c, oriel_wl_globals_cb cb, void *ud);

/* All globals discovered so far (list owned by the connection). */
size_t oriel_wl_global_count(const oriel_wl_conn *c);
const oriel_wl_global *oriel_wl_global_at(const oriel_wl_conn *c, size_t i);

/* ==== Bind & events ===================================================== */

/* Bind a registry global to a new proxy; returns the wl_proxy* as void*.
 * The connection keeps ownership.  Only wl_output is meaningful today
 * (session output discovery); more interfaces arrive per the roadmap. */
void *oriel_wl_bind(oriel_wl_conn *c, const oriel_wl_global *g);

/* Output events, normalized: delivered for every wl_output the session
 * glue binds. */
typedef void (*oriel_wl_output_mode_cb)(oriel_wl_conn *c, void *wl_output,
                                       int32_t width, int32_t height,
                                       int32_t refresh, void *ud);
void oriel_wl_set_output_mode_handler(oriel_wl_conn *c,
                                      oriel_wl_output_mode_cb cb, void *ud);

/* ==== Fixed-point helpers (wl_fixed, 1/256 steps) ======================== */

static inline int32_t oriel_wl_double_to_fixed(double d)
{
    return (int32_t)(d * 256.0);
}

static inline double oriel_wl_fixed_to_double(int32_t f)
{
    return f / 256.0;
}

/* ==== Session integration (client role) ================================= */

/* Connect a session to a Wayland compositor (fills outputs via wl_output,
 * registers the loop watch).  socket_name: NULL = $WAYLAND_DISPLAY. */
bool oriel_wl_session_connect(oriel_session *s, const char *socket_name);
void oriel_wl_session_disconnect(oriel_session *s);

#ifdef __cplusplus
}
#endif

#endif
