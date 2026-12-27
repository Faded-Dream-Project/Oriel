/* Oriel session model — the backend-neutral object graph a DE/WM builds on.
 *
 * A "session" is the compositor-side world model: outputs (monitors),
 * surfaces (windows), workspaces (tags), focus order.  The X11 backend
 * implements it with Xlib windows/pixmaps; the Wayland foundation provides
 * the client-side wire objects.  WM code (tbar layouts, focus policy)
 * operates on this graph exclusively, never on Xlib types.
 */
#ifndef ORIEL_SESSION_H
#define ORIEL_SESSION_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "oriel/list.h"
#include "oriel/signal.h"
#include "oriel/event.h"
#include "oriel/loop.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct oriel_session oriel_session;
typedef struct oriel_output  oriel_output;
typedef struct oriel_surface oriel_surface;
typedef struct oriel_workspace oriel_workspace;

/* ------------------------------------------------------------------ */
/* Session                                                             */
/* ------------------------------------------------------------------ */

/* Create the session.  backend selects where it talks to. */
typedef enum {
    ORIEL_BACKEND_AUTO = 0,   /* auto-detect: X11 first, then Wayland  */
    ORIEL_BACKEND_X11,
    ORIEL_BACKEND_WAYLAND,
    ORIEL_BACKEND_NONE,       /* headless/test: no display server at all */
} oriel_backend_kind;

/* Event handler installed by the WM author.  Return true to mark the event
 * consumed (stops propagation to later handlers in the same class). */
typedef bool (*oriel_event_handler_t)(oriel_session *s, const oriel_event *ev, void *ud);

/* Prep-level: create a session bound to a backend.  For X11 it opens the
 * display and builds the initial output list; for Wayland it connects the
 * wire client; NONE keeps everything in-process (unit tests). */
oriel_session *oriel_session_new(oriel_backend_kind backend);
/* Destroy session and all owned resources.  NULL is a no-op.  The
 * session's destroy signal fires while the session and every child is
 * intact; then every surface, output and workspace fires its own
 * destroy signal; then all of it is freed.  Safe from inside any
 * callback (API.md §2.4). */
void oriel_session_destroy(oriel_session *s);

/* Destroy signals: emitted while the object is fully intact — linked,
 * queryable, safe to destroy FROM the listener (§2.3/§2.4).  NULL
 * object returns NULL.
 *
 * Tombstoned (dying) objects: destruction marks an object tombstoned
 * the moment it starts.  From then on every public function taking
 * that surface, output or workspace IGNORES it — mutators are no-ops,
 * getters return NULL / 0 / -1, lookups skip it — so a callback can
 * neither resurrect, relink, nor re-destroy the object it just
 * destroyed.  The destroy-signal getters above are the ONE exception:
 * they keep working for the dying object itself, because a listener
 * removing itself mid-emission needs its signal. */
oriel_signal *oriel_session_destroy_signal(oriel_session *s);
oriel_signal *oriel_surface_destroy_signal(oriel_surface *sf);
oriel_signal *oriel_output_destroy_signal(oriel_output *o);
oriel_signal *oriel_workspace_destroy_signal(oriel_workspace *ws);

/* Destroy an output now (the policy behind an unplug is the DE's):
 * fires the output's destroy signal, re-homes its assigned surfaces
 * as an unplug does, unlinks and frees.  Returns false only on bad
 * arguments.  The output's memory is freed: a DE that held the
 * pointer drops it when the destroy signal fires. */
bool oriel_output_destroy(oriel_session *s, oriel_output *o);

/* The loop driving this session (never NULL after new()). */
oriel_loop *oriel_session_loop(oriel_session *s);

/* Install the WM's event listener.  Listeners are called most recently
 * added first, until one consumes the event (returns true) — the
 * consume rule of the old handler array, on a signal.  Returns the
 * listener handle for removal with oriel_session_remove_listener;
 * there is no fixed limit.  A listener may remove itself (or any
 * other) from inside a callback. */
oriel_listener *oriel_session_add_listener(oriel_session *s,
                                           oriel_event_handler_t h,
                                           void *ud);
/* Remove (and free) a listener returned by add_listener.  Safe from
 * inside any callback, including the listener's own.  The handle is
 * freed: remove exactly once, and never use it afterwards.  (Listener
 * structs owned by DE code and removed via oriel_signal_remove stay
 * self-linked and tolerate a second removal — §2.2.) */
void oriel_session_remove_listener(oriel_session *s, oriel_listener *l);

/* Dispatch a single already-normalized event to the listeners. */
void oriel_session_dispatch(oriel_session *s, oriel_event *ev);

/* Backend of this session (never ORIEL_BACKEND_AUTO after new()). */
oriel_backend_kind oriel_session_backend(oriel_session *s);

/* Run the session until oriel_session_stop().  In test/NONE mode this
 * drives the loop with artificially injected events. */
void oriel_session_run(oriel_session *s);
/* Stop the run loop (oriel_loop_run returns soon after). */
void oriel_session_stop(oriel_session *s);

/* Commit all pending geometry changes: applies window configs, syncs
 * pending EWMH state, flushes the backend.  Call after a batch of moves. */
void oriel_session_commit(oriel_session *s);

/* ------------------------------------------------------------------ */
/* Outputs                                                             */
/* ------------------------------------------------------------------ */

typedef struct oriel_output_info {
    char     name[64];
    int32_t  x, y;            /* position in the global screen space */
    int32_t  width, height;   /* current mode, px */
    int32_t  mm_width, mm_height; /* physical size, mm */
    uint32_t id;              /* backend id (X11: RandR output xid or index) */
    bool     primary;
} oriel_output_info;

/* §6.1: chrome edges reserved on this output (dock struts / layer
 * exclusive zones), px inside the output rect.  Arrange tiles the
 * remaining area; zeroes = nothing reserved. */
typedef struct oriel_output_reserved {
    int top, bottom, left, right;
} oriel_output_reserved;

/* Set the reserved edges; false on a NULL/tombstoned output. */
bool oriel_output_set_reserved(oriel_output *o,
                               int top, int bottom, int left, int right);
/* The current reserved edges (zeroes when o is NULL). */
oriel_output_reserved oriel_output_get_reserved(const oriel_output *o);

oriel_output *oriel_session_find_output(oriel_session *s, uint32_t out_id);
oriel_output *oriel_session_find_output_at(oriel_session *s, int x, int y);
oriel_output *oriel_session_primary_output(oriel_session *s);

/* Iterate outputs: returns the first/next or NULL.  Keep the cursor. */
oriel_output *oriel_session_first_output(oriel_session *s);
oriel_output *oriel_session_next_output(oriel_session *s, oriel_output *o);

/* Number of outputs in the session. */
size_t oriel_session_output_count(oriel_session *s);
const oriel_output_info *oriel_output_get_info(const oriel_output *o);
/* The output's stable id as the session knows it. */
uint32_t oriel_output_id(const oriel_output *o);

/* ------------------------------------------------------------------ */
/* Surfaces                                                            */
/* ------------------------------------------------------------------ */

typedef enum oriel_surface_role {
    ORIEL_ROLE_NORMAL = 0,    /* regular toplevel app window */
    ORIEL_ROLE_DOCK,          /* bar/panel, ewmh dock type */
    ORIEL_ROLE_OVERLAY,       /* notification/OSD overlay */
    ORIEL_ROLE_OR,            /* override-redirect chrome (§6.1):
                                 menus, tooltips, dropdowns -- no
                                 workspace, never tiled, never
                                 focused, visible while mapped */
} oriel_surface_role;

/* The per-surface state the WM toolkit manipulates. */
typedef struct oriel_surface_info {
    char     title[128];
    char     appid[64];        /* WM_CLASS / wayland app-id */
    int32_t  x, y, w, h;       /* current geometry */
    int32_t  min_w, min_h, max_w, max_h;
    int32_t  base_w, base_h, inc_w, inc_h;
    bool     floating;         /* WM toolkit flag */
    bool     fullscreen;
    bool     maximized;
    bool     sticky;
    bool     urgent;
    bool     hidden;
    bool     above, below;
    int32_t  asp_min_num, asp_min_den, asp_max_num, asp_max_den;
    int32_t  win_gravity;     /* ICCCM gravity number, 0 = unset */
    oriel_surface_role role;
    oriel_surface_kind kind;
    /* ICCCM 4.1.2.6 WM_TRANSIENT_FOR (this dialog's leader) and
     * 4.1.2.4 WM_HINTS window_group (the group's leader window).
     * 0 = none.  The WM keeps transients above their leader, and
     * iconify/restore moves the group together. */
    oriel_surface_id transient_for;
    oriel_surface_id group_leader;
} oriel_surface_info;

oriel_surface *oriel_session_find_surface(oriel_session *s, oriel_surface_id id);
oriel_surface *oriel_session_first_surface(oriel_session *s);
oriel_surface *oriel_session_next_surface(oriel_session *s, oriel_surface *sf);
/* Number of session surfaces, chrome included. */
size_t oriel_session_surface_count(oriel_session *s);

const oriel_surface_info *oriel_surface_get_info(const oriel_surface *sf);
/* The surface's stable id (X11: the X window; compositor: assigned). */
oriel_surface_id oriel_surface_get_id(const oriel_surface *sf);

/* Request a geometry change (backend applies on commit). */
/* Output membership: which display a surface belongs to.  Surfaces
 * are auto-assigned at the first arrange by their position (and stay
 * there); oriel_surface_set_output pins one explicitly.  Visibility
 * then follows THAT output's workspace, not any output's. */
/* §6 membership: object-typed.  set_output moves the surface into
 * the workspace currently visible on that output (or the default). */
bool oriel_surface_set_output(oriel_surface *sf, oriel_output *o);
/* Resolved output (auto: by current position; primary when the
 * position matches nothing).  NULL = on no screen: alive, member of
 * its workspace, but not rendered, not hittable, not focusable. */
oriel_output *oriel_surface_output(oriel_surface *sf);

/* Push a new position and size; the client is told through the backend. */
bool oriel_surface_set_geometry(oriel_session *s, oriel_surface *sf,
                               int x, int y, int w, int h);

/* Focus the given surface (X11: active window + input focus; commits). */
void oriel_session_focus_surface(oriel_session *s, oriel_surface *sf);

/* Output-relative focus (v0.2.1): the surface that would be focused on
 * the output containing (x,y) — top of the focus order restricted to
 * that output's visible workspace.  NULL when none qualifies. */
oriel_surface *oriel_session_focus_at(oriel_session *s, int x, int y);

/* Cycle focus among the surfaces of the output containing (x,y)
 * (dir +1 = next, -1 = previous in focus order).  Returns the newly
 * focused surface or NULL.  NULL output at (x,y) falls back to the
 * primary output. */
oriel_surface *oriel_session_focus_cycle_at(oriel_session *s, int x, int y,
                                            int dir);

/* Move to another workspace; 0 = current workspace object. */
/* Workspace a surface currently lives on (-1 = unassigned). */
/* §6: the workspace OBJECT (NULL = tombstoned/none). */
oriel_workspace *oriel_surface_workspace(oriel_surface *sf);
/* Replaces oriel_surface_send_to_workspace: the object, not the
 * index (index 0 is the FIRST workspace, never 'current'). */
bool oriel_surface_set_workspace(oriel_surface *sf, oriel_workspace *ws);

/* Kill/close politely (ICCCM delete) or forcefully (destroy). */
void oriel_surface_close(oriel_session *s, oriel_surface *sf);
/* Destroy the surface and its client window immediately (no polite close). */
void oriel_surface_kill(oriel_session *s, oriel_surface *sf);

/* ------------------------------------------------------------------ */
/* Workspaces (tags)                                                   */
/* ------------------------------------------------------------------ */

/* Workspace: a named set of surfaces + a layout state. */
typedef struct oriel_ws_state {
    int      layout;      /* oriel_layout_kind, may change per ws */
    float    mfact;       /* master-stack ratio 0.05..0.95 */
    int      nmaster;     /* masters in the master-stack layout */
    int      gaps;        /* extra px around/inner gaps */
    /* §7 custom layout: when set, oriel_session_arrange uses this
     * impl instead of the layout kind. */
    const struct oriel_layout_impl *impl;
    /* §7 workspace model: when set, its tiled() predicate decides
     * which surfaces this workspace tiles. */
    const struct oriel_workspace_impl *model;
} oriel_ws_state;

/* Workspace objects are pointer-stable across reordering and across
 * set_workspace_count growth (§6). */
oriel_workspace *oriel_session_workspace(oriel_session *s, int idx);
/* Number of workspaces per output. */
int  oriel_session_workspace_count(oriel_session *s);
/* Grow or shrink the workspace list.  Shrinking fires the destroy
 * signal of every dropped workspace while it is intact.  Returns
 * false on bad arguments (count <= 0 or > 64), true otherwise. */
bool oriel_session_set_workspace_count(oriel_session *s, int count);
const oriel_ws_state *oriel_workspace_state(const oriel_workspace *ws);
oriel_surface *oriel_workspace_first_surface(oriel_workspace *ws);
oriel_surface *oriel_workspace_next_surface(oriel_workspace *ws, oriel_surface *sf);
/* Members of this workspace (normal surfaces; chrome is never a member). */
size_t oriel_workspace_surface_count(oriel_workspace *ws);
/* Currently displayed workspace per output (oriel keeps one visible ws
 * per output). */
/* §6: the output's visible workspace (object, NULL = none). */
oriel_workspace *oriel_output_visible_workspace(const oriel_output *o);
/* §6 invariant: a workspace is visible on at most one output --
 * showing it here first hides it on its previous output (which falls
 * back to its default view).  Returns false on bad arguments. */
bool oriel_output_show_workspace(oriel_output *o, oriel_workspace *ws);
/* §7: register a custom layout under its name (per session -- no
 * global registry).  oriel_session_arrange uses it for any workspace
 * whose state impl is set (or whose layout kind matches by name for
 * the built-in aliases below).  Returns false on bad arguments or a
 * duplicate name. */
bool oriel_session_register_layout(oriel_session *s,
                                    const struct oriel_layout_impl *impl);
/* Look up a layout by name: the session's registered impls first,
 * then the built-ins ("master-stack", "bsp", "columns", "rows",
 * "fibonacci", "floating").  NULL = no such layout. */
const struct oriel_layout_impl *oriel_session_layout(oriel_session *s,
                                                      const char *name);
/* §6: the output this workspace is currently visible on
 * (NULL = invisible: no screen shows it). */
oriel_output *oriel_workspace_visible_on(const oriel_workspace *ws);
/* The workspace's index (0-based). */
int oriel_workspace_index(const oriel_workspace *ws);

/* ---- Request grants (API.md 4): call these from the request handler --
 * They are the YES to a ORIEL_EV_SURFACE_REQUEST / SESSION_REQUEST.
 * Without a grant the request is refused (the default); on X11 the
 * backend still answers the wire (e.g. a synthetic ConfigureNotify
 * carrying the current geometry for an ungranted ConfigureRequest). */
bool oriel_surface_set_fullscreen(oriel_surface *sf, oriel_output *o,
                                  oriel_request_action a);
/* Grant or revoke the maximized state (§4 state model). */
bool oriel_surface_set_maximized(oriel_surface *sf, oriel_request_action a);
/* Make the surface visible on every workspace of its output (§6.1: workspace becomes NULL). */
bool oriel_surface_set_sticky(oriel_surface *sf, oriel_request_action a);
/* Restack the surface above its stacking-layer siblings. */
bool oriel_surface_set_above(oriel_surface *sf, oriel_request_action a);
/* Restack the surface below its stacking-layer siblings. */
bool oriel_surface_set_below(oriel_surface *sf, oriel_request_action a);
/* Ask for the user's attention (X11: the urgency hint; Wayland: activation). */
bool oriel_surface_set_attention(oriel_surface *sf, oriel_request_action a);
/* Minimize (or restore) the surface; hidden surfaces keep running. */
bool oriel_surface_set_minimized(oriel_surface *sf, bool on);
/* Grant a MOVE/RESIZE request: begin the interactive drag the client
 * asked for (the DE ends it as it ends its own drags). */
bool oriel_surface_begin_move(oriel_surface *sf, uint32_t serial);
/* Begin an interactive, pointer-driven resize of the surface (the backend moves the edges). */
bool oriel_surface_begin_resize(oriel_surface *sf, uint32_t serial,
                                uint32_t edges);

/* Show/hide all surfaces of a workspace on its output. */

/* Re-apply the current layout on all outputs of the workspace.
 * Called after moves, resizes, opens/closes. */
/* Tile every surface onto its output (the library's master-stack
 * default).  Renamed from oriel_arrange_session; now reports failure
 * (bad arguments / allocation failure) instead of being void. */
bool oriel_session_arrange(oriel_session *s);

#ifdef __cplusplus
}
#endif

#endif
