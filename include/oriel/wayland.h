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

#include "oriel/render.h"   /* oriel_pixel_buffer for wl_shm interop */

#include "oriel/session.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==== Connection ======================================================== */

typedef struct oriel_wl_conn oriel_wl_conn;

/* Connect to a compositor.  socket_name: NULL = $WAYLAND_DISPLAY or
 * "wayland-0".  Returns NULL on failure. */
oriel_wl_conn *oriel_wl_connect(const char *socket_name);
/* Close the connection; round-trip pending events first. */
void oriel_wl_disconnect(oriel_wl_conn *c);
oriel_signal *oriel_wl_destroy_signal(oriel_wl_conn *c);

/* Wrap an already-connected libwayland display (takes ownership of
 * 'display': oriel_wl_disconnect closes it).  Advanced use: sockets
 * obtained by the caller, tests, nested setups. */
oriel_wl_conn *oriel_wl_connect_fd(void *display);

/* The connection's fd for poll() loops. */
int  oriel_wl_fd(const oriel_wl_conn *c);   /* for poll() */

/* Dispatch events: reads the socket and calls handlers (globals handler
 * included).  Blocks until an event batch arrives; use the _pending
 * variant for non-blocking pumps.  -1 on error. */
int oriel_wl_dispatch(oriel_wl_conn *c);

/* Dispatch only what is already buffered (non-blocking). */
int oriel_wl_dispatch_pending(oriel_wl_conn *c);
/* Push queued requests to the compositor now (see oriel_wl_dispatch). */
int oriel_wl_flush(oriel_wl_conn *c);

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

/* Callback for every global the compositor advertises (scan before binding). */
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
/* Callback for wl_output mode changes (size, refresh). */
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
/* Detach the toolkit session from a connection (the counterpart of
 * attaching one with oriel_wl_conn_set_session). */
void oriel_wl_session_disconnect(oriel_session *s);

/* ==== v0.3: Wayland client toolkit ====================================== */

/* A wl_shm-backed pixel buffer that the software renderer writes into
 * directly.  One growable memfd pool serves many buffers; wl_shm damages
 * only the dirty rows (bounding-box granularity). */
typedef struct oriel_wl_shm_buffer oriel_wl_shm_buffer;

oriel_wl_shm_buffer *oriel_wl_shm_buffer_new(oriel_wl_conn *c, int w, int h);
/* The pixbuf to draw with (software renderer writes here).  Owned. */
oriel_pixel_buffer *oriel_wl_shm_pixbuf(oriel_wl_shm_buffer *b);
/* Attach + commit the buffer to a wl_surface, sending only the dirty
 * region as wl_surface.damage.  Returns false when the buffer is not
 * attached to a live surface. */
bool oriel_wl_shm_commit(oriel_wl_shm_buffer *b, void *wl_surface);
/* Free a shared-memory buffer (uncommitted damage is dropped). */
void oriel_wl_shm_buffer_destroy(oriel_wl_shm_buffer *b);

/* Frame callbacks (v0.3): a "safe to draw" signal before commit. */
typedef void (*oriel_wl_frame_cb)(void *ud);
/* Ask the compositor for a frame callback; fires the window's frame handler. */
bool oriel_wl_request_frame(void *wl_surface, oriel_wl_frame_cb cb, void *ud);

/* Opaque-region hint: tells the compositor this region has no alpha,
 * a scanout-friendly optimization for bars/panels. */
void oriel_wl_surface_set_opaque(void *wl_surface, int w, int h);

/* ==== v0.5: screen capture (wlr-screencopy client) ====================== */

/* True when the compositor offers zwlr_screencopy_manager_v1. */
bool oriel_wl_capture_supported(oriel_wl_conn *c);

/* One capture (whole output, or an x/y/w/h region of it).  Begin
 * negotiates the format with the compositor; finish does the copy.
 * Destroy frees everything; the pixbuf finish() returned is an
 * independent copy and stays valid. */
typedef struct oriel_wl_capture oriel_wl_capture;

oriel_wl_capture *oriel_wl_capture_begin(oriel_wl_conn *c, int x, int y,
                                         int w, int h);
/* Negotiated geometry/stride (valid after begin). */
void oriel_wl_capture_size(const oriel_wl_capture *c, int *w, int *h);
/* Row stride of the captured buffer, in bytes. */
int  oriel_wl_capture_stride(const oriel_wl_capture *c);
/* Copy the frame; waits up to timeout_ms for the compositor.  Returns
 * the pixbuf (BGRA byte order, Y-invert corrected) or NULL. */
oriel_pixel_buffer *oriel_wl_capture_finish(oriel_wl_capture *c,
                                            int timeout_ms);
/* Free a screencopy capture and its buffer. */
void oriel_wl_capture_destroy(oriel_wl_capture *c);

/* A client toplevel/popup window through xdg-shell, or a panel/overlay
 * through wlr-layer-shell, with the same event model as X11 surfaces. */
typedef struct oriel_wl_window oriel_wl_window;

/* Roles for oriel_wl_window. */
enum {
    ORIEL_WL_ROLE_TOPLEVEL,   /* xdg_toplevel: a normal app window */
    ORIEL_WL_ROLE_POPUP,      /* xdg_popup: menus, tooltips        */
    ORIEL_WL_ROLE_LAYER,      /* wlr-layer-shell: bars, overlays    */
};

/* Layer enum (matches zwlr_layer_shell). */
enum {
    ORIEL_WL_LAYER_BACKGROUND = 0,
    ORIEL_WL_LAYER_BOTTOM    = 1,
    ORIEL_WL_LAYER_TOP       = 2,
    ORIEL_WL_LAYER_OVERLAY   = 3,
};

/* Anchors (bitmask, matches zwlr layer edges). */
enum {
    ORIEL_WL_ANCHOR_TOP    = 1,
    ORIEL_WL_ANCHOR_BOTTOM = 2,
    ORIEL_WL_ANCHOR_LEFT   = 4,
    ORIEL_WL_ANCHOR_RIGHT  = 8,
};

/* Window creation parameters (zero/NULL defaults: toplevel, no output,
 * first global output). */
typedef struct oriel_wl_window_info {
    int      role;          /* ORIEL_WL_ROLE_*                    */
    int      width, height; /* initial size (layer: 0 = fill)     */
    const char *title;      /* toplevel title                     */
    const char *app_id;     /* toplevel app-id                    */
    void     *wl_output;    /* layer/toplevel output (NULL: any)  */
    int      layer;         /* ORIEL_WL_LAYER_* (layer role)      */
    int      anchor;        /* ORIEL_WL_ANCHOR_* bitmask          */
    int      exclusive_zone;/* layer: -1 = reserve for bar        */
    bool     keyboard_interactive;  /* layer: want keyboard       */
} oriel_wl_window_info;

/* Create a window on the connection.  Events arrive through the
 * connection's session dispatch (ORIEL_EV_SURFACE_GEOM for configure,
 * ORIEL_EV_KEY / ORIEL_EV_POINTER_* for input, ORIEL_EV_SURFACE_STATE
 * for toplevel close). */
oriel_wl_window *oriel_wl_window_new(oriel_wl_conn *c,
                                     const oriel_wl_window_info *info);
/* Destroy the window and its role objects (§2.1 destroy signals fire). */
void oriel_wl_window_destroy(oriel_wl_window *w);

/* The wl_surface to attach oriel_wl_shm_buffer to. */
void *oriel_wl_window_surface(oriel_wl_window *w);
/* Current configured size (0 = compositor decides). */
void oriel_wl_window_get_size(const oriel_wl_window *w, int *width, int *height);
/* Ack a configure (call once after size query when ORIEL_EV_SURFACE_GEOM
 * fires; commits without ack after configure are protocol errors). */
void oriel_wl_window_ack_configure(oriel_wl_window *w);
/* Title/app-id for toplevels. */
void oriel_wl_window_set_title(oriel_wl_window *w, const char *title);
/* Set the app-id the compositor sees (xdg_toplevel.set_app_id). */
void oriel_wl_window_set_app_id(oriel_wl_window *w, const char *app_id);

/* wl_seat client input: bind the seat and turn pointer/key/touch events
 * into ORIEL_EV_* on the connection's session.  Multi-seat: binds the
 * first seat (v0.3 scope). */
bool oriel_wl_bind_seat(oriel_wl_conn *c);

/* Route the client toolkit's events (configure, close, input) into a
 * session's handler chain.  Call before creating windows. */
void oriel_wl_conn_set_session(oriel_wl_conn *c, oriel_session *s);

/* Evdev keycode -> X keysym, no libxkbcommon (US layout + common
 * modifiers-aware cases; v0.3 "from-scratch keymap table"). */
uint32_t oriel_wl_keycode_to_keysym(uint32_t evdev_code, bool shift);

/* ---- internals shared between wayland/ sources ------------------------ */
/* The registry wrapper needs to hand bound globals to window.c; advanced
 * users go through the public oriel_wl_bind. */
void *oriel_wl_bind_versioned(oriel_wl_conn *c, const char *iface,
                              uint32_t version);

#ifdef __cplusplus
}
#endif

#endif
