/* Oriel internal: full definitions of the session object graph.
 *
 * The public header keeps these opaque; session.c and the backends
 * include this file to build/inspect the graph.  NEVER installed.
 */
#ifndef ORIEL_SESSION_PRIV_H
#define ORIEL_SESSION_PRIV_H

#include "oriel/session.h"
#include "oriel/signal.h"
#include "oriel/object.h"
#include "oriel/loop.h"
#include "oriel/map.h"
#include "oriel/layout.h"

/* §2.4: a grave entry is embedded in every destroyable graph object.
 * Destroyed at callback depth > 0, the object is unlinked now but its
 * memory only freed when the outermost callback returns (the flush,
 * in destroy order).  The free_fn receives the object pointer. */
typedef struct oriel_grave {
    oriel_list_link link;          /* owner ctx.graveyard */
    void           *obj;
    void          (*free_fn)(void *obj);
} oriel_grave;

/* The dispatch context of the session graph: callback nesting depth
 * plus the queue of objects waiting to be freed (§2.4).  The session
 * owns exactly one; with a standalone oriel_x11 (no session), the
 * backend owns the context instead. */
typedef struct oriel_dispatch_ctx oriel_dispatch_ctx;

struct oriel_dispatch_ctx {
    int        depth;              /* 0 = plain user code */
    oriel_list graveyard;          /* oriel_grave.link, FIFO */
    oriel_grave *terminal;         /* the grave whose free ends the
                                      flush (the ctx's owner: the
                                      session queues itself last) */
};

/* §2.4 core, shared by every typed destructor.  begin_destroy emits
 * the destroy signal while the object is intact and marks the
 * tombstone (re-entrant destroy is a no-op); release frees — deferred
 * to the owner's graveyard when a callback is running, or when the
 * object is standalone (owner NULL, §2.4) it frees now.  Typed
 * destructors that need teardown between signal and free call the two
 * halves; simple ones call oriel_object_destroy. */
void oriel_object_begin_destroy(oriel_object *o);
void oriel_object_release(oriel_object *o, oriel_grave *grave);
void oriel_object_destroy(oriel_object *o, oriel_grave *grave);

/* Init the base of a graph object (owner = the session's ctx). */
void oriel_object_init(oriel_object *o, const oriel_object_type *type,
                       struct oriel_dispatch_ctx *owner);

struct oriel_output {
    oriel_object         obj;      /* base: destroy + tombstone      */
    oriel_list_link      link;     /* session.outputs */
    oriel_output_info    info;
    int                  visible_ws;
    oriel_output_reserved reserved;   /* §6.1: exclusive edges */
    oriel_session       *session;
    oriel_grave          grave;    /* queued instead of freed (§2.4) */
};

struct oriel_surface {
    oriel_object         obj;      /* base: destroy + tombstone      */
    oriel_list_link      link;     /* session.surfaces (global) */
    oriel_list_link      ws_link;  /* reserved for per-workspace lists */
    oriel_surface_info   info;
    oriel_surface_id     id;
    int                  ws_idx;
    int                  role_kind;   /* oriel_role_kind (§5) */
    void                *role_obj;    /* oriel_toplevel/popup/layer  */
    bool                 output_assigned;  /* explicit membership    */
    uint32_t             output_id;        /* valid when assigned    */   /* -1 = unassigned */
    oriel_session       *session;
    oriel_rect           pending;  /* uncommitted geometry */
    bool                 geom_dirty;
    /* Geometry before a fullscreen/maximize grant (EWMH: the WM
     * restores it when the last filling state is left). */
    oriel_rect           saved_geom;
    bool                 saved_geom_valid;
    bool                 state_dirty; /* backend state push pending */
    bool                 visible;  /* last committed visibility state */
    bool                 map_dirty;/* visibility needs a backend push */
    oriel_grave          grave;    /* queued instead of freed (§2.4) */
};

struct oriel_workspace {
    oriel_object  obj;             /* base: destroy + tombstone      */
    oriel_ws_state state;
    /* Membership iteration (oriel_workspace_*_surface): surfaces carry
     * ws_idx; the workspace needs its session + index to find them. */
    struct oriel_session *session;
    int                   idx;
    /* Workspace membership is tracked per surface (ws_idx); the workspace
     * itself holds layout state only.  Heap-allocated and pointer-stable
     * across set_workspace_count (§6: no renumbering under DEs). */
    oriel_grave     grave;         /* queued instead of freed (§2.4) */
};

/* Backend operations, installed by a backend at attach time.  All hooks
 * are optional (NULL = bookkeeping only, used by the NONE backend). */
typedef struct oriel_backend_ops {
    /* Push committed geometry to the real window (move/resize). */
    void (*apply_geometry)(oriel_session *s, oriel_surface *sf);
    /* Map/unmap the real window for workspace visibility. */
    void (*set_visible)(oriel_session *s, oriel_surface *sf, bool visible);
    /* Surface moved to another workspace (X11: _NET_WM_DESKTOP). */
    void (*surface_workspace)(oriel_session *s, oriel_surface *sf, int ws);
    /* Visible workspace changed somewhere (X11: _NET_CURRENT_DESKTOP). */
    void (*desktop_changed)(oriel_session *s, int current);
    /* Ask the client to close (X11: WM_DELETE_WINDOW; Wayland:
     * xdg_toplevel.close).  NULL = backend cannot close politely. */
    void (*close_surface)(oriel_session *s, oriel_surface *sf);
    /* Real input focus follows the session focus order (X11:
     * XSetInputFocus; Wayland: wl_keyboard.enter).  NULL = backend
     * has no input focus of its own. */
    void (*focus_surface)(oriel_session *s, oriel_surface *sf);
    /* Grant a MOVE/RESIZE request (§4): begin the interactive drag.
     * NULL = the backend cannot drag interactively. */
    bool (*begin_drag)(oriel_session *s, oriel_surface *sf, bool resize,
                       uint32_t serial, uint32_t edges);
    /* Surface state flags changed (§4 grants): X11 writes
     * _NET_WM_STATE; Wayland sends a configure with the state array.
     * NULL = bookkeeping only. */
    void (*surface_state)(oriel_session *s, oriel_surface *sf);
    /* COMMITTED MEANS ON THE WIRE.  Called at the end of
     * oriel_session_commit: without it the ops' requests sit in the
     * backend's output buffer until some unrelated X event makes the
     * loop read (and flush) -- a DE that calls commit directly and
     * reads the server (or a client waiting for its ConfigureNotify
     * / WM_STATE / unmap) sees stale state.  NULL = the backend
     * flushes on its own. */
    void (*flush)(oriel_session *s);
} oriel_backend_ops;

/* §4: dispatch a request event (sf == NULL -> session-scoped).
 * Backends call this with the protocol translation filled in. */
void oriel_session_request(oriel_session *s, oriel_surface *sf,
                           const oriel_request *req);

/* §7: layouts registered per session (grown with realloc). */
typedef struct oriel_layout_reg {
    const struct oriel_layout_impl *impl;
} oriel_layout_reg;

struct oriel_session {
    oriel_backend_kind     backend;
    oriel_loop            *loop;
    oriel_layout_reg      *layouts;   /* §7: per session, no global registry */
    int                    nlayouts, layout_cap;
    oriel_list             outputs;    /* oriel_output.link */
    oriel_list             surfaces;   /* oriel_surface.link */
    oriel_workspace      **workspaces; /* heap, pointer-stable entries */
    int                    nworkspaces;
    oriel_map             *by_id;      /* surface id -> oriel_surface* */

    const oriel_backend_ops *backend_ops;
    bool                   desktop_dirty;  /* visible ws changed, needs sync */

    /* The DE's event listeners: wrappers around (handler, ud), one
     * heap allocation each, a plain signal — no fixed cap, removable
     * at any time (§2.2).  oriel_session_dispatch is the only emitter,
     * with a consume latch (§2.2: first listener returning true stops
     * the chain). */
    oriel_signal           listeners;
    oriel_object           obj;        /* base: destroy + tombstone,
                                          fires while children live
                                          (§2.5) */
    struct oriel_dispatch_ctx ctx;    /* §2.4 depth + graveyard       */
    oriel_grave            grave;     /* the session queues itself last */

    bool                   running;
    void                  *backend_priv;
    /* Backend teardown: called by session_destroy BEFORE the loop is
     * freed, so backends can unwatch their fds cleanly. */
    void                 (*backend_teardown)(oriel_session *s);
    uint64_t               next_surface_id;
};

#endif
