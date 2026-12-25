/* Oriel internal: full definitions of the session object graph.
 *
 * The public header keeps these opaque; session.c and the backends
 * include this file to build/inspect the graph.  NEVER installed.
 */
#ifndef ORIEL_SESSION_PRIV_H
#define ORIEL_SESSION_PRIV_H

#include "oriel/session.h"
#include "oriel/signal.h"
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
struct oriel_dispatch_ctx {
    int        depth;              /* 0 = plain user code */
    oriel_list graveyard;          /* oriel_grave.link, FIFO */
};

struct oriel_output {
    oriel_list_link      link;     /* session.outputs */
    oriel_output_info    info;
    int                  visible_ws;
    oriel_session       *session;
    oriel_signal         destroy;  /* fires while intact (§2.3) */
    bool                 tombstoned;
    oriel_grave          grave;    /* queued instead of freed (§2.4) */
};

struct oriel_surface {
    oriel_list_link      link;     /* session.surfaces (global) */
    oriel_list_link      ws_link;  /* reserved for per-workspace lists */
    oriel_surface_info   info;
    oriel_surface_id     id;
    int                  ws_idx;
    bool                 output_assigned;  /* explicit membership    */
    uint32_t             output_id;        /* valid when assigned    */   /* -1 = unassigned */
    oriel_session       *session;
    oriel_rect           pending;  /* uncommitted geometry */
    bool                 geom_dirty;
    bool                 visible;  /* last committed visibility state */
    bool                 map_dirty;/* visibility needs a backend push */
    oriel_signal         destroy;  /* fires while intact (§2.3) */
    bool                 tombstoned;
    oriel_grave          grave;    /* queued instead of freed (§2.4) */
};

struct oriel_workspace {
    oriel_ws_state state;
    /* Membership iteration (oriel_workspace_*_surface): surfaces carry
     * ws_idx; the workspace needs its session + index to find them. */
    struct oriel_session *session;
    int                   idx;
    /* Workspace membership is tracked per surface (ws_idx); the workspace
     * itself holds layout state only.  Heap-allocated and pointer-stable
     * across set_workspace_count (§6: no renumbering under DEs). */
    oriel_signal    destroy;       /* fires while intact (§2.3) */
    bool            tombstoned;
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
} oriel_backend_ops;

struct oriel_session {
    oriel_backend_kind     backend;
    oriel_loop            *loop;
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
    oriel_signal           destroy;    /* fires while children live (§2.5) */
    bool                   tombstoned;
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
