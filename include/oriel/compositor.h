/* Oriel Wayland compositor API — v0.4
 *
 * Oriel as a compositor library: the same session model, running as a
 * Wayland server.  A DE/WM author calls oriel_comp_new() instead of
 * oriel_x11_open() and gets the identical oriel_session graph: outputs,
 * surfaces, workspaces, layouts, events.  The wire protocol is
 * libwayland-server (the known-good implementation); Oriel hand-writes
 * only what has no good library (surface/xdg state machines, input
 * routing, composition, keymap serving).
 *
 * Rendering is software-first: client buffers are wl_shm mappings, the
 * compositor copies through the software renderer into the output
 * pixbuf, then blits via the active output backend.  A GPU path can be
 * plugged in at the compositor-output boundary (v0.5 keeps it optional).
 */
#ifndef ORIEL_COMPOSITOR_H
#define ORIEL_COMPOSITOR_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#include "oriel/session.h"
#include "oriel/event.h"
#include "oriel/render.h"
#include "oriel/wayland.h"   /* client toolkit: nested mode + input ctx */

#ifdef __cplusplus
extern "C" {
#endif

typedef struct oriel_comp oriel_comp;

/* ------------------------------------------------------------------ */
/* Lifecycle                                                            */
/* ------------------------------------------------------------------ */

typedef enum {
    /* Own socket + own output backends (headless software output,
     * nested Wayland window, or a raw framebuffer later). */
    ORIEL_COMP_MODE_HEADLESS = 0,
    /* Render into a window of a host Wayland compositor, using the
     * v0.3 client toolkit; host input feeds the compositor's seat. */
    ORIEL_COMP_MODE_NESTED,
} oriel_comp_mode;

/* Compositor configuration. */
typedef struct oriel_comp_config {
    oriel_comp_mode mode;
    /* Socket name to create (headless).  NULL = "oriel-<pid>" */
    const char *socket_name;
    /* Host socket to nest under (nested).  NULL = $WAYLAND_DISPLAY */
    const char *host_socket;
    /* Output size for headless mode (default 1280x720 @60). */
    int32_t     width, height;
    int32_t     refresh_hz;
    /* Workspace count handed to the session (default 9, like orion). */
    int         nworkspaces;
    /* Keymap: path to an xkb keymap file (xkbcommon "keymap" format,
     * as dumped by xkbcomp).  NULL = built-in US fallback keymap. */
    const char *keymap_path;
} oriel_comp_config;

/* Start the compositor.  Returns NULL on failure.  The compositor owns
 * an oriel_session (see oriel_comp_session()) with the outputs already
 * registered and ORIEL_EV_OUTPUT_ADD dispatched. */
oriel_comp *oriel_comp_new(const oriel_comp_config *cfg);

/* Stop and free everything (also destroys the session). */
void oriel_comp_destroy(oriel_comp *c);
/* Phase 1 (§2.5): fires at the start of oriel_comp_destroy, while the
 * compositor is intact. */
oriel_signal *oriel_comp_destroy_signal(oriel_comp *c);

/* The session this compositor drives (never NULL while alive). */
oriel_session *oriel_comp_session(oriel_comp *c);

/* The loop to run (add your own watches/timers before run()). */
oriel_loop *oriel_comp_loop(oriel_comp *c);

/* Socket name clients connect to (for launching clients). */
const char *oriel_comp_socket(oriel_comp *c);

/* ------------------------------------------------------------------ */
/* Input                                                                */
/* ------------------------------------------------------------------ */

/* Feed a pointer motion (compositor-global coords) into the seat. */
void oriel_comp_pointer_motion(oriel_comp *c, int32_t x, int32_t y);

/* Feed a pointer button.  button = evdev button code (BTN_LEFT etc). */
void oriel_comp_pointer_button(oriel_comp *c, uint32_t button, bool down);

/* Feed an axis/scroll event. */
void oriel_comp_pointer_axis(oriel_comp *c, int32_t dx, int32_t dy);

/* Feed a key event.  keycode = evdev code; Oriel translates through the
 * served keymap.  The compositor ALSO routes the X11-shaped event into
 * the session so WM policy sees keys before clients. */
void oriel_comp_key(oriel_comp *c, uint32_t evdev_keycode, bool down);

/* Feed a touch event. */
void oriel_comp_touch(oriel_comp *c, int32_t id, int32_t x, int32_t y, bool down);
/* Continue an active touch: wl_touch.motion with surface-LOCAL coords. */
void oriel_comp_touch_motion(oriel_comp *c, int32_t id, int32_t x, int32_t y);

/* Current compositor-wide pointer position. */
void oriel_comp_pointer_pos(oriel_comp *c, int32_t *x, int32_t *y);

/* ---- Input devices ----------------------------------------------------- */

/* Open real input devices for the compositor (headless seats get their
 * events from the embedder instead — nested mode does this).
 * Preference order: libinput (runtime-dlopen'd, never a hard link),
 * then raw evdev (/dev/input/event*, from-scratch decoder).  Returns
 * the number of watched devices, or -1 on error.  0 is valid (no
 * devices found; feed events manually). */
int  oriel_comp_inputdev_open(oriel_comp *c);
/* Close the libinput devices opened by oriel_comp_inputdev_open; safe to call twice. */
void oriel_comp_inputdev_close(oriel_comp *c);

/* ---- Optional GPU output ------------------------------------------------- */

/* True when libEGL can be runtime-loaded on this system (probe only,
 * no state kept).  Oriel never requires EGL: when false (or the host
 * compositor has no EGL), nested frames present through wl_shm. */
bool oriel_comp_egl_available(void);

/* ------------------------------------------------------------------ */
/* Frame/present                                                        */
/* ------------------------------------------------------------------ */

/* Compose one frame: renders all visible session surfaces into the
 * output pixbuf (shm buffers blitted in focus order), sends wl_frame
 * callbacks, flushes clients.  Called by the embedding program from a
 * timer or after input.  Headless mode with no output backend attached
 * composes into the internal framebuffer anyway (tests inspect it). */
void oriel_comp_frame(oriel_comp *c);

/* Compositor's software framebuffer (headless): the composed pixels.
 * Width/height = configured output size.  The backing memory is owned
 * by the compositor and only valid until the next oriel_comp_frame(). */
oriel_pixel_buffer *oriel_comp_framebuffer(oriel_comp *c);

/* ------------------------------------------------------------------ */
/* Client introspection (toolkit for WM features like alt-tab)          */
/* ------------------------------------------------------------------ */

/* Number of connected Wayland clients. */
size_t oriel_comp_client_count(oriel_comp *c);

/* Iterate connected clients: first/next or NULL.  Opaque handle. */
typedef struct comp_client oriel_comp_client;

oriel_comp_client *oriel_comp_first_client(oriel_comp *c);
oriel_comp_client *oriel_comp_next_client(oriel_comp *c, oriel_comp_client *cl);

/* Client info. */
const char *oriel_comp_client_appid(const oriel_comp_client *cl);
const char *oriel_comp_client_title(const oriel_comp_client *cl);

/* The session surface for a compositor client (NULL if it has none —
 * e.g. a wl_surface without an xdg role yet). */
oriel_surface *oriel_comp_client_surface(oriel_comp_client *cl);

/* Find the compositor client that owns a session surface (reverse). */
oriel_comp_client *oriel_comp_client_from_surface(oriel_comp *c, oriel_surface *sf);

/* ------------------------------------------------------------------ */
/* Nested mode                                                          */
/* ------------------------------------------------------------------ */

/* Is the compositor running nested under a host Wayland compositor? */
bool oriel_comp_nested(oriel_comp *c);

/* In nested mode: the client-side window the compositor renders into.
 * NULL unless nested. */
struct oriel_wl_window *oriel_comp_host_window(oriel_comp *c);

#ifdef __cplusplus
}
#endif

#endif
