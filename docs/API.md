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
claims against the tree: the three singletons are `SEAT`
(src/backend/wayland/seat.c:141), `SHM` (src/backend/x11/x11.c:473)
and `g_dev` (src/backend/wayland/server_inputdev.c:37); the fixed
limits are `handlers[16]` (src/wm/session_priv.h:77),
`ORIEL_IPC_MAX_CLIENTS 16` (src/wm/ipc.c:25), `ORIEL_LAYOUT_MAX_TILED 64`
(src/wm/layout.c:16) with the `cands[64]` / `surfs[64]` / `tiles[64]`
stack arrays (src/wm/session.c:392, 531-532), and the fixed workspace
array (src/wm/session_priv.h:67-68).

---

## 1. What is wrong today

Oriel works — the e2e suites prove the paths — but the shape of the
public API makes some DEs impossible and some crashes likely:

1. **One shot at events, no way out.** `oriel_session_add_handler()`
   appends into a fixed 16-slot array with no removal and silently
   drops the 17th (src/wm/session.c:84-91).  A DE cannot unregister a
   listener, cannot know whether it consumed the event before or after
   another handler, and gets no notification when an object it holds a
   pointer to is destroyed.  Every DE-level structure keyed on a
   surface pointer is one close event away from a dangling pointer.
2. **No destroy notifications.**  Surfaces, outputs, workspaces, tray
   icons, compositor clients appear and vanish with only an event
   enum, and several removals emit nothing at all (e.g. an X11 client
   destroying its window unlinks the surface without an event a DE
   could catch to free its own bookkeeping).
3. **Globals that break the second instance.**  A library user opening
   two `oriel_x11` backends (two displays, or a test harness plus a
   real one) shares one MIT-SHM segment (`SHM`), one GPU context and
   one embedded font.  Two Wayland compositors in one process would
   fight over `SEAT` and `g_dev`.  Half of our own Xvfb tests exist
   because of this: a second client has to be a *process*.
4. **Fixed limits that fail silently.**  The 17th IPC connection is
   dropped, the 65th tiled window is skipped by the arrange loop, and
   the workspace count is a fixed array — a DE cannot grow it at
   runtime without rebuilding the session.
5. **Abort instead of errors.**  `oriel_xmalloc` aborts the process on
   OOM; several public functions return `void` for operations that
   can fail (`oriel_arrange_session`, `oriel_surface_set_geometry`,
   ...), forcing callers to guess.
6. **Membership by integer.**  A surface's output and workspace are
   `uint32_t`/`int` lookups through the session
   (`oriel_surface_output(s, sf)`, `oriel_surface_workspace(sf)`),
   so ownership relations are implicit and unobservable; a DE cannot
   ask "which workspace is on this output" without arithmetic on
   indices that the library renumbers under it.

## 2. The object model

### 2.1 One base, signals built in

Every long-lived library object (session, output, surface, workspace,
backend, seat, compositor, compositor-client, tray, tray icon, dnd
context, clipboard manager, notification center, gpu, font) embeds the
same two-field header:

```c
typedef struct oriel_object {
    const struct oriel_object_type *type;   /* identity + destroy fn */
    oriel_signal                    destroy;
} oriel_object;
```

`oriel_signal` is the intrusive doubly-linked list known from
libwayland/wlroots (`struct wl_signal`): a `oriel_listener` embeds the
link, so *the listener is owned by its embedding struct* and removal is
O(1) with no allocation:

```c
typedef struct oriel_listener {
    oriel_list_link link;
    void (*notify)(oriel_listener *l, void *data);
} oriel_listener;

void oriel_signal_init(oriel_signal *sig);
void oriel_signal_add(oriel_signal *sig, oriel_listener *l);
void oriel_signal_emit(oriel_signal *sig, void *data);   /* safe to
    add/remove listeners during emission; see 2.4 */
```

Why a wl_signal clone and not a callback array: it gives removal,
multi-subscriber ordering (registration order), zero allocations, and —
the property Phase 1 actually needs — **safe mutation during
emission**, which is exactly what "destroying objects inside
callbacks" reduces to.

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

`add_listener` returns the (caller-embedded or library-owned) listener
so removal is always possible; `remove` is idempotent.  The
`handlers[16]` cap disappears — listeners are a list, not an array.
The "consumed" semantics of the current dispatch (first handler
returning `true` stops the chain, src/wm/session.c:96-98) is kept,
because orion's single handler depends on it.

### 2.3 Destroy signals on every object

`obj->destroy` is emitted **before** any field of the object is
touched by teardown, and before the memory is freed.  Listeners
receive the object pointer; they must not call any object method
except reads.  Every object that can outlive a callback gets one:

| Object | Signal fires when |
| --- | --- |
| `oriel_surface` | the client window/buffer goes away, `oriel_surface_close/kill` takes effect, or the session is destroyed |
| `oriel_output` | RandR/Wayland output disappears, or session destroyed |
| `oriel_workspace` | `oriel_session_set_workspace_count` shrinks it, or session destroyed |
| `oriel_x11`, backend sub-objects (tray, clip, dnd, font, gpu) | their `*_destroy`/`*_close` runs |
| `oriel_comp`, `oriel_comp_client` | compositor destroyed / client disconnected |
| `oriel_seat` | `oriel_seat_close` |
| `oriel_notification` | closed, expired, or the center is destroyed |

On `oriel_session_destroy` the session first emits `destroy` on every
child (surfaces, outputs, workspaces, backends) in reverse creation
order, then frees.  That ordering guarantees a DE's per-surface
bookkeeping — freed inside the destroy listener — never dangles.

### 2.4 Re-entrancy: destroying objects inside callbacks

Two distinct hazards, two rules:

1. **Removing a listener / destroying a *different* object inside a
   callback.**  Emission walks the link list; `oriel_signal_add` /
   `oriel_list_unlink` during the walk are safe by construction
   (wl_signal semantics: the cursor holds a pointer to the *previous*
   link, so removing the link you are standing on is safe).
2. **Destroying the *emitting* object inside its own callback.**
   Forbidden by contract and unnecessary: destroy signals exist so
   that a DE can clean up *its own* state; the *owner* frees the
   object after emission completes.  `oriel_surface_close()` (and
   every teardown entry point) becomes: emit `destroy`, then unlink
   from parents, then free — and `oriel_session_dispatch` wraps the
   handler loop so a `true` (consumed) return cannot be followed by
   calls into a surface a later handler already destroyed.  The
   session keeps a tombstone flag per dispatch: a surface destroyed
   during a dispatch is unlinked immediately (so no later handler sees
   it through iteration helpers) but its memory is freed in a
   `oriel_loop_add_idle` cleanup, never while its own signal is still
   being emitted.

The `oriel_loop` already guarantees the corresponding property for its
callbacks (a timer may delete itself); the object model extends the
same discipline to object lifetimes.

### 2.5 Ownership and lifetimes (the table)

Parent owns child; destroying a parent destroys all children (destroy
signals fire first).  Callers never free library memory except through
the documented destructor.

| You create | You own | Released by |
| --- | --- | --- |
| `oriel_session_new()` | the session and, transitively, everything attached | `oriel_session_destroy()` |
| `oriel_x11_open()` | the backend | `oriel_x11_close()` |
| `oriel_x11_attach(x, s)` | **the session** (attachment is ownership transfer of the backend into the session graph) | `oriel_session_destroy()` or `oriel_x11_detach()` |
| `oriel_x11_tray_new/clip_new` before attach | the caller | `*_destroy()`, or the backend on close |
| `oriel_x11_font_open()` | caller | `oriel_x11_font_close()` |
| `oriel_comp_new()` | the compositor (its clients are owned by the wire) | `oriel_comp_destroy()` |
| `oriel_seat_open(s)` | the session | `oriel_seat_close()` |
| `oriel_notify_new(s)` | the session | `oriel_notify_destroy()` |
| `oriel_x11_capture*()` return value | caller (a `oriel_pixel_buffer*`) | `oriel_pixbuf_destroy()` |
| `oriel_gpu_tex_upload` return | caller | `oriel_gpu_tex_destroy()` |
| DND_DATA/notify event payloads | the library, valid only inside the callback | — (copy if kept) |

The one deliberate exception stays: `log` level/sink is process-wide
(the WM is a process, not a library instance — `oriel_log_set_sink`
remains global and documented as such).

## 3. Singletons removed, instance state kept

- `SHM` (x11.c:473) becomes `x->shm` — a member of `oriel_x11`; two
  backends get two segments.
- `SEAT` (wayland/seat.c:141) becomes a heap `wl_seat_ctx` owned by the
  compositor connection; two compositors in one process work (our own
  test suite finally can).
- `g_dev` (wayland/server_inputdev.c:37) becomes `comp->inputdev`.
- The render-side globals follow: the GPU context behind
  `oriel_gpu_begin/end` and the texture cache keyed by `surface_id`
  move into an `oriel_gpu` object obtained from the backend
  (`oriel_x11_gpu(x)`); the embedded bitmap font behind
  `oriel_text_width/height/draw_text` becomes a lazily created
  `oriel_font` owned by the `oriel_gpu`'s backend (see §6 render
  table).

`oriel_x11_gpu_finish()` and `oriel_x11_drag_active()` — which take no
argument today and can only refer to globals — take the backend.

## 4. Fixed limits removed

- `handlers[16]` → listener list (§2.2).  No cap.
- `ORIEL_IPC_MAX_CLIENTS 16` (ipc.c:25) → dynamic per-server client
  list on `oriel_list`; the listen backlog stays the kernel's.
- `ORIEL_LAYOUT_MAX_TILED 64` and the `surfs[64]/tiles[64]/cands[64]`
  stack arrays (layout.c:16, session.c:392, 531-532) → the layout API
  becomes two-phase: `oriel_layout_arrange()` returns the number of
  tiles it needs when passed `NULL tiles`, and the session's arrange
  keeps an owned, growing `oriel_tile` vector.
- Fixed `workspaces[]` + `nworkspaces` (session_priv.h:67-68) → an
  `oriel_list` of `oriel_workspace` objects; growing emits
  `workspace` create signals, shrinking emits destroy signals so DEs
  can move windows off the doomed workspace first (the current code
  silently renumbered).

## 5. Error returns

Policy: **public functions never abort and never silently ignore.**

- Every fallible public function returns `bool` or an object pointer
  (`NULL` = failure, reason logged through `oriel_log`), or `size_t`
  with `SIZE_MAX` as the error value where a count is natural.
  `void` remains only for functions that genuinely cannot fail
  (accessors, `oriel_buffer_reset`).
- `oriel_xmalloc/xcalloc/xstrdup` stay in `util.h` but are documented
  as "aborts on OOM; for DE-internal setup code".  Library internals
  stop using them on request paths: clipboard adoption, DND fetches
  and layout allocation switch to checked allocation so a hostile peer
  cannot abort the compositor by requesting a 2 GiB transfer (the
  8 MiB caps from the transfer tests already bound the worst case;
  the allocation itself must still be checked).
- New calls that were silent no-ops gain returns:
  `oriel_session_set_workspace_count` → `bool`,
  `oriel_arrange_session` → `bool`,
  `oriel_session_add_listener` → `oriel_listener *` (NULL = full/args).

## 6. Explicit membership

A surface knows its output; an output knows its workspace.  Membership
changes are operations on the child, emit signals, and take no
session argument (the session is reachable through the object graph):

```c
oriel_output    *oriel_surface_output(oriel_surface *sf);        /* was (s, sf) */
oriel_workspace *oriel_surface_workspace(oriel_surface *sf);     /* was int */
bool  oriel_surface_set_output(oriel_surface *sf, oriel_output *o);
bool  oriel_surface_set_workspace(oriel_surface *sf,
                                   oriel_workspace *ws);          /* was send_to_workspace(s, sf, idx) */
oriel_workspace *oriel_output_visible_workspace(oriel_output *o); /* was int */
void  oriel_output_show_workspace(oriel_output *o, oriel_workspace *ws);
```

Signals: `surface.output`, `surface.workspace`, `output.workspace`
carry the old and new parent.  `oriel_session_find_surface/at`,
iteration helpers and `oriel_session_surface_count` stay as they are;
the id-keyed lookups keep working for IPC-style callers.

Workspaces become full objects with their own identity (stable across
reordering, because the DE holds pointers, not indices).  orion's
`ws 2` IPC switches from "index 2" to
`oriel_session_find_workspace(s, 2)` — same command, no visible
change.

## 7. Custom layouts and workspace models

`layout.h` keeps the pure functions (`oriel_layout_arrange`,
`oriel_hint_apply`, the fib/bsp splitters, `oriel_layout_params`) —
they are already object-free.  What changes is how a session selects
one: today `oriel_layout_params.kind` is a closed enum plus
`oriel_layout_cycle_kind()`, so a DE cannot add a layout.  After:

```c
typedef struct oriel_layout_impl {
    const char *name;                       /* "fib", "bsp", "deck", ... */
    /* Returns the number of tiles written (or needed, see §4). */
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
renamed `oriel_arrange_session`, now returning bool) uses the
registered impl.  Workspace models: the same pattern with
`oriel_workspace_impl` (what "shown on an output" and "tiled"
mean per workspace), defaulting to the current per-output model;
orion and Eos keep the default, and the doc marks the vtable contract
as the place for DE-specific models.

## 8. What changes in orion and Eos

Both examples already build on public headers only, so the port is
mechanical:

**orion** (examples/orion/orion.c):
- `oriel_session_add_handler(o.s, orion_on_event, &o)` (line 536) →
  `oriel_listener` stored in `struct orion`, added via
  `oriel_session_add_listener`, removed in shutdown.
- The destroy paths: orion keeps a `client_win` map keyed by surface;
  it adds a `surface.destroy` listener instead of reacting to close
  events only.
- `surfs[64]` stack array (line 66) → the two-phase arrange
  (`NULL`-tiles query, then an owned vector).
- `oriel_layout_set_mfact/nmaster/cycle_kind` and the config loop
  (line 465) switch from the enum to registered impl names;
  `NWORKSPACES` (line 42) unchanged — count-based workspace creation
  stays.
- `oriel_x11_gpu_finish()` / `oriel_x11_drag_active()` calls gain the
  backend argument.

**Eos** (examples/desktop/eos.c):
- Same listener + arrange changes; `oriel_session_set_workspace_count`
  (line 565) gets its return value checked.
- Eos's notification and tray bookkeeping moves from event-scanning to
  `oriel_notification.destroy` / `oriel_tray_icon` destroy signals,
  deleting its own re-scan loops.

No private headers appear or disappear — neither example uses any
today, which is what makes the exit gate ("ported with no private
headers") already half-true; the port keeps it that way.

## 9. Every public function that changes or goes away

Unchanged unless listed: `buffer.h`, `list.h`, `map.h`, `loop.h`,
`log.h`, `util.h`, `version.h`, `config.h`, `drag.h`, `event.h` (the
event struct stays; object lifecycle moves to signals — new
`ORIEL_EV_*` values are only added, never renumbered),
`wayland.h` (all per-connection today), and the pure parts of
`render.h` (pixbuf ops, blits, damage, fills, colors).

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
| `oriel_gpu_available`, `oriel_gpu_tex_upload`, `oriel_gpu_tex_destroy`, `oriel_gpu_tex_cache_put/get/drop`, `oriel_gpu_draw_tex` (render.h) | first parameter becomes `oriel_gpu *g` (cache keys stay `surface_id`) |
| `oriel_surface_set_output`, `oriel_surface_output`, `oriel_surface_set_geometry`, `oriel_surface_close`, `oriel_surface_kill` (session.h) | session parameter dropped (membership via the object) |
| `oriel_surface_workspace` (session.h) | returns `oriel_workspace *`, not `int` |
| `oriel_output_visible_workspace` (session.h) | returns `oriel_workspace *` |
| `oriel_output_show_workspace` (session.h) | takes `oriel_workspace *`, not `int` |
| `oriel_session_workspace` (session.h) | returns `oriel_workspace *` (same lookup, new type) |
| `oriel_session_set_workspace_count`, `oriel_arrange_session` (session.h) | return `bool`; arrange renamed `oriel_session_arrange` |
| `oriel_layout_arrange` (layout.h) | two-phase: `tiles == NULL, max_tiles == 0` returns the needed count |
| `oriel_layout_set_mfact/nmaster/cycle_kind`, `oriel_layout_name` (layout.h) | operate on params with `impl` (see §7); cycle walks registered impls |
| `oriel_x11_tray_new`, `oriel_x11_clip_new`, `oriel_x11_dnd_ctx_new` (x11.h) | emit `destroy` signals; `*_destroy` documented as emit-then-free |
| `oriel_seat_open`, `oriel_comp_new` | unchanged signatures, but emit object signals and accept multiple instances (no globals behind) |

### Added

`oriel_object`/`oriel_signal`/`oriel_listener` core
(add/remove/emit), `oriel_session_add_listener`/`remove_listener`,
`oriel_session_register_layout`, `oriel_session_layout`,
`oriel_x11_gpu`, `oriel_font*`, `oriel_workspace_impl`,
destroy-signal accessors on every object
(`oriel_surface_destroy_signal(sf)` style), and the membership setters
of §6.  `x11.h`'s `*_handle_event_raw` entry points stay exported for
test harnesses but move behind the `ORIEL_EXPERIMENTAL` section
marker used for ABI review.

## 10. What this document does NOT decide

- Symbol visibility/soname policy and the ABI-check CI job (separate
  follow-up; the symbol list falls out of §9 mechanically).
- The reference-doc format (the plan is doc-comments plus a generated
  index; the fuzzer harnesses are listed in the Roadmap itself).
- Whether signals get a `disconnect_all` convenience — deferred until a
  DE asks for it.

## 11. Sequencing when implementation starts

1. `oriel_signal`/`oriel_listener` core + tests (no behaviour change).
2. Session listeners replace the handler array; destroy signals on
   surfaces/outputs/workspaces; port orion+Eos; e2e green.
3. Singletons → members (`SHM`, `SEAT`, `g_dev`, gpu, font); the e2e
   gains a two-backend test.
4. Limits → lists/vectors; error returns; membership API; custom
   layouts.  Each step lands as its own commit with the coverage floor
   ratcheted, per the CI gate.
