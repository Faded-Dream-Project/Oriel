# API.md — the Phase 1 object model (design)

**Status: design for review.  Nothing in this file is implemented yet; no
public API has changed.  It is the blueprint for the Phase 1 items in
Roadmap.md ("Object model with signals/listeners that can be removed",
"Destroy signals", "Re-entrancy safe dispatch", "No global singletons",
"Remove fixed limits", "Error returns", "Explicit membership", "Custom
layouts", plus the ABI/reference-docs/fuzzing items that follow from
it).  `orion` and Eos keep building against the current API until the
switch lands in one release.**

Everything below cites the code it changes, so a reviewer can check
claims against the tree: the fixed limits are `handlers[16]`
(src/wm/session_priv.h:77), `ORIEL_IPC_MAX_CLIENTS 16`
(src/wm/ipc.c:25), `ORIEL_LAYOUT_MAX_TILED 64` (src/wm/layout.c:16)
with the `cands[64]` / `surfs[64]` / `tiles[64]` stack arrays
(src/wm/session.c:392, 531-532), the fixed workspace array
(src/wm/session_priv.h:67-68) and `OPAQUE_WIN_MAX 64`
(src/backend/wayland/window.c:243).  Every mutable global in src/ is
listed exhaustively in §3.

---

## 1. What is wrong today

Oriel works — the e2e suites prove the paths — but the shape of the
public API makes some DEs impossible and some crashes likely:

1. **One shot at events, no way out.** `oriel_session_add_handler()`
   appends into a fixed 16-slot array with no removal and silently
   drops the 17th (src/wm/session.c:84-91).  A DE cannot unregister a
   listener, cannot know whether it consumed the event before or after
   another handler, and gets no notification when an object it holds a
   pointer to is destroyed.
2. **Lifecycle is a broadcast, not a subscription.**  Window
   destruction *does* notify: X11 delivers DestroyNotify and the
   backend maps it to `ORIEL_EV_SURFACE_DESTROY`
   (include/oriel/event.h:92), outputs and tray icons have
   `ORIEL_EV_OUTPUT_REMOVE` / `ORIEL_EV_TRAY_REMOVE`.  What is missing
   is per-object subscription — a DE with its own per-surface map must
   pattern-match a global event stream instead of holding a listener
   on each surface.  Some lifecycles have **no** event at all:
   workspaces (shrinking the count in
   `oriel_session_set_workspace_count` silently renumbers and drops
   them — no `ORIEL_EV_WORKSPACE_*` exists).  And nothing defines
   *when* the object pointer becomes invalid relative to the callback
   reporting the loss — a DE that follows the pointer after its
   handler returns reads freed memory.
3. **Globals that break the second instance.**  A library user opening
   two `oriel_x11` backends (two displays, or a test harness plus a
   real one) shares one MIT-SHM segment (`SHM`), one GPU context and
   one embedded font.  Two Wayland compositors in one process would
   fight over `SEAT` and `g_dev`.  Half of our own Xvfb tests exist
   because of this: a second client has to be a *process*.  §3 lists
   every mutable global in src/ and its disposition.
4. **Fixed limits that fail silently.**  The 17th IPC connection is
   dropped, the 65th tiled window is skipped by the arrange loop, the
   65th opaque Wayland window is not tracked
   (src/backend/wayland/window.c:243-245), and the workspace count is
   a fixed array — a DE cannot grow it at runtime without rebuilding
   the session.
5. **Abort instead of errors.**  `oriel_xmalloc` aborts the process on
   OOM; several public functions return `void` for operations that
   can fail (`oriel_arrange_session`, `oriel_surface_set_geometry`,
   ...), forcing callers to guess.  **Fixed:** the two functions are
   `bool oriel_session_arrange(s)` (renamed) and
   `bool oriel_surface_set_geometry(...)`; and the OOM contract is now
   explicit — internal, size-known allocations (structs, small tables)
   use the oriel_x* aborting helpers and that is documented library
   policy, while every caller-sized allocation (pixel buffers, tile
   arrays, client tables) is checked and reports NULL/false.  The
   arrange tile tables are sized to the real surface count (the 65th
   tiled window was silently skipped by the old [64] arrays).
6. **Membership by integer, requests without a referee.**  A surface's
   output and workspace are `uint32_t`/`int` lookups through the
   session (`oriel_surface_output(s, sf)`,
   `oriel_surface_workspace(sf)`), so ownership relations are implicit
   and unobservable; a DE cannot ask "which workspace is on this
   output" without arithmetic on indices the library renumbers under
   it.  And a client's wish to fullscreen, maximize, minimize, move,
   resize or activate itself is applied behind the WM's back or never
   surfaces at all — a WM cannot veto it (§4).

## 2. The object model

### 2.1 One base, signals built in

Every long-lived library object (session, output, surface, workspace,
backend, seat, compositor, compositor-client, tray, tray icon, dnd
context, clipboard manager, notification center, toplevel, popup,
layer surface, gpu, font) embeds the same header:

```c
typedef struct oriel_object {
    const struct oriel_object_type *type;   /* identity + free fn */
    struct oriel_dispatch_ctx     *owner;   /* graph owner, §2.4  */
    oriel_signal                    destroy;
    bool                            tombstoned;
} oriel_object;
```

**Status: landed** — `include/oriel/object.h` embeds exactly this base
in the session, surface, output, workspace, `oriel_x11` (plus its tray,
clip and DND sub-objects), `oriel_comp`, `oriel_wl_conn`, `oriel_seat`,
`oriel_notify_center` and `oriel_ipc_server`; the §2.4 destroy core is
`oriel_object_destroy` (emit → unlink → tombstone → grave-or-free,
shared by every typed destructor).  The remaining §2.1 objects
(toplevel, popup, layer surface, notification, tray icon) belong to
the §5/§11.5 compositor-object work and land with it.  The one public
addition beyond the typed accessors: `oriel_object_type_name(obj)`.

`oriel_signal` is the intrusive doubly-linked list known from
libwayland/wlroots (`struct wl_signal`): an `oriel_listener` embeds the
link, so *the listener is owned by its embedding struct* and removal is
O(1) with no allocation:

```c
typedef struct oriel_listener {
    oriel_list_link link;
    void (*notify)(oriel_listener *l, void *data);
} oriel_listener;

void oriel_signal_init(oriel_signal *sig);
void oriel_signal_add(oriel_signal *sig, oriel_listener *l);   /* prepend */
void oriel_signal_remove(oriel_signal *sig, oriel_listener *l);
void oriel_signal_emit(oriel_signal *sig, void *data);
/* Emit with a stop latch: after each listener returns, *stop is
   checked; a true ends the walk (later listeners are not called in
   this emission).  The consumable event chain of §2.2 rides this. */
void oriel_signal_emit_stop(oriel_signal *sig, void *data, const bool *stop);
```

### 2.2 Removable listeners everywhere

The event-handler array is replaced by per-object signals *plus* a
session-level event hook that can be removed:

```c
oriel_listener *oriel_session_add_listener(oriel_session *s,
                                           oriel_event_handler_t h,
                                           void *ud);
void oriel_session_remove_listener(oriel_session *s,
                                    oriel_listener *l);
```

`add_listener` returns the listener so removal is always possible;
`oriel_signal_remove` is idempotent (a removed listener is self-linked;
removing twice is a no-op, so the common "remove in my own cleanup,
then the object dies" pattern needs no double bookkeeping).  The
`handlers[16]` cap disappears — listeners are a list, not an array.
The "consumed" semantics of the current dispatch (first handler
returning `true` stops the chain, src/wm/session.c:96-98) is kept,
because orion's single handler depends on it.

### 2.3 Emission is safe against any listener being removed

`oriel_signal_emit` carries the guarantee wlroots names
*emit-mutable*, and it is a property of the emit function, not a
courtesy callers must earn.  During one emission:

1. The listener currently executing may remove **itself**.
2. Any callback may remove **any other listener — including the next
   one scheduled to run**; a listener that has not yet been called is
   not called in this emission after its removal.
3. A listener that already ran may be removed, or its owning struct
   freed after removal; the walk never revisits it.
4. Removing a listener from a *different* signal than the one emitting
   is likewise safe.
5. Adding a listener during emission is safe and **deterministic**: it
   is not called in the current emission; it fires from the next one.
6. A callback may **emit the same signal again** (nested emission):
   every listener still linked when the nested emission starts is
   called by it — including ones the outer walk already ran.  A signal
   being emitted is never empty.

The implementation is a per-emission sentinel walk in the **live**
list — the signal is never emptied or stolen, which is precisely what
makes guarantee 6 true (a walk that moved the listeners out, as a
naive snapshot does, would leave a nested emission looking at an empty
signal).  Each emission takes one sentinel `oriel_listener` on the
stack — marked by `notify == NULL` — and links it into the list right
after the head:

- The walk is anchored on the sentinel, a library-owned node no
  listener can unlink or free.  Only the node at `sentinel->next` is
  ever dereferenced: the walker holds no pointer to listener memory
  across a callback, which is why removing (and then freeing) *any*
  listener — self, next, already-run — is safe.  Removal just unlinks
  the node, so the links around the walker repair themselves.
- Advancing is the sentinel *moving*: after a listener returns, the
  walk re-reads `sentinel->next` — if the listener survived its own
  callback, the sentinel is unlinked and relinked *after* it;
  otherwise the list has already skipped it.  A nested emission's
  sentinel (also `notify == NULL`) sitting in the path is stepped
  over the same way, never invoked.
- Additions prepend behind the head — behind the sentinel — so the
  walk terminates at the head without seeing them (guarantee 5).
- The sentinel is unlinked when the walk reaches the head, restoring
  the plain listener list.

(One forbidden operation remains, same contract as `wl_signal`:
*freeing* a listener without removing it first.)

### 2.4 Re-entrancy: destroying objects inside callbacks

Signals are solved by §2.3.  The second hazard is objects: a callback
may destroy *any* object — including the one emitting the event or
signal it is running in, and including the session itself.  This must
hold **without an `oriel_loop`**: a test harness driving
`oriel_session_dispatch()` or the raw `*_handle_event` entry points by
hand gets the same guarantee as a loop-driven compositor.

Mechanism — depth counting on the object graph, not timers.  Every
graph has exactly one *dispatch context* (`oriel_object.owner`,
§2.1): today the session (the standalone `oriel_x11` context arrives
when backend objects join the object model, §2.5).  The brackets sit
where user code is invoked, not on whole entry points:
`oriel_session_dispatch` brackets the listener walk, and **every
destroy function** (`oriel_surface_kill`/close, `oriel_output_destroy`,
workspace shrink, `oriel_session_destroy`) brackets its own
destroy-signal emission.  Because the bracket is a property of the
destroy path, every callback that can reach a destroy gets the
guarantee — including the ones reached through
`oriel_x11_process_events` and `oriel_loop` timers, which need no
bracket of their own: all user code they can invoke runs either inside
a `oriel_session_dispatch` (the event stream) or inside a destroy
function (the signals), both bracketed.  A standalone `oriel_x11`
without a session has no graph objects to defer (its backend objects
gain destroy signals in §2.5's work).  The rule:

- `oriel_object_destroy()` while `owner->depth > 0`: emits the destroy
  signal **now** (listeners must run while the object is intact),
  unlinks the object from every list and parent (so no sibling
  callback or iteration helper reaches it again), marks it
  `tombstoned`, and queues it on `owner->graveyard`.  **No free yet.**
- The moment the outermost callback returns (`depth` reaches 0), the
  graveyard is flushed: objects are freed in destroy order.  Frees
  emit nothing, so the flush cannot re-enter.
- Destroy called from plain user code (`depth == 0`) is synchronous:
  signal, unlink, free.

Consequences that follow for free: destroying the emitting surface
inside its own destroy callback works (memory lives until the flush);
destroying the session from inside an event handler works (the
remaining walk proceeds over valid objects; the session is freed
last); a `true` (consumed) return is never followed by a call into a
surface a later handler already destroyed, because a tombstoned
object is unlinked before control returns to the dispatch loop; and a
DE holding a surface pointer may finish reading it inside the callback
that reported its death — but not after that callback returns.

`oriel_loop` remains optional: deferral is driven by callback depth,
not by an idle callback.  A destroy initiated from a loop timer
callback flushes at that destroy's own depth-0 bracket, before control
returns to the loop — no loop-side flush is needed.

### 2.5 Ownership, lifetimes, and the X11 question

Parent owns child; destroying a parent destroys all children (destroy
signals fire first, per §2.3/§2.4).  Callers never free library memory
except through the documented destructor.

| You create | You own | Released by |
| --- | --- | --- |
| `oriel_session_new()` | the session and, transitively, everything attached | `oriel_session_destroy()` |
| `oriel_x11_open()` | the backend — until `oriel_x11_attach()` | the X11 rules below |
| `oriel_x11_tray_new/clip_new/dnd_ctx_new`, before backend-attachment | the caller | `*_destroy()`, or transfer to the backend (below) |
| `oriel_x11_font_open()` | caller, always | `oriel_x11_font_close()` |
| `oriel_comp_new()` | the compositor (its clients are owned by the wire) | `oriel_comp_destroy()` |
| `oriel_seat_open(s)` | the session | `oriel_seat_close()` |
| `oriel_notify_new(s)` | the session | `oriel_notify_destroy()` |
| `oriel_wl_connect*()` | the toolkit connection | `oriel_wl_disconnect()` |
| `oriel_ipc_new()` | the IPC server | `oriel_ipc_destroy()` |
| `oriel_x11_capture*()` return value | caller (a `oriel_pixel_buffer*`) | `oriel_pixbuf_destroy()` |
| `oriel_gpu_tex_upload` return | caller | `oriel_gpu_tex_destroy()` |
| DND_DATA/notify event payloads | the library, valid only inside the callback | — (copy if kept) |

**X11 ownership, stated once: one owner at any moment.**  After
`oriel_x11_attach(x, s)` **the session owns the backend**; before it,
the caller does.  Exactly one owner, always knowable, and the three
teardown operations are:

- `oriel_x11_detach(x)`: releases session ownership back to the
  caller.  The backend keeps running standalone (selection ownership,
  grabs and sub-objects survive; events stop being routed to the
  session).  No destroy signals fire; nothing is freed.
- `oriel_x11_close(x)`: **the single destructor, valid regardless of
  who owns the backend.**  It emits the backend's destroy signal — and
  those of its owned tray/clip/DND sub-objects — while everything is
  intact.  If attached, it detaches first — the session never dangles.
  Then: lose every X selection and grab it holds, close the `Display`,
  free.  Safe from inside any callback (§2.4).  Returns `bool`
  (false = bad arguments).
  **A second close is a no-op only while the first destroy is still
  deferred** — inside a callback bracket or graveyard-pending, when
  the tombstone is visible in memory that is still alive.  A close
  that returned outside a callback freed the backend: the pointer is
  dangling, and a second close is a use-after-free, not a no-op.  The
  same rule holds for every typed destructor (notify center, seat,
  ipc, tray, clip, dnd, gpu): never touch the object again after a
  destructor returned from plain code.
- `oriel_session_destroy()`: **detaches** attached backends (the
  backend survives standalone; the DE owns it again and closes it
  with `oriel_x11_close()` — that close, not the session destroy, is
  where the backend's destroy signal fires).  A DE that needs the
  backend afterwards simply keeps using it.

Sub-objects: `oriel_x11_attach_tray/clip/dnd(x, obj)` **transfers
ownership to the backend** (destroyed with it); the explicit
`*_destroy` remains valid in either state: emit `destroy`, unlink from
the backend if owned, free.  Fonts never transfer — every `open` is
paired with a `close`.

The one deliberate exception stays: `log` level/sink is process-wide
(the WM is a process, not a library instance — `oriel_log_set_sink`
remains global and documented as such).

## 3. Every mutable global in src/ and its disposition

The complete list of file-scope mutable state in the tree (found by
grepping `^static` non-const definitions plus the one non-static
extern, then verified line-by-line).  Nothing else in src/ mutates
global memory — `src/wm/` has none, and session id allocations live in
the backend connection objects.

### 3.1 Becomes instance state (the actual fix) — **LANDED**

(SHM landed earlier; drag state, decorations, SEAT, g_dev, the opaque
window list, the texture cache and the loop id counter are now instance
state, the trap-stack fix for `g_redirect_failed` is in, and the
`oriel_gpu` object carries the texture cache with the §9 signatures —
see git history for the tests: `test_two_instances` (two compositors,
two connections, one process), `test_two_loops`, and the per-backend
drag/decoration checks in x11reent.)

| Global | Where | What it holds | Goes where |
| --- | --- | --- | --- |
| `SHM` | src/backend/x11/x11.c:474 | the persistent MIT-SHM segment for the draw path | `x->shm` — one segment per backend |
| drag state | src/backend/x11/interactive.c:18 | `active/is_resize/win/last_x,last_y` for pointer-driven drags | `x->drag` — also removes the argument-less `oriel_x11_drag_active()` |
| `decorations_enabled` | src/backend/x11/decor.c:29 | frame-decoration toggle | `x->decorations` + a setter |
| `SEAT` | src/backend/wayland/seat.c:141 | the single `wl_seat_ctx` | heap ctx owned by the compositor connection |
| `g_dev` | src/backend/wayland/server_inputdev.c:37 | libinput/evdev state | `comp->inputdev` |
| `OPAQUE_WINS[64]` + `N_OPAQUE_WINS` | src/backend/wayland/window.c:244-245 | registry behind `set_opaque`, fixed 64 cap | per-connection `oriel_map` (cap gone) |
| `TEX[TEX_BUCKETS]` | src/render/gl_dynapi.c:255 | GPU texture cache keyed by surface id | per-`oriel_gpu` |
| `g_next_id` | src/core/loop.c:31 | watch/timer id counter | `loop->next_id` — ids stop leaking across unrelated loops |

### 3.2 Stays process-global, documented

**dlopen'd API tables** — `g_oriel_dyn` (Xrandr/Xinerama/Xext,
src/backend/x11/dyn.c:10, extern in dyn.h:63), `XFT`
(src/backend/x11/font.c:25), the Xcursor and screensaver tables
(src/backend/x11/xcursor.c:23,34), the GL tables and handles
(src/render/gl_dynapi.c:29,68), the EGL table
(src/backend/wayland/server_egl.c:29), the libinput table
(src/backend/wayland/server_inputdev.c:184).  These cache *library
handles*: the dynamic loader refcounts per process, and there is one
libXft.so.2 / libGL.so.1 however many backends exist.  They stay,
under one hard rule: they are the **only** global state the library
may write after `oriel_init()`; they are idempotent (the `tried/ok`
pair makes them init-once); they never point back into a backend
instance.

**Process-wide by design**: `g_level` / `g_sink` / `g_colors`
(src/core/log.c:16-19 — logging is a process concern, the documented
exception) and `g_init_count` (src/core/event.c:54 — the
`oriel_init()/oriel_fini()` refcount guarding exactly those dlopen
tables).

**Forced process-global, gets a correctness fix**: `g_redirect_failed`
(src/backend/x11/x11.c:261), the error-trap flag for the redirect-race
check.  Xlib's `XSetErrorHandler` is per-process, not per-`Display`,
so the flag cannot move into the backend.  It becomes a small
depth-counted trap stack (push/pop around `XSync`-bracketed sections):
safe when two backends trap simultaneously, and a matched pop restores
the outer handler instead of assuming it.

### 3.3 Not global at all

`kmap[]` (src/backend/wayland/seat.c:20) is written once at compile
time and only read — it becomes `const`.

## 4. Request events: the WM says yes or no

**Status: LANDED** (the enums, the payload, the two events, the grant
setters, both backend mappings of the table below, refuse-by-default,
and the X11 synthetic-ConfigureNotify refusal reply).  orion installs
a granting handler; xmapws tests both the refuse phase and the grant.
One deliberate scope note: the xdg move/resize requests ride the
vendored xdg-shell v1 interface's `move`/`resize` slots (the
`request_move`/`request_resize` forms are post-v1).

Today a client's wish to change its own state is applied behind the
WM's back or never surfaces.  Phase 1 makes every such wish a
*request the DE answers*:

```c
typedef enum {
    ORIEL_REQUEST_FULLSCREEN,   /* state kind: carries an action     */
    ORIEL_REQUEST_MAXIMIZE,     /* state kind: carries an action     */
    ORIEL_REQUEST_STICKY,       /* state kind: carries an action     */
    ORIEL_REQUEST_ABOVE,        /* state kind: carries an action     */
    ORIEL_REQUEST_BELOW,        /* state kind: carries an action     */
    ORIEL_REQUEST_ATTENTION,    /* state kind: keep-on-top urgency   */
    ORIEL_REQUEST_MINIMIZE,
    ORIEL_REQUEST_ACTIVATE,     /* "focus me"                        */
    ORIEL_REQUEST_CLOSE,        /* "close me politely"               */
    ORIEL_REQUEST_MOVE,         /* begin interactive move drag      */
    ORIEL_REQUEST_RESIZE,       /* begin interactive resize drag     */
    ORIEL_REQUEST_GEOMETRY,     /* client proposes its own geometry  */
    ORIEL_REQUEST_MOVE_TO_WORKSPACE,  /* + workspace index           */
    ORIEL_REQUEST_SWITCH_WORKSPACE,   /* session-scoped, + index     */
} oriel_request_kind;

/* State requests (fullscreen, maximize, sticky, above, below,
   demands-attention) say what to do with the state — exactly the
   EWMH _NET_WM_STATE actions.  Non-state kinds ignore the action. */
typedef enum {
    ORIEL_REQUEST_TOGGLE = 0,
    ORIEL_REQUEST_ON,
    ORIEL_REQUEST_OFF,
} oriel_request_action;

/* Resize edges, xdg_toplevel-style, combinable (move ignores them). */
enum {
    ORIEL_EDGE_TOP    = 1,
    ORIEL_EDGE_BOTTOM = 2,
    ORIEL_EDGE_LEFT   = 4,
    ORIEL_EDGE_RIGHT  = 8,
};

/* Two new events: ORIEL_EV_SURFACE_REQUEST — u.request = { kind,
   action, serial, out, x, y, w, h, edges, ws } (ws = workspace index
   for MOVE_TO_WORKSPACE); ORIEL_EV_SESSION_REQUEST — same payload,
   for the one session-scoped request (SWITCH_WORKSPACE), which has no
   surface to hang on. */
```

Two families that must not be conflated:

- **MOVE / RESIZE are "begin interactive drag" requests.**  The client
  asks the WM to take over the pointer and move or resize the window
  (Xdg `request_move` / `request_resize(serial, edges)`; EWMH
  `_NET_WM_MOVERESIZE` with its direction codes).  They carry the
  **serial** of the input event that triggered them (the xdg serial, the
  X11 timestamp, 0 if unknown) and, for RESIZE, the **edges** being
  dragged.  Granting means starting the grab — `oriel_surface_begin_move(sf, serial)`
  / `oriel_surface_begin_resize(sf, serial, edges)` (new; the DE ends
  it as it ends its own drags today) — never teleporting the window to
  a position.
- **GEOMETRY is the client proposing its own x, y, w, h**, as distinct
  from asking for a drag (X11 clients send a `ConfigureRequest` on
  their own window).  On Wayland this request does not exist: a client
  resizing itself is *observed*, as the `ORIEL_EV_SURFACE_GEOM` event
  the library already emits — never granted, never refused.  Granting a
  GEOMETRY request means `oriel_surface_set_geometry(sf, oriel_rect)`.

The contract, deliberately WM-first:

- The backend translates protocol into requests and **applies nothing
  by default**.  Default is *refuse* — a DE that installs no handler
  keeps exactly the geometry and state it set itself.
- To grant, the DE calls the matching setter from inside the handler
  (all new unless noted, all returning `bool`):
  `oriel_surface_set_fullscreen(sf, oriel_output *o,
  oriel_request_action a)` (and likewise `set_maximized`, `set_sticky`,
  `set_above`, `set_below`, `set_attention` — action-aware, so a grant
  of ON differs from OFF),
  `oriel_surface_set_minimized(sf, bool)`,
  `oriel_surface_begin_move/begin_resize` (drag requests),
  `oriel_surface_set_geometry(sf, oriel_rect)` (geometry requests),
  `oriel_session_focus_surface(s, sf)` (exists today; it is the
  activate grant), `oriel_surface_close(sf)` (exists today; the close
  grant), `oriel_surface_set_workspace` (the move-to-workspace grant),
  `oriel_output_show_workspace` (the switch-workspace grant).
- **Refusal is never silence on the wire.**  X11 requires a WM that
  ignores a `ConfigureRequest` to answer with a synthetic
  `ConfigureNotify` carrying the *current* geometry — the backend owns
  that reply, granted or not; state changes (`_NET_WM_STATE`) and drag
  requests have no reply defined by the spec, and not applying them
  *is* the answer.  Wayland encodes the answer in the next
  `xdg_toplevel.configure` (grant = the state appears there; refuse =
  it never does) and in the activation token's fate.  A client always
  learns something.
- Requests ride the **event** stream, not signals: they interleave
  with input and must be consumable in order (a DE may eat a request
  because a modal grab is up).  This keeps the split stated in §9 —
  events for input/protocol, signals for object lifecycle.
- Backend mappings (implemented per backend; listed so reviewers can
  check coverage).  The EWMH panel/pager vocabulary — close, desktop
  switching, sticky, above/below, demands-attention — originates from
  pagers and taskbars, not the applications themselves; on Wayland the
  same operations are DE library calls, not protocol:

| Request | X11 (EWMH/Xlib) | Wayland |
| --- | --- | --- |
| FULLSCREEN (on/off/toggle) | `_NET_WM_STATE` + `_NET_WM_STATE_FULLSCREEN`, ADD/REMOVE/TOGGLE ↔ the action | xdg `set_fullscreen(output)` / `unset_fullscreen` → ON/OFF (TOGGLE resolved by the DE) |
| MAXIMIZE | `_NET_WM_STATE` + `_NET_WM_STATE_MAXIMIZED_VERT`+`_HORZ` | xdg `set_maximized` / `unset_maximized` |
| STICKY | `_NET_WM_STATE` + `_NET_WM_STATE_STICKY` | — (the mechanism is a layer surface, §6) |
| ABOVE / BELOW | `_NET_WM_STATE` + `_NET_WM_STATE_ABOVE` / `_NET_WM_STATE_BELOW` | — |
| ATTENTION | `_NET_WM_STATE` + `_NET_WM_STATE_DEMANDS_ATTENTION` | — (xdg-activation covers activate, not urgency) |
| MINIMIZE | `WM_CHANGE_STATE` → iconic | xdg `set_minimized` |
| ACTIVATE | `_NET_ACTIVE_WINDOW` | xdg-activation token |
| CLOSE | `_NET_CLOSE_WINDOW` | — (a Wayland client that wants to close itself exits; a DE closes with `oriel_surface_close()`) |
| MOVE / RESIZE | `_NET_WM_MOVERESIZE`, direction codes ↔ edges | xdg `request_move` / `request_resize(serial, edges)` |
| GEOMETRY | `ConfigureRequest` on the client's own window | — (observed as `ORIEL_EV_SURFACE_GEOM`, not requested) |
| MOVE_TO_WORKSPACE | `_NET_WM_DESKTOP` (0xFFFFFFFF = all = sticky, maps to a STICKY request instead) | — |
| SWITCH_WORKSPACE (session) | `_NET_CURRENT_DESKTOP` | — (no core protocol; the DE's own bar calls `oriel_output_show_workspace`) |

  Rows marked — never lose the request: a Wayland client simply has no
  wire vocabulary for them, and DEs act through the grant calls
  listed above.

## 5. The compositor side: roles, frames, filtering, and the Phase 4 seam

The Wayland compositor today is a flat `oriel_comp` +
`oriel_comp_client`.  Phase 1 gives it the same object model as
everything else — which is what makes map/unmap and input semantics
sayable at all:

**Roles.**  A `oriel_surface` gains exactly one role (NULL before
binding): `oriel_toplevel` (xdg_toplevel: title, app-id, min/max
size, the §4 requests), `oriel_popup` (xdg_popup: positioner rect,
grab scope, dismissal), `oriel_layer_surface` (zwlr_layer_surface:
layer, anchors, exclusive zone, keyboard interactivity).  Role objects
are children of the surface; destroying the surface destroys them; a
role can be unset (xdg reset).  The X11 backend reports toplevel-role
for every managed window, so DE code branches on role without
`#ifdef`s.

**Map/unmap.**  `oriel_surface.map` / `.unmap` signals plus the
existing `ORIEL_EV_SURFACE_MAP/UNMAP` events (events stay the ordered
stream; signals are the per-object subscription — the same
relationship as destroy).  Ordering guarantee, wlroots-style: a
surface that dies while mapped emits **unmap before destroy**;
bufferless roles are unmapped; re-map is allowed (same object, new
buffer).  A DE can therefore keep per-surface state across an unmap
and drop it on destroy.

**Output frame.**  `oriel_output.frame` — the repaint cadence hook:
it fires when a frame may be composed (Wayland: after the clients'
commits for that frame; X11: when the backend's frame timer allows
the WM to paint).  The frame listener draws (own code or the
render/pixbuf API) and calls `oriel_output_commit(o, const
oriel_pixel_buffer *buf)`, which presents with the damage collected
during the frame.  Scheduling (vblank, frame callbacks to clients)
belongs to the backend; the public surface is signal → draw →
commit.

**Input filtering.**  Three layers, all DE-controllable: (a)
per-surface *input regions* (`oriel_surface_set_input_region`,
default full, empty = click-through — the layer-shell case);
(b) a per-seat focus filter, `oriel_seat_set_focus_filter(seat, bool
(*fn)(oriel_surface *sf, void *ud), ud)` — the last word on what may
be focused before the backend commits it (override-redirect disputes
on Wayland, `_NET_WM_USER_TIME` heuristics on X11 move here);
(c) exclusive grabs — popup grab and the existing move/resize grab —
represented as the seat holding a grab object with a destroy signal,
so a client death ends the grab cleanly.

**The Phase 4 backend seam, without breaking this API.**  The objects
above (`oriel_surface/output/toplevel/...`) are backend-agnostic and
public; backend-specific headers (`x11.h`, `wayland.h`) stay
*extensions* (grabs, selections, EWMH, dnd, wire glue) and never the
vocabulary for DE logic.  Internally Phase 4 adds one **non-installed**
vtable, `struct oriel_backend_impl` (open/close; create/destroy
surface, output and role objects; process events; frame schedule;
input inject; capture; cursor), and the session routes every
operation through it.  Because Phase 1 already makes surfaces,
outputs and workspaces first-class objects with signals, a third
implementation of that vtable (DRM, headless) adds a backend without
touching one public prototype — the compatibility promise this design
is built to keep.  The X11 and Wayland backends port onto the vtable
as Phase 4 work; nothing in the public headers mentions it.

**Phase 5 is not covered by that promise.**  Roadmap Phase 5
(rendering and scene) adds GPU buffer, allocator, renderer, and
scene-graph APIs — those are *new public surface* in `render.h` and
new headers, and the existing render functions will be reshaped
around them.  This document freezes nothing in `render.h` beyond
Phase 1: its "unchanged" entry in §9 describes the state after this
object-model work, not a stability commitment across Phase 5.

## 6. Membership: workspaces and outputs — the rules

**Status: the core of this section has landed** — the object-typed
API below (set_output/set_workspace take objects, the accessors return
objects, oriel_workspace_index for IPC-style callers), the
at-most-one-output invariant in oriel_output_show_workspace (stealing
falls the previous output back to its default view), member surfaces
following their workspace's screen, and the three appended events
(ORIEL_EV_SURFACE_WORKSPACE / SURFACE_OUTPUT / OUTPUT_WORKSPACE,
with u.membership carrying the old ids).  oriel_session_show_workspace
and oriel_surface_send_to_workspace are gone (the §9 rows).
The §6.1 chrome rules (docks, layer surfaces, override-redirect)
land with the compositor-object work.  The invariant as written:

Membership is explicit, object-typed, and follows one authoritative
axis.  The invariant:

**A workspace is visible on at most one output.**
`oriel_output_show_workspace(o, ws)` that shows `ws` on output B while
it is visible on A first *hides* it on A: both outputs emit
`output.workspace` (old/new), then **every member surface's output
changes A → B** (each emits `surface.output`).  A workspace with no
output is *invisible*: its surfaces are not rendered, not hit-tested,
not focusable — but they keep their workspace membership.  Parked,
not dead.

| Operation | What happens to member surfaces |
| --- | --- |
| surface joins a workspace visible on A | `surface.output` = A (signal) |
| workspace moves A → B | every member's `surface.output` follows A → B (signals), after `output.workspace` on both outputs |
| workspace becomes invisible | members' `surface.output` becomes NULL (signals).  NULL = alive, member of a workspace, on no screen — not rendered, not hittable, not focusable |
| output destroyed (`output.destroy` fires first) | the DE may re-show the workspace on another output from inside the listener (re-entrancy, §2.4, allows it); whatever is not moved when the listener returns becomes invisible, per the row above |

The two-way coupling rule, stated once: *workspace membership is
authoritative for the surface's output while the workspace is
visible; setting `oriel_surface_set_output(sf, o)` moves the surface
into the workspace currently visible on `o` (or the output's default
workspace if none is visible), emitting `surface.workspace` then
`surface.output`.  No silent renumbering anywhere — DEs hold
pointers.*

```c
oriel_output    *oriel_surface_output(oriel_surface *sf);         /* was (s, sf) */
oriel_workspace *oriel_surface_workspace(oriel_surface *sf);      /* was int */
bool  oriel_surface_set_output(oriel_surface *sf, oriel_output *o);
bool  oriel_surface_set_workspace(oriel_surface *sf, oriel_workspace *ws);
oriel_output    *oriel_workspace_visible_on(const oriel_workspace *ws); /* NULL = invisible */
bool  oriel_output_show_workspace(oriel_output *o, oriel_workspace *ws);
oriel_workspace *oriel_output_visible_workspace(oriel_output *o);
```

Workspaces are full objects: stable across reordering, destroy
signals when `oriel_session_set_workspace_count` (now returning
`bool`) shrinks, create signals when it grows.
`oriel_session_workspace(s, idx)` keeps its index form for IPC-style
callers — orion's `ws 2` command is unchanged.

### 6.1 Docks, panels, layer surfaces, override-redirect, sticky

Everything above governs *regular windows* — toplevels with workspace
membership.  Chrome is not a workspace citizen.  Four kinds sit
outside the workspace system entirely, and the rules say two things
about each: which output they are on, and when they are visible.

- **Layer surfaces** (the Wayland layer-shell mechanism; the X11
  analogue is a dock-type window, below).  Compositor-level chrome —
  docks, panels, wallpapers, notification shells — bound at creation
  to one layer of **exactly one output** (§5).  Output: fixed at bind
  time; it never follows a workspace and can only change by destroy +
  rebind.  Visible: whenever their output exists and they are mapped —
  on **every** workspace that output shows.  They carry an exclusive
  zone that shrinks the area regular windows arrange in; arrange
  (§7) never sees them.
- **Docks and panels** — the common case of the above.  Wayland: layer
  surfaces on the top/bottom layer.  X11: `_NET_WM_WINDOW_TYPE_DOCK`
  windows — managed, never tiled, positioned by the DE, and mapped
  across all workspaces of their output.
- **Override-redirect windows** (X11 only): menus, tooltips, combobox
  dropdowns — mapped and unmapped without WM involvement; oriel
  reports map/unmap and nothing else.  They have no role, no
  workspace, and never receive keyboard focus.  Output: the output
  their geometry currently intersects (recomputed on move, with
  `surface.output` signals); visible while mapped, regardless of which
  workspace is shown.  The Wayland counterpart of chrome that ignores
  workspaces is the **popup**: a child of its parent surface, on the
  parent's output, visible only while the parent is visible and its
  grab is alive.
- **Sticky windows**: toplevels that skip workspace scoping —
  `oriel_surface_workspace(sf)` returns NULL, their output is fixed,
  and they render on **every workspace shown on that output**
  (X11 `_NET_WM_STATE_STICKY`; there is no xdg-shell sticky — a
  Wayland DE wanting the behaviour uses a layer surface).

The unifying rule, worth restating: for all four kinds
`oriel_surface_workspace(sf)` is NULL — `surface.output` is their only
placement axis, and visibility is governed by the output (and, for
popups, the parent), never by a workspace.  Sticky is the odd one out
in that it keeps its toplevel role: a DE's arrange may tile around it
but must not count it as a workspace member.

## 7. Custom layouts and workspace models

**Status: LANDED** — oriel_layout_impl (name + two-phase arrange),
oriel_session_register_layout/oriel_session_layout (per session, no
global registry; the built-ins resolve by name:
master-stack/bsp/columns/rows/fibonacci/floating as oriel_layout_*
impls), params.impl pinned per workspace state, and
oriel_workspace_impl (the tiled() predicate: what "tiled for this
workspace" means — NULL = the default per-output model).
oriel_session_arrange uses a pinned impl two-phase and consults the
model for the surface set.  Proven by examples/custom_layout.c: a
"deck" layout + a "show-minimized" model, driving the REAL headless
compositor with toolkit windows, public headers only, verifying what
it got (exit 0/1); break attempts: without the impl wiring the deck
checks fail, without the model wiring the minimized-window check
fails.  The "shown on an output" half of the workspace model stays
with the §6.1 chrome work.

`layout.h` keeps the pure functions (`oriel_layout_arrange`,
`oriel_hint_apply`, the fib/bsp splitters, `oriel_layout_params`) —
they are already object-free.  What changes is how a session selects
one: today `oriel_layout_params.kind` is a closed enum plus
`oriel_layout_cycle_kind()`, so a DE cannot add a layout.  After:

```c
typedef struct oriel_layout_impl {
    const char *name;                       /* "fib", "bsp", "deck", ... */
    /* Returns the number of tiles written (or needed, see §1 item 4). */
    size_t (*arrange)(oriel_layout_surf *surfs, size_t n,
                      const oriel_layout_params *p, oriel_rect area,
                      oriel_tile *tiles, size_t max_tiles);
} oriel_layout_impl;

/* Built-ins are oriel_layout_fib / _bsp / _stacking / ... .  A DE's
   own impl lives in ITS translation unit and is registered per
   session — no global registry, no dlopen, no ABI surface for layout
   plugins (that can come later on top). */
const oriel_layout_impl *oriel_session_layout(oriel_session *s,
                                              const char *name);
bool oriel_session_register_layout(oriel_session *s,
                                    const oriel_layout_impl *impl);
```

`oriel_layout_params` gains `const oriel_layout_impl *impl` (NULL =
use `kind` for the built-ins), and `oriel_session_arrange` (the
renamed `oriel_arrange_session`, now returning `bool`) uses the
registered impl.  Workspace models: the same pattern with
`oriel_workspace_impl` (what "shown on an output" and "tiled" mean
per workspace), defaulting to the current per-output model; orion
and Eos keep the default, and the vtable contract is marked as the
place for DE-specific models.

## 8. What changes in orion and Eos

Both examples already build on public headers only, so the port is
mechanical:

**orion** (examples/orion/orion.c):
- `oriel_session_add_handler(o.s, orion_on_event, &o)` (line 536) →
  an `oriel_listener` stored in `struct orion`, added via
  `oriel_session_add_listener`, removed in shutdown.
- Destroy paths: orion keeps a `client_win` map keyed by surface; it
  adds a `surface.destroy` listener instead of reacting to close
  events only.
- `surfs[64]` stack array (line 66) → the two-phase arrange
  (`NULL`-tiles query, then an owned vector).
- `oriel_layout_set_mfact/nmaster/cycle_kind` and the config loop
  (line 465) switch from the enum to registered impl names;
  `NWORKSPACES` (line 42) unchanged — count-based workspace creation
  stays.
- `oriel_x11_gpu_finish()` / `oriel_x11_drag_active()` calls gain the
  backend argument.
- orion's accept-everything policy becomes a
  `ORIEL_EV_SURFACE_REQUEST` handler that grants all six kinds — and
  can finally *refuse* while a move/resize grab is active, the veto
  path this section exists for.

**Eos** (examples/desktop/eos.c):
- Same listener + arrange changes; `oriel_session_set_workspace_count`
  (line 565) gets its return value checked.
- Notification and tray bookkeeping moves from event-scanning to
  `oriel_notification.destroy` / `oriel_tray_icon` destroy signals,
  deleting its own re-scan loops.
- Eos's taskbar answers MINIMIZE requests itself — today it cannot
  intercept them.

No private headers appear or disappear — neither example uses any
today, which is what makes the exit gate ("ported with no private
headers") already half-true; the port keeps it that way.

## 9. Every public function that changes or goes away

Unchanged unless listed: `buffer.h`, `list.h`, `map.h`, `loop.h`,
`log.h`, `util.h`, `version.h`, `config.h`, `drag.h`, `event.h` (the
event struct stays; lifecycle moves to signals — new `ORIEL_EV_*`
values are only appended, never renumbered; `ORIEL_EV_SURFACE_REQUEST`
and `ORIEL_EV_SESSION_REQUEST` are added), `wayland.h` (all
per-connection today), and the pure parts
of `render.h` (pixbuf ops, blits, damage, fills, colors).

### Removed (replaced)

| Function (header) | Replaced by |
| --- | --- |
| `oriel_session_add_handler` (session.h) | `oriel_session_add_listener` + `oriel_session_remove_listener` |
| `oriel_surface_send_to_workspace` (session.h) | `oriel_surface_set_workspace` |
| `oriel_session_show_workspace` (session.h) | `oriel_output_show_workspace` on the output (or all outputs) |
| `oriel_x11_tray_handle_event` (x11.h) | internal routing (the backend dispatches once attached) |
| `oriel_x11_clip_handle_event` (x11.h) | internal routing |
| `oriel_x11_dnd_handle_event` (x11.h) | internal routing |
| `oriel_x11_font_init` (x11.h) | `oriel_x11_font_available(x)` probe |
| `oriel_gpu_begin` / `oriel_gpu_end` (render.h) | `oriel_gpu_begin(g, hint)` on an `oriel_gpu` from `oriel_x11_gpu(x)` |
| `oriel_text_width`, `oriel_text_height`, `oriel_draw_text`, `oriel_text_width_scaled`, `oriel_draw_text_scaled` (render.h) | `oriel_font` object variants (`oriel_font_text_width(font, s)`, ...) |

### Signature changes (same name)

| Function | Change |
| --- | --- |
| `oriel_x11_drag_active` (x11.h) | gains `const oriel_x11 *x` |
| `oriel_x11_gpu_finish` (x11.h) | gains `oriel_x11 *x` |
| `oriel_x11_close` (x11.h) | returns `bool`; valid attached or detached (detaches first — §2.5) |
| `oriel_gpu_available`, `oriel_gpu_tex_upload`, `oriel_gpu_tex_destroy`, `oriel_gpu_tex_cache_put/get/drop`, `oriel_gpu_draw_tex` (render.h) | first parameter becomes `oriel_gpu *g` (cache keys stay `surface_id`) |
| `oriel_surface_set_output`, `oriel_surface_output`, `oriel_surface_set_geometry`, `oriel_surface_close`, `oriel_surface_kill` (session.h) | session parameter dropped (membership via the object) |
| `oriel_surface_workspace` (session.h) | returns `oriel_workspace *`, not `int` |
| `oriel_output_visible_workspace` (session.h) | returns `oriel_workspace *` |
| `oriel_output_show_workspace` (session.h) | takes `oriel_workspace *`, not `int`; enforces the at-most-one-output rule (§6) |
| `oriel_session_workspace` (session.h) | returns `oriel_workspace *` (same lookup, new type) |
| `oriel_session_set_workspace_count`, `oriel_arrange_session` (session.h) | return `bool`; arrange renamed `oriel_session_arrange` |
| `oriel_layout_arrange` (layout.h) | two-phase: `tiles == NULL, max_tiles == 0` returns the needed count |
| `oriel_layout_set_mfact/nmaster/cycle_kind`, `oriel_layout_name` (layout.h) | operate on params with `impl` (see §7); cycle walks registered impls |
| `oriel_x11_tray_new`, `oriel_x11_clip_new`, `oriel_x11_dnd_ctx_new` (x11.h) | emit `destroy` signals; `*_destroy` documented as emit-then-deferred-free (§2.4) |
| `oriel_seat_open`, `oriel_comp_new` | unchanged signatures, but emit object signals and accept multiple instances (no globals behind) |

### Added

The signal core (`oriel_signal_add/remove/emit` with the §2.3
semantics, `oriel_listener`), `oriel_session_add_listener` /
`remove_listener`, `oriel_session_register_layout` /
`oriel_session_layout`, `oriel_x11_gpu`, `oriel_font*`,
`oriel_workspace_impl`, the grant setters of §4
(`oriel_surface_set_fullscreen / set_maximized / set_minimized`),
the membership accessors of §6 (`oriel_workspace_visible_on`, ...),
the compositor objects of §5 (`oriel_toplevel`, `oriel_popup`,
`oriel_layer_surface`, `oriel_surface_set_input_region`,
`oriel_seat_set_focus_filter`, `oriel_output_commit`), and
destroy/map/unmap/frame signal accessors on every object
(`oriel_surface_destroy_signal(sf)` style; the destroy half has landed
for surface, output, workspace, session, `oriel_x11`, tray, clip, DND,
`oriel_comp`, `oriel_wl_conn`, seat, notify center and IPC server,
plus `oriel_object_type_name`).  `x11.h`'s
`*_handle_event_raw` entry points stay exported for test harnesses
but move behind the `ORIEL_EXPERIMENTAL` section marker used for ABI
review.

## 10. What this document does not decide

- Symbol visibility/soname policy and the ABI-check CI job (a separate
  follow-up; the symbol list falls out of §9 mechanically).
- The reference-doc format (doc-comments plus a generated index; the
  fuzzer harnesses are listed in the Roadmap itself).
- Whether signals get a `disconnect_all` convenience — deferred until a
  DE asks for it.
- The Phase 4 vtable's exact member list (§5 fixes its shape and its
  non-installed status; the members are Phase 4 work).

## 11. Sequencing when implementation starts

1. **Done.**  `oriel_signal` / `oriel_listener` core
   (include/oriel/signal.h, src/core/signal.c), landed with the full
   §2.3 emission suite in `test_signal` (tests/test_core.c): removal of
   self, of the next listener, of an already-run listener, additions
   during emission, and nested emission — including nested emission
   freeing the outer walk's listener, with freed listeners under ASan.
   No other API changes.
2. Session listeners replace the handler array; destroy signals on
   surfaces, outputs, workspaces; the §2.4 dispatch context and
   graveyard, with re-entrancy tests driven by hand-rolled
   `oriel_session_dispatch` (no loop, as required); port orion + Eos;
   e2e green.
3. Singletons → members (§3.1: SHM, drag, decorations, SEAT, g_dev,
   OPAQUE_WINS, the texture cache, loop ids; the trap-stack fix for
   `g_redirect_failed`); the e2e gains a two-backend test.
4. Request events (§4) with their backend mappings; error returns;
   the membership rules of §6; custom layouts.  Each step lands as its
   own commit with the coverage floor ratcheted, per the CI gate.
5. The compositor object model of §5 (roles, map/unmap, frames, input
   filtering) lands after 2–4 so it is born with signals, deferral
   and requests already in place; the Phase 4 vtable ports the two
   backends onto it last.
