/* Session model implementation — see include/oriel/session.h.
 *
 * The session is the backend-neutral world model.  The X11 backend fills
 * it with real windows/outputs; the NONE backend keeps it purely in
 * memory (used by unit tests and headless tools).
 */
#include "oriel/session.h"

#include <stdlib.h>
#include <string.h>

#include "oriel/util.h"
#include "oriel/log.h"

#include "session_priv.h"
#include "session_int.h"   /* backend-facing constructors (early: destroy uses them) */

/* ---- the DE's event listeners (§2.2) ---------------------------------------- */

/* One heap wrapper per oriel_session_add_listener, adapting the
 * (session, event, ud) -> bool handler shape onto oriel_listener's
 * notify.  Freed by oriel_session_remove_listener, and together with
 * the session at teardown; removal during a dispatch is §2.3-safe. */
struct session_listener {
    oriel_listener        l;
    oriel_event_handler_t  h;
    void                 *ud;
};

/* What oriel_session_dispatch hands each notify: the event plus the
 * consume latch of THIS emission (a handler returning true sets it,
 * ending the chain).  One per dispatch frame, so nested dispatches
 * cannot leak into each other. */
struct dispatch_frame {
    oriel_session *s;
    oriel_event   *ev;
    bool           consumed;
};

static void session_listener_notify(oriel_listener *l, void *data)
{
    struct session_listener *w = oriel_list_entry(l, struct session_listener, l);
    struct dispatch_frame *f = data;

    if (w->h(f->s, f->ev, w->ud))
        f->consumed = true;   /* latch: later listeners are skipped */
}

/* ---- §2.4: dispatch context + graveyard ------------------------------------- */

static void ctx_enter(oriel_dispatch_ctx *ctx)
{
    ctx->depth++;
}

/* The outermost callback returns: free everything destroyed while the
 * depth was > 0, in destroy order.  Frees emit nothing, so the flush
 * cannot re-enter.  The session itself is always queued LAST: after it
 * is freed the graveyard head (inside it) is gone, so the loop stops
 * there. */
static void ctx_leave(oriel_dispatch_ctx *ctx)
{
    if (--ctx->depth > 0)
        return;
    /* terminal is read BEFORE any free: freeing the terminal grave
     * frees the object the ctx lives in (the session), and the loop
     * must not touch ctx again afterwards. */
    oriel_grave *terminal = ctx->terminal;
    while (!oriel_list_empty(&ctx->graveyard)) {
        oriel_grave *g = oriel_list_entry(ctx->graveyard.next,
                                          oriel_grave, link);
        oriel_list_unlink(&g->link);
        g->free_fn(g->obj);
        if (g == terminal)
            return;   /* the ctx's owner was the last grave: the
                         graveyard lived inside it */
    }
}

/* Queue obj on the graveyard instead of freeing it now. */
static void ctx_queue(oriel_dispatch_ctx *ctx, void *obj,
                      oriel_grave *grave, void (*free_fn)(void *))
{
    grave->obj = obj;
    grave->free_fn = free_fn;
    oriel_list_append(&ctx->graveyard, &grave->link);
}

/* ---- §2.1: the object base --------------------------------------------- */

static void surface_free(void *p)   { free(p); }
static void output_free(void *p)   { free(p); }
static void workspace_free(void *p) { free(p); }
static void session_free(void *p);

static const oriel_object_type surface_type =
    { "oriel_surface", surface_free };
static const oriel_object_type output_type =
    { "oriel_output", output_free };
static const oriel_object_type workspace_type =
    { "oriel_workspace", workspace_free };
static const oriel_object_type session_type =
    { "oriel_session", session_free };

__attribute__((visibility("hidden"))) void oriel_object_init(oriel_object *o, const oriel_object_type *type,
                       oriel_dispatch_ctx *owner)
{
    o->type = type;
    o->owner = owner;
    oriel_signal_init(&o->destroy);
    o->tombstoned = false;
}

__attribute__((visibility("hidden"))) void oriel_object_begin_destroy(oriel_object *o)
{
    if (!o || o->tombstoned) return;
    o->tombstoned = true;   /* re-entrant destroy is a no-op */
    oriel_signal_emit(&o->destroy, o);
}

__attribute__((visibility("hidden"))) void oriel_object_release(oriel_object *o, oriel_grave *grave)
{
    if (!o || !o->type) return;
    oriel_dispatch_ctx *ctx = o->owner;
    if (!ctx) {                      /* standalone: synchronous (§2.4) */
        o->type->free_(o);
        return;
    }
    ctx_enter(ctx);
    if (ctx->depth > 1)
        ctx_queue(ctx, o, grave, o->type->free_);
    else
        o->type->free_(o);
    ctx_leave(ctx);
}

__attribute__((visibility("hidden"))) void oriel_object_destroy(oriel_object *o, oriel_grave *grave)
{
    oriel_object_begin_destroy(o);
    oriel_object_release(o, grave);
}

const char *oriel_object_type_name(const oriel_object *o)
{
    return (o && o->type) ? o->type->name : NULL;
}

/* ---- lifecycle ------------------------------------------------------------ */

/* Destroy one workspace: signal while intact, then free — deferred to
 * the graveyard when a callback is running (§2.4).  Used by
 * set_workspace_count shrink and session teardown. */
static void workspace_destroy(oriel_session *s, oriel_workspace *ws)
{
    if (!s || !ws) return;
    oriel_object_destroy(&ws->obj, &ws->grave);
}

static oriel_workspace *workspace_new(int idx)
{
    oriel_workspace *ws = oriel_xcalloc(1, sizeof(*ws));
    ws->session = NULL;
    ws->idx = idx;
    (void)idx;
    oriel_object_init(&ws->obj, &workspace_type, NULL); /* owner set
        by the session loop right after (session_priv/session.c) */
    ws->state.layout = ORIEL_LAYOUT_MASTER_STACK;
    ws->state.mfact = 0.55f;
    ws->state.nmaster = 1;
    ws->state.gaps = 0;
    return ws;
}

oriel_session *oriel_session_new(oriel_backend_kind backend)
{
    oriel_session *s = oriel_xcalloc(1, sizeof(*s));

    if (backend == ORIEL_BACKEND_AUTO) {
        /* X11-first policy: try X11, then Wayland, then headless. */
        const char *xd = getenv("DISPLAY");
        const char *wd = getenv("WAYLAND_DISPLAY");
        if (xd && *xd)
            backend = ORIEL_BACKEND_X11;
        else if (wd && *wd)
            backend = ORIEL_BACKEND_WAYLAND;
        else {
            oriel_info("session: no DISPLAY/WAYLAND_DISPLAY; headless session");
            backend = ORIEL_BACKEND_NONE;
        }
    }
    s->backend = backend;
    s->loop = oriel_loop_new();
    oriel_list_init(&s->outputs);
    oriel_list_init(&s->surfaces);
    oriel_signal_init(&s->listeners);
    oriel_object_init(&s->obj, &session_type, &s->ctx);
    s->ctx.terminal = &s->grave;
    oriel_list_init(&s->ctx.graveyard);
    s->by_id = oriel_map_new(ORIEL_MAP_U64);
    s->nworkspaces = 9;
    s->workspaces = oriel_xcalloc((size_t)s->nworkspaces,
                                  sizeof(oriel_workspace *));
    for (int i = 0; i < s->nworkspaces; i++) {
        s->workspaces[i] = workspace_new(i);
        s->workspaces[i]->session = s;
        s->workspaces[i]->obj.owner = &s->ctx;
    }
    s->next_surface_id = 1;
    return s;
}

static void session_free(void *p);

void oriel_session_destroy(oriel_session *s)
{
    if (!s || s->obj.tombstoned) return;
    s->obj.tombstoned = true;    /* reentrant destroy is a no-op */
    /* Let the backend unhook from the loop while it is still alive. */
    if (s->backend_teardown)
        s->backend_teardown(s);
    /* Teardown ran: no more backend pushes from commit paths below. */
    s->backend_ops = NULL;

    /* §2.5: the session's own signal fires while every child is still
     * intact; then children are destroyed one by one, each firing its
     * own destroy signal while IT is intact.  All of it — children in
     * destroy order, then the session itself last — is freed by the
     * flush when the outermost callback returns (§2.4): a DE may call
     * this from inside any handler. */
    ctx_enter(&s->ctx);
    oriel_signal_emit(&s->obj.destroy, s);

    oriel_list_link *p, *tmp;
    oriel_list_foreach_safe(&s->surfaces, p, tmp) {
        oriel_surface *sf = oriel_list_entry(p, oriel_surface, link);
        oriel_session_remove_surface(s, sf);
    }
    oriel_list_foreach_safe(&s->outputs, p, tmp) {
        oriel_output *o = oriel_list_entry(p, oriel_output, link);
        oriel_session_remove_output(s, o);
    }
    for (int i = 0; i < s->nworkspaces; i++)
        workspace_destroy(s, s->workspaces[i]);

    /* The session itself is queued LAST; the flush frees it.  When
     * called from plain code (depth 0 outside), ctx_leave below runs
     * the flush before returning: teardown stays synchronous. */
    ctx_queue(&s->ctx, s, &s->grave, session_free);
    ctx_leave(&s->ctx);
}

static void session_free(void *p)
{
    oriel_session *s = p;
    /* Listener wrappers are session-owned heap: free the ones the DE
     * did not remove.  Safe even when destroy ran inside a dispatch:
     * the walk finished before the flush started. */
    oriel_list_link *l, *lt;
    oriel_list_foreach_safe(&s->listeners.listeners, l, lt) {
        oriel_listener *wl = oriel_list_entry(l, oriel_listener, link);
        oriel_signal_remove(&s->listeners, wl);
        free(oriel_list_entry(wl, struct session_listener, l));
    }
    oriel_map_free(s->by_id);
    oriel_loop_destroy(s->loop);
    free(s->workspaces);   /* entries already freed by workspace_destroy */
    free(s->layouts);      /* §7: registered impls (borrowed) */
    free(s);
}

oriel_signal *oriel_session_destroy_signal(oriel_session *s)
{
    return s ? &s->obj.destroy : NULL;
}

oriel_signal *oriel_surface_destroy_signal(oriel_surface *sf)
{
    return sf ? &sf->obj.destroy : NULL;
}

oriel_signal *oriel_output_destroy_signal(oriel_output *o)
{
    return o ? &o->obj.destroy : NULL;
}

oriel_signal *oriel_workspace_destroy_signal(oriel_workspace *ws)
{
    return ws ? &ws->obj.destroy : NULL;
}

oriel_loop *oriel_session_loop(oriel_session *s)
{
    return s ? s->loop : NULL;
}

oriel_backend_kind oriel_session_backend(oriel_session *s)
{
    return s ? s->backend : ORIEL_BACKEND_NONE;
}

/* ---- dispatch (§2.2: consumable listener chain) ------------------------------ */

oriel_listener *oriel_session_add_listener(oriel_session *s,
                                           oriel_event_handler_t h, void *ud)
{
    if (!s || !h) {
        oriel_warn("oriel_session_add_listener: NULL session or handler");
        return NULL;
    }
    struct session_listener *w = oriel_xmalloc(sizeof *w);
    w->l.notify = session_listener_notify;   /* before add: NULL is refused */
    w->h = h;
    w->ud = ud;
    oriel_signal_add(&s->listeners, &w->l);
    return &w->l;
}

void oriel_session_remove_listener(oriel_session *s, oriel_listener *l)
{
    if (!s || !l)
        return;
    /* Unlink first, then free: §2.3 guarantees the dispatch walk never
     * touches it again.  Idempotent through the signal's self-link. */
    oriel_signal_remove(&s->listeners, l);
    free(oriel_list_entry(l, struct session_listener, l));
}

void oriel_session_dispatch(oriel_session *s, oriel_event *ev)
{
    if (!s || !ev) return;
    /* §2.4: handlers may destroy any object — including the session —
     * by hand, with no loop.  Everything they destroyed is freed when
     * this bracket returns. */
    ctx_enter(&s->ctx);
    struct dispatch_frame f = { s, ev, false };
    oriel_signal_emit_stop(&s->listeners, &f, &f.consumed);
    ctx_leave(&s->ctx);
}

void oriel_session_run(oriel_session *s)
{
    if (!s) return;
    s->running = true;
    oriel_loop_run(s->loop);
}

void oriel_session_stop(oriel_session *s)
{
    if (!s) return;
    s->running = false;
    oriel_loop_stop(s->loop);
}

/* ---- commit ------------------------------------------------------------------ */

/* Output containing a point (the surface's center), or the primary
 * output when nothing matches.  NULL when there are no outputs. */
static const oriel_output *output_containing(const oriel_session *s,
                                             int32_t x, int32_t y)
{
    const oriel_output *hit = NULL, *prim = NULL;
    oriel_list_link *p;
    oriel_list_foreach(&s->outputs, p) {
        const oriel_output *o = oriel_list_entry(p, oriel_output, link);
        if (!prim && o->info.primary)
            prim = o;
        if (x >= o->info.x && x < o->info.x + o->info.width &&
            y >= o->info.y && y < o->info.y + o->info.height) {
            hit = o;
            break;
        }
    }
    return hit ? hit : prim;
}

/* The output this surface resolves to.  §6: "workspace membership is
 * authoritative for the surface's output while the workspace is
 * visible" -- an unassigned surface member of a visible workspace
 * resolves to THAT workspace's output; only when its workspace is
 * invisible (or it is sticky, ws_idx < 0) does the position decide.
 * The explicit assignment always wins. */
static const oriel_output *surface_resolve_output(const oriel_session *s,
                                                  const oriel_surface *sf)
{
    if (sf->output_assigned) {
        oriel_list_link *p;
        oriel_list_foreach(&s->outputs, p) {
            const oriel_output *o = oriel_list_entry(p, oriel_output, link);
            if (o->info.id == sf->output_id)
                return o;
        }
        return NULL;   /* assigned to an output that is gone */
    }
    if (sf->ws_idx >= 0) {
        /* The workspace's screen -- but only when it is UNIQUELY
         * visible: a fresh session's default has every output showing
         * workspace 0, and there the position decides (the §6
         * at-most-one rule applies to explicit show_workspace calls). */
        const oriel_output *vis = NULL;
        int nvis = 0;
        oriel_list_link *vp;
        oriel_list_foreach(&s->outputs, vp) {
            const oriel_output *o = oriel_list_entry(vp, oriel_output, link);
            if (!o->obj.tombstoned && o->visible_ws == sf->ws_idx) {
                vis = o;
                nvis++;
            }
        }
        if (nvis == 1)
            return vis;
    }
    return output_containing(s,
                             sf->info.x + sf->info.w / 2,
                             sf->info.y + sf->info.h / 2);
}

/* Is 'sf' on a workspace currently visible on an output that owns it?
 * Assigned surfaces follow THEIR output; unassigned ones are visible
 * wherever their workspace shows (legacy single-head behavior). */
static bool surface_is_visible(const oriel_session *s, const oriel_surface *sf)
{
    /* §6.1: chrome is not a workspace citizen.  Docks and sticky
     * toplevels are visible whenever their output exists (sticky
     * keeps its toplevel role; docks are chrome).  Unassigned
     * surfaces are treated as visible everywhere. */
    if (sf->info.role == ORIEL_ROLE_DOCK || sf->info.sticky ||
        sf->ws_idx < 0)
        return true;
    oriel_list_link *p;
    oriel_list_foreach(&s->outputs, p) {
        const oriel_output *o = oriel_list_entry(p, oriel_output, link);
        if (o->visible_ws != sf->ws_idx)
            continue;
        if (!sf->output_assigned || o->info.id == sf->output_id)
            return true;
    }
    return false;
}

void oriel_session_commit(oriel_session *s)
{
    if (!s) return;
    /* Apply pending geometry and visibility changes.  Bookkeeping is
     * updated first, then the backend pushes geometry to real windows. */
    oriel_list_link *p;
    oriel_list_foreach(&s->surfaces, p) {
        oriel_surface *sf = oriel_list_entry(p, oriel_surface, link);
        if (sf->geom_dirty) {
            sf->info.x = sf->pending.x;
            sf->info.y = sf->pending.y;
            sf->info.w = sf->pending.w;
            sf->info.h = sf->pending.h;
            sf->geom_dirty = false;
            if (s->backend_ops && s->backend_ops->apply_geometry)
                s->backend_ops->apply_geometry(s, sf);
        }
        bool vis = !sf->info.hidden && surface_is_visible(s, sf);
        if (sf->map_dirty || vis != sf->visible) {
            if (s->backend_ops && s->backend_ops->set_visible)
                s->backend_ops->set_visible(s, sf, vis);
            sf->visible = vis;
            sf->map_dirty = false;
        }
        if (sf->state_dirty) {
            sf->state_dirty = false;
            if (s->backend_ops && s->backend_ops->surface_state)
                s->backend_ops->surface_state(s, sf);
        }
    }
    /* everything commit pushed must be on the wire before commit
     * returns -- see the ops table's flush comment. */
    if (s->backend_ops && s->backend_ops->flush)
        s->backend_ops->flush(s);
    if (s->desktop_dirty) {
        s->desktop_dirty = false;
        if (s->backend_ops && s->backend_ops->desktop_changed) {
            oriel_output *prim = oriel_session_primary_output(s);
            s->backend_ops->desktop_changed(
                s, prim ? prim->visible_ws : 0);
        }
    }
}

/* ---- outputs -------------------------------------------------------------------- */

oriel_output *oriel_session_find_output(oriel_session *s, uint32_t out_id)
{
    if (!s) return NULL;
    oriel_list_link *p;
    oriel_list_foreach(&s->outputs, p) {
        oriel_output *o = oriel_list_entry(p, oriel_output, link);
        if (o->obj.tombstoned)
            continue;   /* dying: never hand it back out */
        if (o->info.id == out_id)
            return o;
    }
    return NULL;
}

oriel_output *oriel_session_find_output_at(oriel_session *s, int x, int y)
{
    if (!s) return NULL;
    oriel_list_link *p;
    oriel_list_foreach(&s->outputs, p) {
        oriel_output *o = oriel_list_entry(p, oriel_output, link);
        if (o->obj.tombstoned)
            continue;   /* dying: never hand it back out */
        if (x >= o->info.x && x < o->info.x + o->info.width &&
            y >= o->info.y && y < o->info.y + o->info.height)
            return o;
    }
    return NULL;
}

oriel_output *oriel_session_primary_output(oriel_session *s)
{
    if (!s) return NULL;
    oriel_list_link *p;
    oriel_list_foreach(&s->outputs, p) {
        oriel_output *o = oriel_list_entry(p, oriel_output, link);
        if (o->obj.tombstoned)
            continue;   /* dying: never hand it back out */
        if (o->info.primary)
            return o;
    }
    /* fall back to the first output */
    return oriel_session_first_output(s);
}

oriel_output *oriel_session_first_output(oriel_session *s)
{
    if (!s || oriel_list_empty(&s->outputs)) return NULL;
    return oriel_list_entry(s->outputs.next, oriel_output, link);
}

oriel_output *oriel_session_next_output(oriel_session *s, oriel_output *o)
{
    if (!s || !o || o->obj.tombstoned) return NULL;
    if (o->link.next == &s->outputs) return NULL;
    return oriel_list_entry(o->link.next, oriel_output, link);
}

size_t oriel_session_output_count(oriel_session *s)
{
    return s ? oriel_list_len(&s->outputs) : 0;
}

const oriel_output_info *oriel_output_get_info(const oriel_output *o)
{
    return (o && !o->obj.tombstoned) ? &o->info : NULL;
}

uint32_t oriel_output_id(const oriel_output *o)
{
    return (o && !o->obj.tombstoned) ? o->info.id : 0;
}

/* ---- surfaces ---------------------------------------------------------------------- */

oriel_surface *oriel_session_find_surface(oriel_session *s, oriel_surface_id id)
{
    if (!s) return NULL;
    oriel_surface *sf = oriel_map_get_u64(s->by_id, (uint64_t)id);
    /* A tombstoned surface is dying (its destroy emit may be running
     * right now): never hand it back out. */
    return (sf && !sf->obj.tombstoned) ? sf : NULL;
}

oriel_surface *oriel_session_first_surface(oriel_session *s)
{
    if (!s || oriel_list_empty(&s->surfaces)) return NULL;
    return oriel_list_entry(s->surfaces.next, oriel_surface, link);
}

oriel_surface *oriel_session_next_surface(oriel_session *s, oriel_surface *sf)
{
    if (!s || !sf || sf->obj.tombstoned) return NULL;
    if (sf->link.next == &s->surfaces) return NULL;
    return oriel_list_entry(sf->link.next, oriel_surface, link);
}

size_t oriel_session_surface_count(oriel_session *s)
{
    return s ? oriel_list_len(&s->surfaces) : 0;
}

const oriel_surface_info *oriel_surface_get_info(const oriel_surface *sf)
{
    return (sf && !sf->obj.tombstoned) ? &sf->info : NULL;
}

oriel_surface_id oriel_surface_get_id(const oriel_surface *sf)
{
    return (sf && !sf->obj.tombstoned) ? sf->id : 0;
}

bool oriel_surface_set_output(oriel_surface *sf, oriel_output *o)
{
    /* §6: setting the output moves the surface into the workspace
     * currently visible on o (or the session's default workspace if
     * none is), emitting surface.workspace then surface.output. */
    if (!sf || !sf->session || sf->obj.tombstoned) return false;
    oriel_session *s = sf->session;
    if (!o || o->obj.tombstoned || o->session != s) return false;
    oriel_workspace *ws = oriel_output_visible_workspace(o);
    if (!ws)
        ws = oriel_session_workspace(s, 0);   /* the default */
    if (!oriel_surface_set_workspace(sf, ws))
        return false;
    sf->output_assigned = true;
    sf->output_id = o->info.id;
    /* membership changes visibility like a workspace move does */
    sf->map_dirty = true;
    oriel_event ev = {
        .type = ORIEL_EV_SURFACE_OUTPUT,
        .surface = sf->id,
        .output = o->info.id,
        .u.membership.output = 0,
    };
    oriel_session_dispatch(s, &ev);
    oriel_session_commit(s);
    return true;
}

oriel_output *oriel_surface_output(oriel_surface *sf)
{
    /* §6: the membership object, not an id.  NULL = alive, member of
     * a workspace, on no screen (invisible: not rendered, not
     * hittable, not focusable). */
    if (!sf || !sf->session || sf->obj.tombstoned) return NULL;
    const oriel_output *o = surface_resolve_output(sf->session, sf);
    return (o && !o->obj.tombstoned) ? (oriel_output *)o : NULL;
}

bool oriel_surface_set_geometry(oriel_session *s, oriel_surface *sf,
                                int x, int y, int w, int h)
{
    /* §1.5: void for an operation that can fail (a tombstoned or
     * foreign surface records nothing).  Returns true when the
     * pending geometry was recorded; oriel_session_commit applies it. */
    if (!s || !sf || sf->obj.tombstoned) return false;
    sf->pending.x = x;
    sf->pending.y = y;
    sf->pending.w = w;
    sf->pending.h = h;
    sf->geom_dirty = true;
    return true;
}

void oriel_session_focus_surface(oriel_session *s, oriel_surface *sf)
{
    /* Tombstoned surfaces MUST be ignored: unlink+append here would
     * RELINK a queued (about-to-be-freed) surface into the session
     * list, and the graveyard flush would then free a linked object —
     * every later iteration is a use-after-free. */
    if (!s || !sf || sf->obj.tombstoned) return;
    /* Move to the end of the list = top of the focus order. */
    oriel_list_unlink(&sf->link);
    oriel_list_append(&s->surfaces, &sf->link);
    /* The backend's REAL input focus must follow: a WM calling this
     * expects the keyboard to land on the surface (previously only
     * the bookkeeping order moved, and nothing got focus). */
    if (s->backend_ops && s->backend_ops->focus_surface)
        s->backend_ops->focus_surface(s, sf);
}

/* Does 'sf' qualify for focus on an output showing workspace 'vis'? */
static bool focusable_on(const oriel_surface *sf, int vis)
{
    if (sf->info.hidden || sf->info.role == ORIEL_ROLE_DOCK ||
        sf->info.role == ORIEL_ROLE_OR)
        return false;
    if (sf->ws_idx >= 0 && sf->ws_idx != vis) return false;
    return true;
}

oriel_surface *oriel_session_focus_at(oriel_session *s, int x, int y)
{
    if (!s) return NULL;
    oriel_output *o = oriel_session_find_output_at(s, x, y);
    if (!o) o = oriel_session_primary_output(s);
    if (!o) return NULL;
    int vis = o->visible_ws;
    /* Top of focus order = tail of the list. */
    oriel_surface *best = NULL;
    oriel_list_link *p;
    oriel_list_foreach(&s->surfaces, p) {
        oriel_surface *sf = oriel_list_entry(p, oriel_surface, link);
        if (focusable_on(sf, vis))
            best = sf;
    }
    return best;
}

oriel_surface *oriel_session_focus_cycle_at(oriel_session *s, int x, int y,
                                            int dir)
{
    if (!s) return NULL;
    oriel_output *o = oriel_session_find_output_at(s, x, y);
    if (!o) o = oriel_session_primary_output(s);
    if (!o) return NULL;
    int vis = o->visible_ws;

    /* Collect qualifying surfaces in focus order (list order).
     * Fixed-limit removal (the old cands[64] stack array silently
     * hid the 65th+ focusable surface from cycling): the cycle only
     * ever needs the head, the tail and the one before the tail --
     * one pass, no array, no cap. */
    oriel_surface *first = NULL, *last = NULL, *before_last = NULL;
    size_t n = 0;
    oriel_list_link *p;
    oriel_list_foreach(&s->surfaces, p) {
        oriel_surface *sf = oriel_list_entry(p, oriel_surface, link);
        if (!focusable_on(sf, vis)) continue;
        if (!first) first = sf;
        before_last = last;
        last = sf;
        n++;
    }
    if (!n) return NULL;

    /* Current focus = tail; pick the next/previous, wrapping. */
    oriel_surface *target;
    if (dir >= 0)
        target = first;                    /* after the tail: wraps  */
    else
        target = (n == 1) ? last : before_last;
    oriel_session_focus_surface(s, target);
    return target;
}

/* ---- workspaces ----------------------------------------------------------------------- */

oriel_workspace *oriel_session_workspace(oriel_session *s, int idx)
{
    if (!s || idx < 0 || idx >= s->nworkspaces) return NULL;
    oriel_workspace *ws = s->workspaces[idx];
    return (ws && !ws->obj.tombstoned) ? ws : NULL;
}

int oriel_session_workspace_count(oriel_session *s)
{
    return s ? s->nworkspaces : 0;
}

bool oriel_session_set_workspace_count(oriel_session *s, int count)
{
    if (!s || count <= 0 || count > 64) return false;
    if (count == s->nworkspaces) return true;
    /* Shrink: dropped workspaces fire their destroy signal while
     * intact; kept pointers are untouched (§6: no renumbering). */
    for (int i = count; i < s->nworkspaces; i++)
        workspace_destroy(s, s->workspaces[i]);
    oriel_workspace **nw = oriel_xcalloc((size_t)count,
                                        sizeof(oriel_workspace *));
    int keep = ORIEL_MIN(count, s->nworkspaces);
    memcpy(nw, s->workspaces, (size_t)keep * sizeof(oriel_workspace *));
    for (int i = s->nworkspaces; i < count; i++) {
        nw[i] = workspace_new(i);
        nw[i]->session = s;
        nw[i]->obj.owner = &s->ctx;
    }
    free(s->workspaces);
    s->workspaces = nw;
    s->nworkspaces = count;
    return true;
}

const oriel_ws_state *oriel_workspace_state(const oriel_workspace *ws)
{
    return (ws && !ws->obj.tombstoned) ? &ws->state : NULL;
}

/* Workspace membership: surfaces with ws_idx == ws, in focus order
 * (registration order; focused surfaces bubble to the tail). */
oriel_surface *oriel_workspace_first_surface(oriel_workspace *ws)
{
    return oriel_workspace_next_surface(ws, NULL);
}

oriel_surface *oriel_workspace_next_surface(oriel_workspace *ws, oriel_surface *sf)
{
    /* Surfaces carry their workspace index (ws_idx): walk the session
     * list and filter.  Focus order == registration order (focused
     * surfaces bubble to the tail of the list).  These used to be
     * declared stubs, which the roadmap forbids ("no stubs in public
     * headers"). */
    if (!ws || ws->obj.tombstoned || !ws->session)
        return NULL;
    oriel_session *s = ws->session;
    for (oriel_surface *it = sf ? oriel_session_next_surface(s, sf)
                                : oriel_session_first_surface(s);
         it;
         it = oriel_session_next_surface(s, it))
        if (it->ws_idx == ws->idx)
            return it;
    return NULL;
}

size_t oriel_workspace_surface_count(oriel_workspace *ws)
{
    size_t n = 0;
    for (oriel_surface *it = oriel_workspace_first_surface(ws); it;
         it = oriel_workspace_next_surface(ws, it))
        n++;
    return n;
}

oriel_workspace *oriel_output_visible_workspace(const oriel_output *o)
{
    /* §9: returns the workspace OBJECT (NULL = a tombstoned output
     * or a session with no workspaces). */
    if (!o || o->obj.tombstoned || !o->session || o->visible_ws < 0)
        return NULL;
    return oriel_session_workspace((oriel_session *)o->session,
                                   o->visible_ws);
}

__attribute__((visibility("hidden"))) void oriel_session_request(oriel_session *s, oriel_surface *sf,
                           const oriel_request *req)
{
    if (!s || !req) return;
    oriel_event ev = {
        .type = sf ? ORIEL_EV_SURFACE_REQUEST : ORIEL_EV_SESSION_REQUEST,
        .surface = sf ? sf->id : 0,
        .u.request = *req,
    };
    oriel_session_dispatch(s, &ev);
}

/* EWMH 5.7: fullscreen fills the whole output and "the Window Manager
 * is responsible for restoring the original geometry after a switch
 * from fullscreen back to normal window."  Maximize fills the same
 * output rect (Oriel has no strut/workarea model yet); leaving the
 * last filling state restores the saved geometry. */
static const oriel_output *state_fill_output(oriel_surface *sf,
                                             oriel_output *pref)
{
    oriel_session *s = sf->session;
    if (pref && !pref->obj.tombstoned && pref->session == s)
        return pref;
    oriel_output *o = oriel_surface_output(sf);
    if (o)
        return o;
    return oriel_session_primary_output(s);
}

static void state_fit_geometry(oriel_surface *sf, oriel_output *pref)
{
    oriel_session *s = sf->session;
    if (!s) return;
    bool filling = sf->info.fullscreen || sf->info.maximized;
    if (filling) {
        if (!sf->saved_geom_valid) {
            sf->saved_geom.x = sf->info.x;
            sf->saved_geom.y = sf->info.y;
            sf->saved_geom.w = sf->info.w;
            sf->saved_geom.h = sf->info.h;
            sf->saved_geom_valid = true;
        }
        const oriel_output *o = state_fill_output(sf, pref);
        if (o && o->info.width > 0 && o->info.height > 0)
            oriel_surface_set_geometry(s, sf, o->info.x, o->info.y,
                                       o->info.width, o->info.height);
    } else if (sf->saved_geom_valid) {
        oriel_surface_set_geometry(s, sf, sf->saved_geom.x,
                                   sf->saved_geom.y, sf->saved_geom.w,
                                   sf->saved_geom.h);
        sf->saved_geom_valid = false;
    }
}

static uint32_t state_event_flags(const oriel_surface *sf)
{
    uint32_t f = 0;
    if (sf->info.fullscreen) f |= ORIEL_STATE_FULLSCREEN;
    if (sf->info.maximized)  f |= ORIEL_STATE_MAXIMIZED;
    if (sf->info.urgent)     f |= ORIEL_STATE_URGENT;
    if (sf->info.above)      f |= ORIEL_STATE_ABOVE;
    if (sf->info.below)      f |= ORIEL_STATE_BELOW;
    if (sf->info.hidden)     f |= ORIEL_STATE_HIDDEN;
    return f;
}

/* §4 state grants: set the flag, tell the world (the STATE event),
 * push visibility when hiding.  All refuse NULL/tombstoned. */
static bool state_set(oriel_surface *sf, bool *field, bool on,
                      bool fill, oriel_output *pref)
{
    if (!sf || !sf->session || sf->obj.tombstoned || !field)
        return false;
    *field = on;
    if (fill)
        state_fit_geometry(sf, pref);
    sf->map_dirty = true;
    sf->state_dirty = true;
    oriel_event ev = {
        .type = ORIEL_EV_SURFACE_STATE,
        .surface = sf->id,
        .u.state.flags = state_event_flags(sf),
    };
    oriel_session_dispatch(sf->session, &ev);
    oriel_session_commit(sf->session);
    return true;
}

bool oriel_surface_set_fullscreen(oriel_surface *sf, oriel_output *o,
                                  oriel_request_action a)
{
    bool on = (a == ORIEL_REQUEST_ON);
    if (a == ORIEL_REQUEST_TOGGLE)
        on = !(sf && sf->info.fullscreen);
    return state_set(sf, &sf->info.fullscreen, on, true, o);
}

bool oriel_surface_set_maximized(oriel_surface *sf, oriel_request_action a)
{
    bool on = (a == ORIEL_REQUEST_ON);
    if (a == ORIEL_REQUEST_TOGGLE)
        on = !(sf && sf->info.maximized);
    return state_set(sf, &sf->info.maximized, on, true, NULL);
}

bool oriel_surface_set_sticky(oriel_surface *sf, oriel_request_action a)
{
    /* §6.1: sticky windows skip workspace scoping entirely --
     * oriel_surface_workspace(sf) returns NULL, the output is fixed,
     * they render on EVERY workspace that output shows.  Un-sticking
     * returns them to workspace 0 (their old membership is gone by
     * design: "no silent renumbering", the DE re-members them). */
    if (sf && !sf->obj.tombstoned && a == ORIEL_REQUEST_ON &&
        !sf->info.sticky)
        sf->ws_idx = -1;
    if (sf && !sf->obj.tombstoned && a == ORIEL_REQUEST_OFF &&
        sf->info.sticky)
        sf->ws_idx = 0;
    bool on = (a == ORIEL_REQUEST_ON);
    if (a == ORIEL_REQUEST_TOGGLE)
        on = !(sf && sf->info.sticky);
    return state_set(sf, &sf->info.sticky, on, false, NULL);
}

bool oriel_surface_set_above(oriel_surface *sf, oriel_request_action a)
{
    bool on = (a == ORIEL_REQUEST_ON);
    if (a == ORIEL_REQUEST_TOGGLE)
        on = !(sf && sf->info.above);
    return state_set(sf, &sf->info.above, on, false, NULL);
}

bool oriel_surface_set_below(oriel_surface *sf, oriel_request_action a)
{
    bool on = (a == ORIEL_REQUEST_ON);
    if (a == ORIEL_REQUEST_TOGGLE)
        on = !(sf && sf->info.below);
    return state_set(sf, &sf->info.below, on, false, NULL);
}

bool oriel_surface_set_attention(oriel_surface *sf, oriel_request_action a)
{
    bool on = (a == ORIEL_REQUEST_ON);
    if (a == ORIEL_REQUEST_TOGGLE)
        on = !(sf && sf->info.urgent);
    return state_set(sf, &sf->info.urgent, on, false, NULL);
}

bool oriel_surface_set_minimized(oriel_surface *sf, bool on)
{
    if (!state_set(sf, &sf->info.hidden, on, false, NULL))
        return false;
    /* ICCCM 4.1.2.6: transients follow their leader -- iconify the
     * group together and restore it together.  The hidden-flag guard
     * breaks leader<->transient cycles a buggy client could set. */
    oriel_list_link *p;
    oriel_list_foreach(&sf->session->surfaces, p) {
        oriel_surface *t = oriel_list_entry(p, oriel_surface, link);
        if (t != sf && !t->obj.tombstoned &&
            t->info.transient_for == sf->id &&
            (on ? !t->info.hidden : t->info.hidden))
            oriel_surface_set_minimized(t, on);   /* chains follow too */
    }
    return true;
}

bool oriel_surface_begin_move(oriel_surface *sf, uint32_t serial)
{
    if (!sf || !sf->session || sf->obj.tombstoned)
        return false;
    if (!sf->session->backend_ops || !sf->session->backend_ops->begin_drag)
        return false;
    return sf->session->backend_ops->begin_drag(sf->session, sf, false,
                                                serial, 0);
}

bool oriel_surface_begin_resize(oriel_surface *sf, uint32_t serial,
                                uint32_t edges)
{
    if (!sf || !sf->session || sf->obj.tombstoned)
        return false;
    if (!sf->session->backend_ops || !sf->session->backend_ops->begin_drag)
        return false;
    return sf->session->backend_ops->begin_drag(sf->session, sf, true,
                                                serial, edges);
}

bool oriel_output_set_reserved(oriel_output *o,
                               int top, int bottom, int left, int right)
{
    if (!o || o->obj.tombstoned) return false;
    if (top < 0) top = 0;
    if (bottom < 0) bottom = 0;
    if (left < 0) left = 0;
    if (right < 0) right = 0;
    oriel_output_reserved r = { top, bottom, left, right };
    if (o->reserved.top == top && o->reserved.bottom == bottom &&
        o->reserved.left == left && o->reserved.right == right)
        return true;   /* unchanged */
    o->reserved = r;
    if (o->session)
        oriel_session_arrange(o->session);   /* tiles follow the edges */
    return true;
}

oriel_output_reserved oriel_output_get_reserved(const oriel_output *o)
{
    oriel_output_reserved r = { 0, 0, 0, 0 };
    return (o && !o->obj.tombstoned) ? o->reserved : r;
}

int oriel_workspace_index(const oriel_workspace *ws)
{
    return (ws && !ws->obj.tombstoned) ? ws->idx : -1;
}

oriel_output *oriel_workspace_visible_on(const oriel_workspace *ws)
{
    /* §6: NULL = invisible (no output shows it). */
    if (!ws || ws->obj.tombstoned || !ws->session) return NULL;
    oriel_output *o;
    for (o = oriel_session_first_output((oriel_session *)ws->session);
         o; o = oriel_session_next_output((oriel_session *)ws->session, o))
        if (o->visible_ws == ws->idx && !o->obj.tombstoned)
            return o;
    return NULL;
}

bool oriel_output_show_workspace(oriel_output *o, oriel_workspace *ws)
{
    /* §6 invariant: A WORKSPACE IS VISIBLE ON AT MOST ONE OUTPUT.
     * Showing ws on B while it is visible on A first hides it on A
     * (A falls back to its default view, workspace 0); both outputs
     * emit output.workspace, then every member surface's output
     * follows A -> B (surface.output events). */
    if (!o || !ws || !o->session || o->obj.tombstoned ||
        ws->obj.tombstoned || ws->session != o->session) return false;
    oriel_session *s = o->session;
    if (o->visible_ws == ws->idx) return true;

    oriel_output *steals_from = oriel_workspace_visible_on(ws);
    int old_vis = o->visible_ws;
    o->visible_ws = ws->idx;
    s->desktop_dirty = true;

    if (steals_from && steals_from != o) {
        int old_from = steals_from->visible_ws;
        steals_from->visible_ws = 0;   /* fallback view */
        oriel_event fev = {
            .type = ORIEL_EV_OUTPUT_WORKSPACE,
            .output = steals_from->info.id,
            .u.membership.workspace = old_from,
        };
        oriel_session_dispatch(s, &fev);
    }
    oriel_event oev = {
        .type = ORIEL_EV_OUTPUT_WORKSPACE,
        .output = o->info.id,
        .u.membership.workspace = old_vis,
    };
    oriel_session_dispatch(s, &oev);

    oriel_list_link *p;
    oriel_list_foreach(&s->surfaces, p) {
        oriel_surface *sf = oriel_list_entry(p, oriel_surface, link);
        sf->map_dirty = true;
        /* member surfaces of the moved workspace follow A -> B */
        if (sf->ws_idx == ws->idx && !sf->output_assigned) {
            oriel_event sev = {
                .type = ORIEL_EV_SURFACE_OUTPUT,
                .surface = sf->id,
                .output = o->info.id,
                .u.membership.output = steals_from
                                       ? steals_from->info.id : 0,
            };
            oriel_session_dispatch(s, &sev);
        }
    }
    oriel_session_commit(s);
    return true;
}

/* oriel_session_show_workspace: removed per API.md 9 -- replaced by
 * oriel_output_show_workspace on the output (or all outputs). */

bool oriel_surface_set_workspace(oriel_surface *sf, oriel_workspace *ws)
{
    /* §6/§9: replaces oriel_surface_send_to_workspace -- the object,
     * not the index.  The index contract carries over: index 0 is the
     * first workspace, not 'current' (it used to redirect, which made
     * workspace 0 unreachable). */
    if (!sf || !sf->session || !ws || sf->obj.tombstoned ||
        ws->obj.tombstoned) return false;
    oriel_session *s = sf->session;
    if (ws->session != s)
        return false;   /* foreign workspace */
    if (sf->ws_idx == ws->idx) return true;
    int old_ws = sf->ws_idx;
    sf->ws_idx = ws->idx;
    sf->map_dirty = true;
    if (s->backend_ops && s->backend_ops->surface_workspace)
        s->backend_ops->surface_workspace(s, sf, ws->idx);
    oriel_event ev = {
        .type = ORIEL_EV_SURFACE_WORKSPACE,
        .surface = sf->id,
        .u.membership.workspace = old_ws,
    };
    oriel_session_dispatch(s, &ev);
    oriel_session_commit(s);
    return true;
}

oriel_workspace *oriel_surface_workspace(oriel_surface *sf)
{
    if (!sf || !sf->session || sf->obj.tombstoned || sf->ws_idx < 0)
        return NULL;
    return oriel_session_workspace(sf->session, sf->ws_idx);
}

bool oriel_session_register_layout(oriel_session *s,
                                    const struct oriel_layout_impl *impl)
{
    if (!s || !impl || !impl->name || !impl->arrange) return false;
    if (oriel_session_layout(s, impl->name)) return false;   /* duplicate */
    if (s->nlayouts == s->layout_cap) {
        int cap = s->layout_cap ? s->layout_cap * 2 : 4;
        oriel_layout_reg *r = realloc(s->layouts,
                                      (size_t)cap * sizeof(*r));
        if (!r) return false;   /* OOM, reported */
        s->layouts = r;
        s->layout_cap = cap;
    }
    s->layouts[s->nlayouts++].impl = impl;
    return true;
}

const struct oriel_layout_impl *oriel_session_layout(oriel_session *s,
                                                      const char *name)
{
    if (!s || !name) return NULL;
    for (int i = 0; i < s->nlayouts; i++)
        if (strcmp(s->layouts[i].impl->name, name) == 0)
            return s->layouts[i].impl;
    return oriel_layout_builtin(name);   /* the built-ins */
}

bool oriel_session_arrange(oriel_session *s)
{
    /* Default arrangement for callers that want the library to tile:
     * master-stack with the session's current workspace states, applied
     * per output over that output's visible workspace.
     * §1.4/§1.5 (fixed limits + error returns): the surf/tile tables
     * were [64] stack arrays -- the 65th tiled window was silently
     * skipped.  They are sized to the real surface count now; the
     * function returns false on bad arguments or allocation failure. */
    if (!s) return false;
    size_t nsurf = 0;
    oriel_list_link *p;
    oriel_list_foreach(&s->surfaces, p)
        nsurf++;
    oriel_layout_surf *surfs =
        nsurf ? oriel_xcalloc(nsurf, sizeof(*surfs)) : NULL;
    oriel_tile *tiles =
        nsurf ? oriel_xcalloc(nsurf, sizeof(*tiles)) : NULL;
    if (nsurf && (!surfs || !tiles)) {
        free(surfs);
        free(tiles);
        return false;   /* OOM: caller-sized allocation, reported */
    }

    /* Multi-monitor: every surface gets ONE output (explicit, or by
     * position, sticky from the first arrange).  Each output then
     * tiles only its own surfaces -- previously every output tiled
     * every surface on the shared workspace, and the last output's
     * geometry silently won, leaving windows on the wrong monitor. */
    bool have_outputs = false;
    oriel_list_foreach(&s->outputs, p) {
        have_outputs = true;
        break;
    }
    if (have_outputs) {
        oriel_list_link *q;
        oriel_list_foreach(&s->surfaces, q) {
            oriel_surface *sf = oriel_list_entry(q, oriel_surface, link);
            if (sf->output_assigned) continue;
            const oriel_output *o = surface_resolve_output(s, sf);
            if (o) {
                sf->output_assigned = true;   /* sticky */
                sf->output_id = o->info.id;
            }
        }
    }

    oriel_list_foreach(&s->outputs, p) {
        oriel_output *o = oriel_list_entry(p, oriel_output, link);
        int vis = o->visible_ws;
        const oriel_ws_state *st =
            oriel_workspace_state(oriel_session_workspace(s, vis));
        oriel_layout_params params = {
            .kind = st ? st->layout : ORIEL_LAYOUT_MASTER_STACK,
            .mfact = st ? st->mfact : 0.55f,
            .nmaster = st ? st->nmaster : 1,
            .gaps = st ? st->gaps : 0,
            .inner = st ? st->gaps : 0,
            /* §7: a workspace may pin a custom impl (NULL = the
             * built-in selected by kind). */
            .impl = st ? st->impl : NULL,
        };
        size_t n = 0;
        oriel_list_link *q;
        oriel_list_foreach(&s->surfaces, q) {
            oriel_surface *sf = oriel_list_entry(q, oriel_surface, link);
            if (sf->ws_idx != vis && sf->ws_idx >= 0) continue;
            if (sf->output_assigned && sf->output_id != o->info.id) continue;
            if (sf->info.fullscreen || sf->info.maximized) continue;
            /* §7 workspace model: when the workspace pins a model,
             * ITS tiled() predicate decides the set (the default:
             * hidden surfaces and docks are not tiled). */
            if (st && st->model && st->model->tiled) {
                if (!st->model->tiled(s, sf)) continue;
            } else {
                if (sf->info.hidden || sf->info.role == ORIEL_ROLE_DOCK ||
                    sf->info.role == ORIEL_ROLE_OR ||
                    sf->info.sticky)
                    continue;   /* §6.1: sticky floats above */
            }
            const oriel_surface_info *si = &sf->info;
            surfs[n].id = sf->id;
            surfs[n].cur.x = si->x; surfs[n].cur.y = si->y;
            surfs[n].cur.w = si->w;  surfs[n].cur.h = si->h;
            surfs[n].floating = si->floating;
            surfs[n].hint.has_min = si->min_w > 0 || si->min_h > 0;
            surfs[n].hint.min_w = si->min_w;
            surfs[n].hint.min_h = si->min_h;
            surfs[n].hint.max_w = si->max_w;
            surfs[n].hint.max_h = si->max_h;
            surfs[n].hint.has_max = si->max_w > 0 || si->max_h > 0;
            surfs[n].hint.inc_w = si->inc_w;
            surfs[n].hint.inc_h = si->inc_h;
            surfs[n].hint.has_inc = si->inc_w > 1 || si->inc_h > 1;
            surfs[n].hint.base_w = si->base_w;
            surfs[n].hint.base_h = si->base_h;
            surfs[n].hint.has_base = si->base_w > 0 || si->base_h > 0;
            surfs[n].hint.asp_min_num = si->asp_min_num;
            surfs[n].hint.asp_min_den = si->asp_min_den;
            surfs[n].hint.asp_max_num = si->asp_max_num;
            surfs[n].hint.asp_max_den = si->asp_max_den;
            surfs[n].hint.has_aspect = si->asp_min_num > 0 &&
                                       si->asp_min_den > 0;
            surfs[n].hint.win_gravity = si->win_gravity;
            surfs[n].hint.has_gravity = si->win_gravity > 0;
            n++;
        }
        if (!n) continue;
        /* §6.1: chrome edges (dock struts / layer exclusive zones)
         * shrink the arrange area. */
        oriel_rect area = {
            o->info.x + o->reserved.left,
            o->info.y + o->reserved.top,
            o->info.width - o->reserved.left - o->reserved.right,
            o->info.height - o->reserved.top - o->reserved.bottom,
        };
        if (area.w <= 0 || area.h <= 0)
            continue;   /* fully reserved: nothing to tile */
        size_t placed;
        if (params.impl && params.impl->arrange) {
            /* §7: the custom impl, two-phase (§1 item 4): ask how
             * many tiles it needs, then let it write them. */
            size_t need = params.impl->arrange(surfs, n, &params, area,
                                               NULL, 0);
            if (need > nsurf) {
                oriel_tile *grown = realloc(tiles, need * sizeof(*tiles));
                if (!grown) { free(surfs); free(tiles); return false; }
                tiles = grown;
            }
            placed = params.impl->arrange(surfs, n, &params, area,
                                          tiles, need);
        } else {
            placed = oriel_layout_arrange(surfs, n, &params, area, tiles);
        }
        for (size_t i = 0; i < placed; i++) {
            if (!tiles[i].tiled) continue;
            oriel_surface *sf = oriel_session_find_surface(s, surfs[i].id);
            if (sf)
                oriel_surface_set_geometry(s, sf, tiles[i].rect.x,
                                           tiles[i].rect.y,
                                           tiles[i].rect.w, tiles[i].rect.h);
        }
    }
    oriel_session_commit(s);
    free(surfs);
    free(tiles);
    return true;
}

/* ---- internal helpers used by backends (declared in session_int.h) --------- */

__attribute__((visibility("hidden"))) oriel_surface *oriel_session_add_surface(oriel_session *s, oriel_surface_kind kind)
{
    oriel_surface *sf = oriel_xcalloc(1, sizeof(*sf));
    sf->id = s->next_surface_id++;
    sf->session = s;
    sf->ws_idx = 0;
    sf->visible = true;
    sf->info.kind = kind;
    oriel_object_init(&sf->obj, &surface_type, &s->ctx);
    oriel_list_append(&s->surfaces, &sf->link);
    oriel_map_set_u64(s->by_id, (uint64_t)sf->id, sf);
    return sf;
}

__attribute__((visibility("hidden"))) void oriel_session_set_surface_id(oriel_session *s, oriel_surface *sf,
                                  oriel_surface_id id)
{
    if (!s || !sf || !id) return;
    /* The backend re-keys the surface onto its own id space (X11: the
     * window XID) so events and lookups share one id.  The counter
     * must advance PAST the adopted id (>=, not >): an adopted id
     * that equals the counter left the next add_surface handing out
     * the SAME id as a temp key -- its map_set overwrote the adopted
     * surface's entry and that surface became unfindable (found by
     * the WM_TRANSIENT_FOR test: leader M orphaned in by_id the
     * moment its dialog was added). */
    oriel_map_del_u64(s->by_id, (uint64_t)sf->id);
    sf->id = id;
    if (id >= s->next_surface_id)
        s->next_surface_id = id + 1;
    oriel_map_set_u64(s->by_id, (uint64_t)id, sf);
}

__attribute__((visibility("hidden"))) void oriel_session_remove_surface(oriel_session *s, oriel_surface *sf)
{
    if (!s || !sf || sf->obj.tombstoned) return;
    sf->obj.tombstoned = true;    /* reentrant destroy is a no-op */
    ctx_enter(&s->ctx);
    /* §2.4: signal while the object is intact, then unlink.  A
     * listener may destroy anything — including s and sf (both
     * tombstoned, so both no-ops on re-entry). */
    oriel_signal_emit(&sf->obj.destroy, sf);
    oriel_list_unlink(&sf->link);
    oriel_map_del_u64(s->by_id, (uint64_t)sf->id);
    if (s->ctx.depth > 1)
        ctx_queue(&s->ctx, sf, &sf->grave, surface_free);
    else
        free(sf);
    ctx_leave(&s->ctx);
}

/* Ask the client to close politely; the backend translates (X11:
 * WM_DELETE_WINDOW; Wayland: xdg_toplevel.close).  Falls back to a
 * session-side remove when the backend has no polite close. */
void oriel_surface_close(oriel_session *s, oriel_surface *sf)
{
    if (!s || !sf || sf->obj.tombstoned) return;
    if (s->backend_ops && s->backend_ops->close_surface) {
        s->backend_ops->close_surface(s, sf);
        return;
    }
    oriel_event ev = { .type = ORIEL_EV_SURFACE_DESTROY,
                       .surface = sf->id };
    oriel_session_dispatch(s, &ev);
    oriel_session_remove_surface(s, sf);
}

/* Forceful kill: same as close for backends without a hard kill (the
 * Wayland compositor drops the client connection). */
void oriel_surface_kill(oriel_session *s, oriel_surface *sf)
{
    if (!s || !sf || sf->obj.tombstoned) return;
    if (s->backend_ops && s->backend_ops->close_surface) {
        s->backend_ops->close_surface(s, sf);
        return;
    }
    oriel_event ev = { .type = ORIEL_EV_SURFACE_DESTROY,
                       .surface = sf->id };
    oriel_session_dispatch(s, &ev);
    oriel_session_remove_surface(s, sf);
}

__attribute__((visibility("hidden"))) oriel_output *oriel_session_add_output(oriel_session *s, const oriel_output_info *info)
{
    oriel_output *o = oriel_xcalloc(1, sizeof(*o));
    o->info = *info;
    o->session = s;
    o->visible_ws = 0;
    oriel_object_init(&o->obj, &output_type, &s->ctx);
    oriel_list_append(&s->outputs, &o->link);
    return o;
}

__attribute__((visibility("hidden"))) void oriel_session_remove_output(oriel_session *s, oriel_output *o)
{
    if (!s || !o || o->obj.tombstoned) return;
    o->obj.tombstoned = true;     /* reentrant destroy is a no-op */
    ctx_enter(&s->ctx);
    /* §2.4: signal while the object is intact (surfaces still
     * assigned, output still linked), then re-home and unlink.  A
     * listener may destroy anything, including s and o. */
    oriel_signal_emit(&o->obj.destroy, o);
    /* Surfaces assigned to this output must not become invisible
     * orphans: move them to a remaining output (primary first, else
     * the first left).  With no output left the assignment is simply
     * dropped, which falls back to the workspace rule. */
    oriel_output *target = NULL;
    oriel_list_link *p;
    oriel_list_foreach(&s->outputs, p) {
        oriel_output *r = oriel_list_entry(p, oriel_output, link);
        if (r == o)
            continue;
        if (!target || (!target->info.primary && r->info.primary))
            target = r;
    }
    bool dirty = false;
    oriel_list_link *q;
    oriel_list_foreach(&s->surfaces, q) {
        oriel_surface *sf = oriel_list_entry(q, oriel_surface, link);
        if (!sf->output_assigned || sf->output_id != o->info.id)
            continue;
        if (target) {
            sf->output_id = target->info.id;
        } else {
            sf->output_assigned = false;
            sf->output_id = 0;
        }
        sf->map_dirty = true;   /* membership changes visibility */
        dirty = true;
    }
    oriel_list_unlink(&o->link);
    if (s->ctx.depth > 1)
        ctx_queue(&s->ctx, o, &o->grave, output_free);
    else
        free(o);
    if (dirty)
        oriel_session_commit(s);
    ctx_leave(&s->ctx);
}

bool oriel_output_destroy(oriel_session *s, oriel_output *o)
{
    if (!s || !o) return false;
    oriel_session_remove_output(s, o);
    return true;
}

__attribute__((visibility("hidden"))) void oriel_session_set_backend_priv(oriel_session *s, void *priv)
{
    if (s) s->backend_priv = priv;
}

__attribute__((visibility("hidden"))) void *oriel_session_backend_priv(oriel_session *s)
{
    return s ? s->backend_priv : NULL;
}

__attribute__((visibility("hidden"))) void oriel_session_set_backend_ops(oriel_session *s, const oriel_backend_ops *ops)
{
    if (s) s->backend_ops = ops;
}

__attribute__((visibility("hidden"))) void oriel_session_set_teardown(oriel_session *s, void (*fn)(oriel_session *s))
{
    if (s) s->backend_teardown = fn;
}
