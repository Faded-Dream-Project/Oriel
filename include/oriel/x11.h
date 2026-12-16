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
void oriel_x11_close(oriel_x11 *x);

/* Bind the backend to a session created with ORIEL_BACKEND_X11 (or AUTO
 * resolved to X11).  Returns false if already bound or wrong backend. */
bool oriel_x11_attach(oriel_x11 *x, oriel_session *s);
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
         net_wm_visible_name, manager_atom;
} oriel_x11_atoms;

const oriel_x11_atoms *oriel_x11_get_atoms(const oriel_x11 *x);

/* ==== WM operation helpers ============================================= */

/* Take ownership of the root's _NET_SUPPORTING_WM_CHECK (claims EWMH
 * compliance and the WM name). */
void oriel_x11_set_wm_name(oriel_x11 *x, const char *name);

/* Set the list of supported EWMH hints (call once after startup). */
void oriel_x11_set_supported(oriel_x11 *x);

/* Select SubstructureRedirect on the root so new windows appear.  Only one
 * WM can own this; failure means another WM is running. */
bool oriel_x11_redirect_root(oriel_x11 *x);

/* Focus helpers. */
void oriel_x11_focus_window(oriel_x11 *x, XID window);
void oriel_x11_focus_none(oriel_x11 *x);
XID  oriel_x11_active_window(oriel_x11 *x);

/* Keyboard: translate the current XKB state to ORIEL_MOD_* masks. */
uint32_t oriel_x11_get_modifiers(oriel_x11 *x);
/* Grab key for a combo (mods<<16|keysym or code): returns false if the grab
 * fails (e.g. already grabbed).  Ungrab everything with oriel_x11_ungrab_keys. */
bool oriel_x11_grab_key(oriel_x11 *x, uint32_t mods, uint32_t keysym);
void oriel_x11_ungrab_keys(oriel_x11 *x);

/* Pointer: warp to (x,y), or move the cursor inside a window. */
void oriel_x11_warp_pointer(oriel_x11 *x, int px, int py);
void oriel_x11_warp_to_window_center(oriel_x11 *x, XID window, int w, int h);

/* Software rendering support: draw an oriel_pixel_buffer into a X window
 * (via SHM when available, plain PutImage otherwise).  gc may be NULL. */
bool oriel_x11_draw_buffer(oriel_x11 *x, XID window, void *gc,
                           const oriel_pixel_buffer *b,
                           int dst_x, int dst_y);

/* EWMH desktop properties (number of workspaces, current one). */
void oriel_x11_set_desktop_props(oriel_x11 *x, int n, int current);

/* ==== GPU (GLX) context ================================================= */

/* Create a GLX context bound to 'window' (an XID on this display) and
 * set up Oriel's 2D pixel-space projection.  Returns false when
 * libGL/GLX is unavailable at runtime — callers then use the software
 * path.  Pair with oriel_x11_gpu_finish() at shutdown. */
bool oriel_x11_gpu_init(oriel_x11 *x, XID window, int width, int height);
void oriel_x11_gpu_finish(void);

/* ==== Text rendering (Xft, runtime-loaded) ============================= */

/* Opaque font handle; open by Xft pattern ("sans-10", "monospace:bold-12"). */
typedef struct oriel_x11_font oriel_x11_font;

bool oriel_x11_font_init(void);
oriel_x11_font *oriel_x11_font_open(oriel_x11 *x, const char *pattern);
void oriel_x11_font_close(oriel_x11 *x, oriel_x11_font *f);
/* Draw UTF-8 text at baseline (px,py); color 0xRRGGBBAA. */
bool oriel_x11_font_draw(oriel_x11 *x, oriel_x11_font *f, XID drawable,
                         const char *utf8, int px, int py, uint32_t color);
int  oriel_x11_font_width(oriel_x11 *x, oriel_x11_font *f, const char *utf8);

/* Internal-looking utility used by session integration: process all
 * currently-queued X events into the session.  Called by the loop. */
void oriel_x11_process_events(oriel_x11 *x);

#ifdef __cplusplus
}
#endif

#endif
