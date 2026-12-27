/* Oriel X11 backend — the primary, fully-featured backend.
 *
 * Talks to a normal X server through libX11 (the only hard dependency of
 * the whole library).  Extensions are loaded at runtime and optional:
 *
 *   RandR (>=1.2 monitors)  — outputs, modes, hotplugged monitors
 *   Xinerama (fallback)     — output geometry when RandR is absent
 *   MIT-SHM                 — fast software pixel upload path
 *   XRender                 — server-side compositing fallback
 *   GLX/OpenGL              — GPU rendering path
 *   XFIXES / XTest          — cursor control, input synthesis (optional)
 *   XKB                     — keyboard groups/indicators (via core)
 *
 * The backend implements the oriel_session model: it scans existing
 * windows (ICCCM/EWMH-aware reparenting or unobtrusive managing), tracks
 * focus, and translates every X event into normalized oriel_event's.
 *
 * WM authors use this backend exclusively through session.h: they never
 * touch Xlib themselves unless they want to (all Xlib internals stay
 * reachable through the escape hatches below).
 */
#ifndef ORIEL_X11_H
#define ORIEL_X11_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#include "oriel/session.h"
#include "oriel/event.h"
#include "oriel/render.h"
#include "oriel/list.h"

/* Forward-declare Xlib types to keep this header Xlib-free. */
typedef struct _XDisplay Display;
typedef unsigned long XID;
typedef unsigned long Atom;

#ifdef __cplusplus
extern "C" {
#endif

/* ==== Backend handle =================================================== */

typedef struct oriel_x11 oriel_x11;

/* Open the X11 backend.  display_name: NULL = $DISPLAY.  On failure returns
 * NULL and logs why (no $DISPLAY, connection refused, ...). */
oriel_x11 *oriel_x11_open(const char *display_name);
/* The single destructor.  Emits the backend's destroy signal while
 * everything is intact, detaches if attached, releases every X
 * selection/grab and sub-object, closes the Display, frees the
 * backend -- unless called inside a callback, where the free defers
 * to the graph's flush (§2.4) and a second close is a no-op.  Once a
 * close has returned outside a callback the pointer is dangling:
 * do not call anything on it again. */
void oriel_x11_close(oriel_x11 *x);
/* The backend's destroy signal (docs/API.md §2.5): fires at the START
 * of oriel_x11_close (and at the backend teardown a session destroy
 * performs) while the backend is fully intact. */
oriel_signal *oriel_x11_destroy_signal(oriel_x11 *x);

/* Bind the backend to a session created with ORIEL_BACKEND_X11 (or AUTO
 * resolved to X11).  Returns false if already bound or wrong backend. */
bool oriel_x11_attach(oriel_x11 *x, oriel_session *s);
/* Detach the backend from the session without closing the display. */
void oriel_x11_detach(oriel_x11 *x, oriel_session *s);

/* The Xlib connection (escape hatch for advanced WM authors). */
Display *oriel_x11_display(const oriel_x11 *x);

/* FD of the X socket (for custom loops; normally handled internally). */
int oriel_x11_fd(const oriel_x11 *x);

/* ==== Outputs =========================================================== */

/* Query outputs (RandR 1.2+ preferred, Xinerama fallback, single screen
 * last resort).  Called automatically on attach and on RRScreenChangeNotify. */
bool oriel_x11_query_outputs(oriel_x11 *x);

/* Output capabilities discovered at runtime. */
typedef struct oriel_x11_caps {
    bool randr;       /* RandR available (version >= 1.2 for monitors) */
    int  randr_major, randr_minor;
    bool xinerama;
    bool shm;         /* MIT-SHM fast path for software rendering */
    bool render;      /* XRender available */
    bool glx;         /* GLX available (GPU path) */
    bool xtest;       /* synthetic input available */
    bool xkb;
} oriel_x11_caps;

const oriel_x11_caps *oriel_x11_get_caps(const oriel_x11 *x);

/* ==== Windows =========================================================== */

/* Scan existing top-level windows (restart-friendly), manage the new ones. */
void oriel_x11_scan_windows(oriel_x11 *x, oriel_session *s);

/* EWMH atoms, pre-interned, for advanced users. */
typedef struct oriel_x11_atoms {
    Atom net_supported, net_active_window, net_client_list,
         net_wm_name, net_wm_icon, net_wm_state, net_wm_state_fullscreen,
         net_wm_state_above, net_wm_state_below, net_wm_state_urgent,
         net_wm_window_type, net_wm_window_type_dock, net_wm_window_type_bar,
         net_wm_window_type_dialog, net_wm_window_type_utility,
         net_wm_window_type_splash, net_wm_window_type_menu,
         net_wm_window_type_toolbar, net_wm_desktop, net_current_desktop,
         net_number_of_desktops, net_wm_pid, net_wm_icon_name,
         wm_protocols, wm_delete_window, wm_state, wm_take_focus,
         wm_change_state, net_supporting_wm_check, net_wm_allowed_actions,
         net_wm_action_fullscreen, net_wm_action_close, utf8_string,
         net_wm_visible_name, manager_atom,
         net_close_window, net_wm_moveresize, net_wm_state_sticky,
         net_wm_strut_partial, net_wm_strut,
         net_wm_state_demands_attention, net_wm_state_max_vert,
         net_wm_state_max_horz, wm_colormap_windows;
} oriel_x11_atoms;

const oriel_x11_atoms *oriel_x11_get_atoms(const oriel_x11 *x);

/* ==== WM operation helpers ============================================= */

/* Take ownership of the root's _NET_SUPPORTING_WM_CHECK (claims EWMH
 * compliance and the WM name). */
void oriel_x11_set_wm_name(oriel_x11 *x, const char *name);

/* Set the list of supported EWMH hints (call once after startup). */
void oriel_x11_set_supported(oriel_x11 *x);

/* ==== System tray (_NET_SYSTEM_TRAY, XEmbed) ============================ */

/* One embedded tray icon.  The icon window is reparented into the tray
 * host; geometry is what the dock app asked for (usually 16x16/24x24). */
#include "oriel/object.h"

typedef struct oriel_tray_icon {
    oriel_object obj;      /* §2.1 destroy signal base */
    unsigned long xid;     /* the dock app's icon window (XID) */
    uint32_t      id;       /* tray-assigned id (REQUEST_DOCK data) */
    int           w, h;     /* current icon size */
    oriel_list_link link;   /* internal list link (never touch) */
} oriel_tray_icon;

typedef struct oriel_x11_tray oriel_x11_tray;

/* Create a tray on this display/screen: acquires the
 * _NET_SYSTEM_TRAY_S<n> manager selection and announces it.  Returns
 * NULL when another tray already owns the selection.  Events for the
 * tray (dock requests, icon resizes, undocks) are consumed by
 * oriel_x11_tray_handle_event(), which oriel_x11's event loop calls
 * automatically for the tray created via oriel_x11_attach_tray(). */
oriel_x11_tray *oriel_x11_tray_new(oriel_x11 *x, oriel_session *s);
/* Destroy the tray; every icon's destroy signal fires (§2.1) and windows reparent to root. */
void oriel_x11_tray_destroy(oriel_x11_tray *t);
oriel_signal *oriel_x11_tray_destroy_signal(oriel_x11_tray *t);

/* Attach a tray to the backend's event loop: dock requests arriving as
 * root ClientMessages are processed automatically and surface as
 * ORIEL_EV_TRAY_ADD/_UPDATE/_REMOVE session events. */
bool oriel_x11_attach_tray(oriel_x11 *x, oriel_x11_tray *t);

/* Icon iteration (in dock order). */
/* §2.1: fired when this icon undocks or dies -- while intact. */
oriel_signal *oriel_tray_icon_destroy_signal(oriel_tray_icon *ic);

/* Icons currently docked, in dock order. */
size_t oriel_x11_tray_count(const oriel_x11_tray *t);
oriel_tray_icon *oriel_x11_tray_first(oriel_x11_tray *t);
oriel_tray_icon *oriel_x11_tray_next(oriel_x11_tray *t, oriel_tray_icon *ic);

/* The tray host window (icons are reparented into it).  A bar maps and
 * positions this single window; call oriel_x11_tray_place() with the
 * bar's tray-area geometry to lay the icons out left-to-right. */
unsigned long oriel_x11_tray_host(const oriel_x11_tray *t);
/* Lay the icons out left-to-right inside the given rectangle; call from the bar's draw. */
void oriel_x11_tray_place(oriel_x11_tray *t, int x, int y, int w, int h);

/* Manual event routing (only needed when NOT using oriel_x11_attach_tray):
 * feed an XEvent; returns true when the tray consumed it. */
bool oriel_x11_tray_handle_event(oriel_x11_tray *t, void *xevent);

/* ==== Drag-and-drop (XDND, version 5) ================================== */

/* Maximum number of MIME types a source drag offers. */
#define ORIEL_X11_DND_MAX_TYPES 8

typedef struct oriel_x11_dnd oriel_x11_dnd;

/* TARGET role — accept drops on a DE-owned window.
 * oriel_x11_dnd_target_enable() sets XdndAware; from then on drags
 * over that window surface as ORIEL_EV_DND_ENTER / _POSITION / _LEAVE
 * / _DROP session events.  Answer a POSITION with oriel_x11_dnd_reply;
 * after DROP fetch data with oriel_x11_dnd_request() — the bytes
 * arrive as ORIEL_EV_DND_DATA and XdndFinished is sent automatically
 * — or reject instantly with oriel_x11_dnd_finish(). */
bool oriel_x11_dnd_target_enable(oriel_x11 *x, XID window);
/* Stop acting as an XDND target (decline further positions). */
void oriel_x11_dnd_target_disable(oriel_x11 *x, XID window);
/* The DE's answer to a DND position: accept or refuse, and the action it will perform. */
void oriel_x11_dnd_reply(oriel_x11 *x, bool accept, oriel_dnd_action action);
/* Fetch the dragged data (arrives later as ORIEL_EV_DND_DATA). */
bool oriel_x11_dnd_request(oriel_x11 *x, const char *type);
/* Complete a target-side drop: send XdndFinished and end the transaction. */
void oriel_x11_dnd_finish(oriel_x11 *x, bool accepted,
                          oriel_dnd_action performed);

/* SOURCE role — start a drag from a DE-owned window.  'data' is copied
 * and served to whoever converts the XdndSelection (as every offered
 * type; one blob, multiple MIME names).  Feed pointer motion while the
 * drag runs (the WM loop does this when oriel_x11_dnd_source_active()
 * is true); button release delivers the drop (or the leave).  The
 * target's XdndStatus/XdndFinished replies surface as
 * ORIEL_EV_DND_STATUS / ORIEL_EV_DND_FINISHED. */
bool oriel_x11_dnd_begin(oriel_x11 *x, const char *type,
                         const void *data, size_t len);
/* Begin an XDND source drag offering several targets at once. */
bool oriel_x11_dnd_begin_multi(oriel_x11 *x, const char *const *types,
                               size_t ntypes, const void *data, size_t len);
/* True while an Oriel-side XDND source drag runs. */
bool oriel_x11_dnd_source_active(const oriel_x11 *x);
/* Report the pointer position to the target during a source drag. */
void oriel_x11_dnd_source_motion(oriel_x11 *x, int root_x, int root_y);
/* End a source drag at pointer release (sends the drop or leaves politely). */
bool oriel_x11_dnd_source_release(oriel_x11 *x);
/* Abort a source-side drag (the target never answered). */
void oriel_x11_dnd_source_abort(oriel_x11 *x);

/* Manual event routing (only needed when the DND context is NOT
 * attached to a backend; oriel_x11 routes automatically). */
bool oriel_x11_dnd_handle_event(oriel_x11_dnd *d, void *xevent);

/* ==== Clipboard manager (ICCCM 2.6.3) ================================== */

typedef struct oriel_x11_clip oriel_x11_clip;

/* Create the clipboard manager: takes the CLIPBOARD_MANAGER selection
 * (fails when another one runs).  Events are consumed automatically
 * when created against a backend (oriel_x11_clip_new + attach below),
 * otherwise route through oriel_x11_clip_handle_event().  When a
 * client exiting with CLIPBOARD ownership asks for a SAVE_TARGETS
 * conversion, the manager adopts the data and re-serves it to pasters
 * until a new owner appears. */
oriel_x11_clip *oriel_x11_clip_new(oriel_x11 *x, oriel_session *s);
/* Destroy the clipboard manager; its selections are released. */
void oriel_x11_clip_destroy(oriel_x11_clip *c);

/* Attach to the backend's event loop (automatic event routing). */
bool oriel_x11_attach_clip(oriel_x11 *x, oriel_x11_clip *c);

/* Do we currently own CLIPBOARD (data adopted)? */
bool oriel_x11_clip_is_owning(const oriel_x11_clip *c);
/* Number of adopted targets. */
size_t oriel_x11_clip_count(const oriel_x11_clip *c);

/* Manual event routing (only needed when NOT attached to a backend). */
bool oriel_x11_clip_handle_event(oriel_x11_clip *c, void *xevent);

/* Select SubstructureRedirect on the root so new windows appear.  Only one
 * WM can own this; failure means another WM is running. */
bool oriel_x11_redirect_root(oriel_x11 *x);

/* ICCCM 4.3 manager selection: take WM_S<screen> ownership on an
 * internal window and broadcast the MANAGER ClientMessage on the
 * root (pagers, trays and replacing WMs find us through it).  Safe
 * to call once after a successful redirect_root; taking it while
 * another WM owns it FORCES a takeover (that WM receives
 * SelectionClear and should release the root redirect). */
bool oriel_x11_take_wm_selection(oriel_x11 *x);
/* Does a WM own WM_S<screen> right now (ours or another's)? */
bool oriel_x11_wm_selection_held(oriel_x11 *x);
/* --replace: if another WM owns the root, take WM_S<screen> from it
 * (it sees SelectionClear and should let go) and wait, bounded, for
 * the root redirect to become available; then redirect_root
 * succeeds.  Returns false (and changes nothing) if no WM holds the
 * selection or it never lets go within ~5s. */
bool oriel_x11_replace_wm(oriel_x11 *x);

/* Focus helpers. */
void oriel_x11_focus_window(oriel_x11 *x, XID window);
/* Drop the input focus entirely (no window focused). */
void oriel_x11_focus_none(oriel_x11 *x);
/* The window the X server considers active (0 = none). */
XID  oriel_x11_active_window(oriel_x11 *x);

/* Keyboard: translate the current XKB state to ORIEL_MOD_* masks. */
uint32_t oriel_x11_get_modifiers(oriel_x11 *x);
/* Pointer: current root position (false when the pointer is on another
 * screen or the query fails). */
bool oriel_x11_get_pointer(oriel_x11 *x, int *x_out, int *y_out);
/* Grab key for a combo (mods<<16|keysym or code): returns false if the grab
 * fails (e.g. already grabbed).  Ungrab everything with oriel_x11_ungrab_keys. */
bool oriel_x11_grab_key(oriel_x11 *x, uint32_t mods, uint32_t keysym);
/* Remove every key grab made through the backend. */
void oriel_x11_ungrab_keys(oriel_x11 *x);

/* Grab a mouse combo on the root (WM-wide mouse bindings, lock-mask
 * combinations included).  ORIEL_BTN_* + ORIEL_MOD_*. */
bool oriel_x11_grab_button(oriel_x11 *x, uint32_t button, uint32_t mods);

/* Per-window key rebinding (v0.2.1): grab a key combo on ONE managed
 * window — the binding is active while that window is focused, and is
 * released automatically when the window is unmanaged. */
bool oriel_x11_grab_key_on(oriel_x11 *x, XID window, uint32_t mods, uint32_t keysym);
/* Remove the key grabs bound to one window. */
void oriel_x11_ungrab_keys_on(oriel_x11 *x, XID window);

/* Pointer: warp to (x,y), or move the cursor inside a window. */
void oriel_x11_warp_pointer(oriel_x11 *x, int px, int py);
/* Move the pointer to the window's center. */
void oriel_x11_warp_to_window_center(oriel_x11 *x, XID window, int w, int h);

/* Software rendering support: draw an oriel_pixel_buffer into a X window
 * (via SHM when available, plain PutImage otherwise).  gc may be NULL. */
bool oriel_x11_draw_buffer(oriel_x11 *x, XID window, void *gc,
                           const oriel_pixel_buffer *b,
                           int dst_x, int dst_y);

/* EWMH desktop properties (number of workspaces, current one). */
void oriel_x11_set_desktop_props(oriel_x11 *x, int n, int current);

/* ==== Screen capture (v0.5) ============================================= */

/* Capture a region of any drawable (usually the root) into a pixbuf
 * (BGRA byte order, alpha 0xFF).  Banded XGetImage with mask-driven
 * conversion — works on any 24/32-bit TrueColor server, including
 * Xvfb and Xephyr.  Caller owns the pixbuf. */
oriel_pixel_buffer *oriel_x11_capture(oriel_x11 *x, XID drawable,
                                      int sx, int sy, int w, int h);
/* The whole root of the backend's screen. */
oriel_pixel_buffer *oriel_x11_capture_screen(oriel_x11 *x);
/* A window's extents; with_frame adds its border. */
oriel_pixel_buffer *oriel_x11_capture_window(oriel_x11 *x, XID window,
                                             bool with_frame);

/* ==== Per-output gamma & color temperature (RandR, runtime) ============= */

/* Server ramp size of the CRTC driving 'output_id' (0 = RandR absent
 * or the output has no CRTC). */
int oriel_x11_output_gamma_size(const oriel_x11 *x, uint32_t output_id);
/* Read/write the ramps as caller-sized uint16_t arrays — Oriel
 * resamples to/from the server's own ramp length, so a DE can always
 * use its preferred n (e.g. 256). */
bool oriel_x11_output_get_gamma(const oriel_x11 *x, uint32_t output_id,
                                uint16_t *red, uint16_t *green,
                                uint16_t *blue, int n);
/* Set the gamma ramp for one output (size must match the server's ramp). */
bool oriel_x11_output_set_gamma(const oriel_x11 *x, uint32_t output_id,
                                const uint16_t *red, const uint16_t *green,
                                const uint16_t *blue, int n);

/* Build a temperature ramp (1000..10000 K; 6500 = neutral) with a
 * brightness scale (0..1).  Backend-neutral helper (src/backend/x11/
 * capture.c) — fill then hand to oriel_x11_output_set_gamma. */
void oriel_gamma_temperature(uint16_t *red, uint16_t *green,
                             uint16_t *blue, int n, int temp_k,
                             float brightness);

/* ==== ICC profile (root property convention) ============================ */

/* Read the _ICC_PROFILE blob (returns its size; copies min(size,cap)
 * bytes into buf when given).  Write replaces the blob and bumps the
 * _ICC_PROFILE_IN_X_VERSION marker so watchers see the change.  Oriel
 * stores/moves the profile; parsing it is DE business (no lcms2). */
size_t oriel_x11_icc_get(const oriel_x11 *x, uint8_t *buf, size_t cap);
/* Publish an ICC monitor profile (_ICC_PROFILE on the root window). */
bool  oriel_x11_icc_set(const oriel_x11 *x, const uint8_t *buf, size_t len);

/* ==== Cursors & idle (Xcursor / XScreenSaver, runtime-loaded) ============ */

/* Load a themed cursor ("left_ptr", "move", "bottom_right_corner", ...).
 * Returns 0 when libXcursor is absent or the name is unknown.  The
 * returned XID is a server cursor (use XDefineCursor / XFreeCursor). */
XID oriel_x11_load_cursor(oriel_x11 *x, const char *name);

/* Arm XScreenSaver idle notifications on the root; returns the event
 * base (0 = unavailable).  Idle transitions arrive as
 * ORIEL_EV_SCREENSAVER (u.state.flags: 1 = idle). */
int  oriel_x11_watch_idle(oriel_x11 *x);
/* Current idle time in ms (0 when the extension is absent). */
uint32_t oriel_x11_idle_ms(oriel_x11 *x);

/* ==== Keyboard helpers ==================================================== */

/* Keysym <-> config-file names ("Return", "q", "0xffe9").  Core Xlib
 * symbol tables; no keymap library involved.  Unnamed keysyms
 * (control codes, unassigned ranges) print as 0xNN, which parses
 * back to the same keysym. */
const char *oriel_x11_keysym_to_string(uint32_t keysym, char *buf, size_t len);
/* Name to keysym ('Return', 'a', 'XF86AudioMute', ...). */
uint32_t oriel_x11_string_to_keysym(const char *name);

/* XKB indicator bits (bit 0 caps, bit 1 num; core protocol). */
uint32_t oriel_x11_indicator_state(oriel_x11 *x);

/* ==== Interactive move/resize =========================================== */

/* Begin an interactive drag on a managed window (mod+click style).
 * resize=false moves; true resizes from the nearest corner.  The
 * backend grabs the pointer, shows a live outline, and applies the
 * final geometry on release (floating the window).  Deltas feed the
 * backend-neutral engine (oriel/drag.h). */
bool oriel_x11_begin_drag(oriel_x11 *x, XID window, bool resize,
                          int root_x, int root_y);
/* Abort an interactive drag (button released outside a drag zone). */
void oriel_x11_cancel_drag(oriel_x11 *x);
/* True while an interactive drag runs. */
bool oriel_x11_drag_active(const oriel_x11 *x);

/* Opt-in reparenting decorations (§3.1: the toggle is per-backend). */
void oriel_x11_decorate_enable(oriel_x11 *x, bool on);
/* True when server-side decorations are enabled for new windows. */
bool oriel_x11_decorations_on(const oriel_x11 *x);
/* Drag plumbing used by the backend's event loop (internal). */
bool oriel_x11_drag_motion(oriel_x11 *x, int root_x, int root_y);
/* Let the backend finish the drag at button release. */
bool oriel_x11_drag_release(oriel_x11 *x);

/* ==== GPU (GLX) context ================================================= */

/* Create a GLX context bound to 'window' (an XID on this display) and
 * set up Oriel's 2D pixel-space projection.  Returns false when
 * libGL/GLX is unavailable at runtime — callers then use the software
 * path.  Pair with oriel_x11_gpu_finish() at shutdown. */
bool oriel_x11_gpu_init(oriel_x11 *x, XID window, int width, int height);
/* Finish the backend's GPU (§9): idempotent. */
void oriel_x11_gpu_finish(oriel_x11 *x);
/* The backend's GL object (§3.1): NULL before oriel_x11_gpu_init. */
oriel_gpu *oriel_x11_gpu(oriel_x11 *x);

/* ==== Text rendering (Xft, runtime-loaded) ============================= */

/* Opaque font handle; open by Xft pattern ("sans-10", "monospace:bold-12"). */
typedef struct oriel_x11_font oriel_x11_font;

/* Open an Xft font by pattern (NULL on failure). */
bool oriel_x11_font_init(void);
oriel_x11_font *oriel_x11_font_open(oriel_x11 *x, const char *pattern);
/* Close a font opened with oriel_x11_font_open. */
void oriel_x11_font_close(oriel_x11 *x, oriel_x11_font *f);
/* Draw UTF-8 text at baseline (px,py); color 0xRRGGBBAA. */
bool oriel_x11_font_draw(oriel_x11 *x, oriel_x11_font *f, XID drawable,
                         const char *utf8, int px, int py, uint32_t color);
/* Measured advance width of a string in this font. */
int  oriel_x11_font_width(oriel_x11 *x, oriel_x11_font *f, const char *utf8);

/* Internal-looking utility used by session integration: process all
 * currently-queued X events into the session.  Called by the loop. */
void oriel_x11_process_events(oriel_x11 *x);

#ifdef __cplusplus
}
#endif

#endif
