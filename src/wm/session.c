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

/* ---- lifecycle -------------------------------------------------------------- */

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
    s->by_id = oriel_map_new(ORIEL_MAP_U64);
    s->nworkspaces = 9;
    s->workspaces = oriel_xcalloc((size_t)s->nworkspaces, sizeof(oriel_workspace));
    for (int i = 0; i < s->nworkspaces; i++) {
        s->workspaces[i].state.layout = ORIEL_LAYOUT_MASTER_STACK;
        s->workspaces[i].state.mfact = 0.55f;
        s->workspaces[i].state.nmaster = 1;
        s->workspaces[i].state.gaps = 0;
    }
    s->next_surface_id = 1;
    return s;
}

void oriel_session_destroy(oriel_session *s)
{
    if (!s) return;
    /* Let the backend unhook from the loop while it is still alive. */
    if (s->backend_teardown)
        s->backend_teardown(s);
    oriel_list_link *p, *tmp;
    oriel_list_foreach_safe(&s->surfaces, p, tmp) {
        oriel_surface *sf = oriel_list_entry(p, oriel_surface, link);
        free(sf);
    }
    oriel_list_foreach_safe(&s->outputs, p, tmp) {
        oriel_output *o = oriel_list_entry(p, oriel_output, link);
        free(o);
    }
    oriel_map_free(s->by_id);
    oriel_loop_destroy(s->loop);
    free(s->workspaces);
    free(s);
}

oriel_loop *oriel_session_loop(oriel_session *s)
{
    return s ? s->loop : NULL;
}

oriel_backend_kind oriel_session_backend(oriel_session *s)
{
    return s ? s->backend : ORIEL_BACKEND_NONE;
}

void oriel_session_add_handler(oriel_session *s, oriel_event_handler_t h, void *ud)
{
    if (!s || !h || s->nhandlers >= ORIEL_ARRAY_LEN(s->handlers))
        return;
    s->handlers[s->nhandlers].h = h;
    s->handlers[s->nhandlers].ud = ud;
    s->nhandlers++;
}

void oriel_session_dispatch(oriel_session *s, oriel_event *ev)
{
    if (!s || !ev) return;
    for (size_t i = 0; i < s->nhandlers; i++) {
        if (s->handlers[i].h(s, ev, s->handlers[i].ud))
            break;   /* consumed */
    }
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

void oriel_session_commit(oriel_session *s)
{
    if (!s) return;
    /* Apply pending geometry.  In NONE mode this is bookkeeping only;
     * the X11 backend overrides this through its backend hook (below). */
    oriel_list_link *p;
    oriel_list_foreach(&s->surfaces, p) {
        oriel_surface *sf = oriel_list_entry(p, oriel_surface, link);
        if (sf->geom_dirty) {
            sf->info.x = sf->pending.x;
            sf->info.y = sf->pending.y;
            sf->info.w = sf->pending.w;
            sf->info.h = sf->pending.h;
            sf->geom_dirty = false;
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
    if (!s || !o) return NULL;
    if (o->link.next == &s->outputs) return NULL;
    return oriel_list_entry(o->link.next, oriel_output, link);
}

size_t oriel_session_output_count(oriel_session *s)
{
    return s ? oriel_list_len(&s->outputs) : 0;
}

const oriel_output_info *oriel_output_get_info(const oriel_output *o)
{
    return o ? &o->info : NULL;
}

uint32_t oriel_output_id(const oriel_output *o)
{
    return o ? o->info.id : 0;
}

/* ---- surfaces ---------------------------------------------------------------------- */

oriel_surface *oriel_session_find_surface(oriel_session *s, oriel_surface_id id)
{
    if (!s) return NULL;
    return oriel_map_get_u64(s->by_id, (uint64_t)id);
}

oriel_surface *oriel_session_first_surface(oriel_session *s)
{
    if (!s || oriel_list_empty(&s->surfaces)) return NULL;
    return oriel_list_entry(s->surfaces.next, oriel_surface, link);
}

oriel_surface *oriel_session_next_surface(oriel_session *s, oriel_surface *sf)
{
    if (!s || !sf) return NULL;
    if (sf->link.next == &s->surfaces) return NULL;
    return oriel_list_entry(sf->link.next, oriel_surface, link);
}

size_t oriel_session_surface_count(oriel_session *s)
{
    return s ? oriel_list_len(&s->surfaces) : 0;
}

const oriel_surface_info *oriel_surface_get_info(const oriel_surface *sf)
{
    return sf ? &sf->info : NULL;
}

oriel_surface_id oriel_surface_get_id(const oriel_surface *sf)
{
    return sf ? sf->id : 0;
}

void oriel_surface_set_geometry(oriel_session *s, oriel_surface *sf,
                                int x, int y, int w, int h)
{
    if (!s || !sf) return;
    sf->pending.x = x;
    sf->pending.y = y;
    sf->pending.w = w;
    sf->pending.h = h;
    sf->geom_dirty = true;
}

void oriel_session_focus_surface(oriel_session *s, oriel_surface *sf)
{
    if (!s || !sf) return;
    /* Move to the end of the list = top of the focus order. */
    oriel_list_unlink(&sf->link);
    oriel_list_append(&s->surfaces, &sf->link);
}

/* ---- workspaces ----------------------------------------------------------------------- */

oriel_workspace *oriel_session_workspace(oriel_session *s, int idx)
{
    if (!s || idx < 0 || idx >= s->nworkspaces) return NULL;
    return &s->workspaces[idx];
}

int oriel_session_workspace_count(oriel_session *s)
{
    return s ? s->nworkspaces : 0;
}

void oriel_session_set_workspace_count(oriel_session *s, int count)
{
    if (!s || count <= 0 || count > 64) return;
    oriel_workspace *nw = oriel_xcalloc((size_t)count, sizeof(oriel_workspace));
    int keep = ORIEL_MIN(count, s->nworkspaces);
    memcpy(nw, s->workspaces, (size_t)keep * sizeof(oriel_workspace));
    for (int i = s->nworkspaces; i < count; i++) {
        nw[i].state.layout = ORIEL_LAYOUT_MASTER_STACK;
        nw[i].state.mfact = 0.55f;
        nw[i].state.nmaster = 1;
    }
    free(s->workspaces);
    s->workspaces = nw;
    s->nworkspaces = count;
}

const oriel_ws_state *oriel_workspace_state(const oriel_workspace *ws)
{
    return ws ? &ws->state : NULL;
}

size_t oriel_workspace_surface_count(oriel_workspace *ws)
{
    /* Workspace surfaces are linked via ws_link lists owned by the session;
     * the workspace itself is just state.  Count via the session. */
    ORIEL_UNUSED(ws);
    return 0;
}

oriel_surface *oriel_workspace_first_surface(oriel_workspace *ws)
{
    ORIEL_UNUSED(ws);
    return NULL;
}

oriel_surface *oriel_workspace_next_surface(oriel_workspace *ws, oriel_surface *sf)
{
    ORIEL_UNUSED(ws);
    ORIEL_UNUSED(sf);
    return NULL;
}

int oriel_output_visible_workspace(const oriel_output *o)
{
    return o ? o->visible_ws : -1;
}

void oriel_output_show_workspace(oriel_session *s, oriel_output *o, int ws_idx)
{
    if (!s || !o || ws_idx < 0 || ws_idx >= s->nworkspaces) return;
    o->visible_ws = ws_idx;
}

void oriel_session_show_workspace(oriel_session *s, int idx)
{
    if (!s || idx < 0 || idx >= s->nworkspaces) return;
    oriel_list_link *p;
    oriel_list_foreach(&s->outputs, p) {
        oriel_output *o = oriel_list_entry(p, oriel_output, link);
        o->visible_ws = idx;
    }
}

/* ---- internal helpers used by backends (declared in session_int.h) ------------------- */
#include "session_int.h"

oriel_surface *oriel_session_add_surface(oriel_session *s, oriel_surface_kind kind)
{
    oriel_surface *sf = oriel_xcalloc(1, sizeof(*sf));
    sf->id = s->next_surface_id++;
    sf->session = s;
    sf->ws_idx = 0;
    sf->info.kind = kind;
    oriel_list_append(&s->surfaces, &sf->link);
    oriel_map_set_u64(s->by_id, (uint64_t)sf->id, sf);
    return sf;
}

void oriel_session_remove_surface(oriel_session *s, oriel_surface *sf)
{
    if (!s || !sf) return;
    oriel_list_unlink(&sf->link);
    oriel_map_del_u64(s->by_id, (uint64_t)sf->id);
    free(sf);
}

oriel_output *oriel_session_add_output(oriel_session *s, const oriel_output_info *info)
{
    oriel_output *o = oriel_xcalloc(1, sizeof(*o));
    o->info = *info;
    o->session = s;
    o->visible_ws = 0;
    oriel_list_append(&s->outputs, &o->link);
    return o;
}

void oriel_session_remove_output(oriel_session *s, oriel_output *o)
{
    if (!s || !o) return;
    oriel_list_unlink(&o->link);
    free(o);
}

void oriel_session_set_backend_priv(oriel_session *s, void *priv)
{
    if (s) s->backend_priv = priv;
}

void *oriel_session_backend_priv(oriel_session *s)
{
    return s ? s->backend_priv : NULL;
}

void oriel_session_set_teardown(oriel_session *s, void (*fn)(oriel_session *s))
{
    if (s) s->backend_teardown = fn;
}
