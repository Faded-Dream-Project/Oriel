/* Oriel Wayland compositor internals — NOT installed, NOT public.
 *
 * State shapes shared by server.c (core globals), server_xdg.c (shell
 * state machines), server_input.c (seat + keymap), server_glue.c
 * (session backend ops + composition) and server_nested.c.
 */
#ifndef ORIEL_COMP_INT_H
#define ORIEL_COMP_INT_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <poll.h>

#include <wayland-server.h>

#include "oriel/compositor.h"
#include "oriel/session.h"
#include "oriel/roles.h"
#include "oriel/list.h"
#include "oriel/render.h"
    /* map.h is heavyweight (string + u64 modes); compositor keeps
     * intrusive lists + direct pointers, matching the session style. */
#include "wm/session_priv.h"   /* oriel_backend_ops */

/* ---- helper --------------------------------------------------------------- */

/* Iterate the session surface list safely. */
#define comp_for_each_surface(S, SF) \
    for (oriel_surface *(SF) = oriel_session_first_surface((S)); (SF); \
         (SF) = oriel_session_next_surface((S), (SF)))

/* ---- client ------------------------------------------------------------ */

/* One connected Wayland client process.  This IS the public opaque
 * oriel_comp_client (the header only forward-declares it), so the
 * introspection functions dereference it directly. */
typedef struct comp_client {
    struct wl_client      *wl;         /* NULL once the client died */
    oriel_comp            *comp;
    oriel_list_link        link;        /* comp->clients */
    bool                   dead;        /* destroy signal seen */

    /* Every resource this client created that the compositor tracks. */
    oriel_list             surfaces;    /* comp_surface */
    struct wl_listener     destroy_listener;

    /* WM-facing identity, filled from the first xdg toplevel. */
    char                   appid[64];
    char                   title[128];
    bool                   has_toplevel;

    /* The session surface this client's main xdg toplevel maps to. */
    oriel_surface          *session_sf;
} comp_client;
/* oriel_comp_client (public opaque) is this same struct: the public
 * header's typedef names `struct comp_client`. */

/* ---- surface ------------------------------------------------------------ */

/* ---- wl_buffer lifetime -------------------------------------------- */

/* The client may destroy a wl_buffer while the compositor still
 * references it (attached-pending, committed current, or held by a
 * sync-mode subsurface cache).  Without a watch, the stored
 * struct wl_resource * dangles: wl_buffer_send_release on a freed
 * resource crashes, and reads of the pool mapping SIGBUS once
 * libwayland unmaps it.  Each tracked slot gets one watch; the destroy
 * listener forgets the reference (and any state derived from the
 * mapping) when the resource dies.  The surface structs below embed
 * their watches; the tag pointers here are completed by their typedefs
 * further down. */
typedef struct comp_buf_watch {
    struct wl_listener  listener;   /* FIRST member: (comp_buf_watch *)l */
    struct comp_surface    *cs;     /* surface owning the tracked slot  */
    struct comp_subsurface *sub;    /* subsurface cache owner, or NULL  */
    bool                pending;    /* cs->pending_buffer vs cs->buffer */
    struct wl_resource *res;        /* watched resource, NULL = idle    */
} comp_buf_watch;

void comp_buf_watch_init(comp_buf_watch *w, struct comp_surface *cs,
                         struct comp_subsurface *sub, bool pending);
/* Watch 'res' (NULL stops watching).  No-op when already watching it. */
void comp_buf_watch_set(comp_buf_watch *w, struct wl_resource *res);
/* Release the current buffer back to the client (event + unwatch) and
 * forget every field derived from the pool mapping. */
void comp_surface_release_buffer(struct comp_surface *cs);
/* Free the compositor-owned pixbuf wrapper header of the current
 * buffer (the pixels belong to the client's pool mapping). */
void comp_surface_drop_pixbuf(struct comp_surface *cs);

/* Buffer lifecycle: a wl_shm buffer the client attached.  Mapping is
 * provided by libwayland's built-in shm (wl_shm_buffer_*).  'commit'
 * makes it current; wl_buffer.release is sent when the compositor is
 * done with it. */
typedef struct comp_buffer {
    struct wl_resource    *shm_buffer;   /* wl_buffer resource        */
    int32_t                width, height;
    int32_t                stride;
    uint32_t               format;       /* wl_shm format enum        */
    void                  *data;          /* pool mapping (libwayland)  */
} comp_buffer;

/* Server-side wl_surface state. */
typedef struct comp_surface {
    struct wl_resource    *res;         /* wl_surface resource        */
    comp_client           *client;
    oriel_comp            *comp;
    oriel_list_link        link;        /* client->surfaces           */
    oriel_list_link        global_link; /* comp->all_surfaces         */

    /* pending (attached, not yet committed) */
    struct wl_resource    *pending_buffer;
    int32_t                pending_dx, pending_dy;
    comp_buf_watch         pend_watch;   /* watches pending_buffer     */
    bool                   pending_detach;   /* attach(NULL) pending   */

    /* committed state */
    comp_buffer            buffer;      /* current wl_shm buffer      */
    comp_buf_watch         cur_watch;   /* watches buffer.shm_buffer  */
    bool                   has_buffer;
    bool                   pixbuf_valid;  /* as_pixbuf is fresh        */
    oriel_pixel_buffer    *as_pixbuf;   /* zero-copy wrap of buffer.data */

    /* damage accumulated between commits (bounding box) */
    bool                   damage_valid;
    int32_t                damage_x, damage_y, damage_w, damage_h;

    /* role */
    enum {
        SURFACE_ROLE_NONE = 0,
        SURFACE_ROLE_XDG_TOPLEVEL,
        SURFACE_ROLE_XDG_POPUP,
        SURFACE_ROLE_CURSOR,
        SURFACE_ROLE_SUBSURFACE,   /* child of another comp_surface   */
        SURFACE_ROLE_LAYER,        /* §6.1 zwlr_layer_surface_v1 chrome */
    } role;
    void                  *role_data;   /* xdg_role*                  */
    struct wl_resource    *xdg_surface_res; /* when an xdg role is set */
    bool                   role_ever_assigned; /* reject role reuse   */

    /* subsurface state: this surface as a child, and its children */
    struct comp_subsurface *sub;    /* comp_subsurface (opaque impl) */
    oriel_list             subsurfaces; /* children (comp_subsurface)  */
} comp_surface;

/* ---- subsurface ----------------------------------------------------------- */

/* One wl_subsurface: a child wl_surface rendered relative to a parent.
 * Positions are pending until the parent commits; sync mode caches the
 * child's attached buffers until then (spec default). */
typedef struct comp_subsurface {
    struct wl_resource    *res;    /* wl_subsurface resource          */
    comp_surface          *parent;
    comp_surface          *child;  /* the child's wl_surface wrapper   */
    int32_t                pending_x, pending_y;
    int32_t                x, y;   /* applied position (parent space)  */
    bool                   sync;   /* default: sync (spec)             */
    struct wl_resource    *cached_buffer;  /* sync-held attach         */
    comp_buf_watch         cache_watch;    /* watches cached_buffer    */
    bool                   cached_detach; /* sync-held attach(NULL)   */
    int32_t                cached_dx, cached_dy;
    oriel_list_link        link;   /* parent->subsurfaces               */
} comp_subsurface;

/* ---- xdg role state ---------------------------------------------------- */

typedef enum {
    ROLE_KIND_TOPLEVEL = 0,
    ROLE_KIND_POPUP,
} xdg_role_kind;

typedef struct xdg_role {
    /* §2.1/§5 public role objects: exactly one is live, by role_kind
     * (popups never own a session surface; their object is reached
     * via comp_surface_first_popup). */
    oriel_toplevel        pub_tl;
    oriel_popup           pub_pp;
    comp_surface          *surface;      /* back-pointer (NULL once the
                                            wl_surface died first)     */
    oriel_comp            *comp;         /* teardown without surface  */
    comp_client           *client;       /* teardown without surface  */
    struct wl_resource    *role_res;     /* xdg_toplevel/popup res   */
    struct wl_resource    *xdg_surface;  /* the xdg_surface resource */
    xdg_role_kind          role_kind;
    bool                   configured;   /* got first configure       */
    bool                   acked;        /* client acked it          */
    uint32_t               last_configure_serial;
    uint32_t               acked_serial;
    uint32_t               last_pong_serial;

    /* toplevel-specific */
    int32_t                min_w, min_h, max_w, max_h;
    bool                   fullscreen_requested;
    bool                   maximized_requested;
    bool                   closed_sent;

    /* set_window_geometry */
    int32_t                win_x, win_y, win_w, win_h;

    /* popup-specific */
    struct wl_resource    *parent_popup; /* popup parent surface res */
    int32_t                popup_x, popup_y;
    void                  *positioner_data; /* comp_positioner*      */

    char                   title[128];
    char                   appid[64];
    oriel_surface          *session_sf;   /* the managed window      */

    /* last geometry / state pushed by a configure (dedup) */
    int32_t                pending_w, pending_h;
    uint32_t               pending_states;
} xdg_role;

xdg_role *comp_xdg_role_of(comp_surface *cs);

/* §6.1 layer-shell chrome role (see server_layer.c). */
typedef struct layer_role {
    oriel_layer_surface pub;        /* §2.1 public shape */
    comp_surface        *surface;   /* back-pointer; NULL once the
                                       wl_surface died first */
    oriel_comp          *comp;
    struct wl_resource  *role_res;  /* zwlr_layer_surface_v1 */
    oriel_output        *output;    /* fixed at bind time */
    int                  layer;     /* BACKGROUND..OVERLAY */
    uint32_t             anchor;
    int32_t              zone;      /* px; -1 = none of its own */
    uint32_t             req_w, req_h;  /* set_size (0 = fill) */
    bool                 configured;
    uint32_t             last_serial;
    oriel_surface       *session_sf;   /* the DOCK-role chrome */
    oriel_list_link      link;      /* comp->layer_surfaces, map order */
} layer_role;

/* The xdg_role of a comp_surface, NULL unless it really is one: a
 * LAYER surface's role_data is a layer_role* -- reading it as an
 * xdg_role* is a type confusion (ASan: heap-buffer-overflow). */
xdg_role *comp_xdg_of(comp_surface *cs);

/* ---- seat / input ------------------------------------------------------- */

/* Per-client input resources (wl_pointer/wl_keyboard/wl_touch). */
typedef struct comp_input_res {
    struct wl_resource    *res;
    struct wl_client      *client;
    int                     type;      /* pointer/keyboard/touch       */
    struct wl_list          link;      /* comp->input_res (wl_list)    */
} comp_input_res;

/* zwp_relative_pointer_v1 subscriber. */
typedef struct comp_rel_ptr {
    struct wl_resource    *res;
    struct wl_client      *client;
    struct wl_list         link;      /* comp->relative_pointers      */
} comp_rel_ptr;

/* Active pointer constraint (locked or confined). */
typedef struct comp_constraint {
    struct wl_resource    *res;
    struct wl_client      *client;
    struct wl_resource    *surface;
    struct wl_list         link;      /* comp->constraints            */
} comp_constraint;

typedef struct comp_seat {
    oriel_comp            *comp;
    int32_t                px, py;       /* compositor-global pointer */
    uint32_t               mods_depressed, mods_latched, mods_locked;
    uint32_t               group;
    uint32_t               oriel_mods;   /* ORIEL_MOD_* mirror        */
    /* keyboard/pointer focus targets (comp_surface) */
    comp_surface          *kb_focus;
    comp_surface          *ptr_focus;
} comp_seat;

/* ---- compositor --------------------------------------------------------- */

struct oriel_comp {
    oriel_object            obj;   /* base: destroy + tombstone      */
    struct comp_inputdev  *inputdev; /* §3.1: per-compositor devices */
    oriel_grave             grave;
    struct wl_display      *display;
    struct wl_event_loop   *evloop;      /* libwayland's own loop -- we
                                            bridge it into oriel_loop via
                                            the socket fd watch        */
    struct wl_event_source *conn_source; /* accept-new-clients source */
    char                   socket_name[64];
    bool                    socket_created;

    oriel_session          *session;
    oriel_loop             *loop;

    oriel_comp_config      cfg;

    /* outputs */
    struct wl_global       *output_global;
    int32_t                 out_w, out_h, out_refresh;

    /* globals */
    struct wl_global       *compositor_global;
    struct wl_global       *shm_global;
    struct wl_global       *seat_global;
    struct wl_global       *xdg_wm_base_global;
    struct wl_global       *layer_shell_global;   /* §6.1 chrome */
    oriel_list              layer_surfaces;  /* layer_role.link, map order */
    struct wl_global       *pc_global;    /* pointer-constraints      */
    struct wl_global       *rp_global;    /* relative-pointer          */
    struct wl_global       *subcompositor_global;

    oriel_list              clients;      /* comp_client                */
    oriel_list              all_surfaces; /* every comp_surface         */
    size_t                  nclients;

    struct wl_listener      client_created_listener;

    /* software framebuffer (headless + nested upload) */
    oriel_pixel_buffer      *fb;
    bool                    fb_dirty;

    /* seat state (compositor-global; one seat for v0.4) */
    comp_seat               seat;
    /* Re-entrancy guard: oriel_comp_* input functions echo the event
     * into the session handler chain (WM policy sees keys).  While set,
     * a nested-mode input bridge must NOT feed the echo back into
     * oriel_comp_* — that is unbounded recursion (stack overflow). */
    bool                    input_echo;
    struct wl_list          input_res;         /* comp_input_res       */
    struct wl_list          relative_pointers; /* comp_rel_ptr         */
    struct wl_list          constraints;       /* comp_constraint      */
    uint32_t                serial;       /* global input serial      */
    uint32_t                keymap_fd;    /* memfd with served keymap */
    size_t                  keymap_len;
    char                    keymap_str[32768];

    /* nested mode */
    bool                    nested;
    oriel_wl_conn           *host_conn;
    struct oriel_wl_window  *host_window;
    oriel_wl_shm_buffer     *host_shm;
    uint32_t                host_watch;

    /* frame callbacks pending on the compositor's own output */
    struct wl_list          frame_callbacks; /* wl_list of frame_cb   */

    /* backend ops installed on the session */
    const oriel_backend_ops *ops;

    /* loop bridge: watch id of libwayland's event loop fd */
    uint32_t                evloop_watch;
};

/* frame callback entry */
typedef struct frame_cb {
    struct wl_resource     *res;    /* wl_callback resource            */
    struct wl_list          link;   /* comp->frame_callbacks (wl_list) */
} frame_cb;
void comp_frame_cb_destroy(struct wl_resource *res);

/* ---- server.c (core globals) -------------------------------------------- */

/* The wl_display of a compositor (tests: manual flush/driver loop). */
struct wl_display *comp_display(oriel_comp *c);

comp_surface *comp_surface_from_res(struct wl_resource *res);
void comp_frame_cb_destroy(struct wl_resource *res);
void comp_send_frame_done_all(oriel_comp *c);
void comp_surface_destroyed(comp_surface *cs);
void comp_protocol_error(struct wl_resource *res, uint32_t code,
                         const char *msg);
uint32_t comp_next_serial(oriel_comp *c);

/* Bind-time helpers used by several modules. */
comp_client *comp_find_client(oriel_comp *c, struct wl_client *wl);
/* Free dead clients whose surfaces are gone (see server.c). */
void comp_sweep_dead_clients(oriel_comp *c);
void comp_client_destroy(comp_client *cl);

/* ---- server_xdg.c -------------------------------------------------------- */

oriel_popup *comp_surface_first_popup(const oriel_surface *sf);
void comp_layer_init(oriel_comp *c);
void comp_layer_finish(oriel_comp *c);
void comp_layer_on_commit(comp_surface *cs);
void comp_layer_surface_destroyed(comp_surface *cs);
void comp_layer_layout(oriel_comp *c);
void comp_xdg_init(oriel_comp *c);
void comp_xdg_finish(oriel_comp *c);
void comp_xdg_surface_destroyed(comp_surface *cs);
void comp_xdg_on_commit(comp_surface *cs);

/* Schedule a configure event for the toplevel/popup owning 'sf'. */
void comp_xdg_configure_session_surface(oriel_session *s, oriel_surface *sf,
                                        int32_t w, int32_t h);
uint32_t comp_xdg_state_bits(oriel_comp *c, comp_surface *cs,
                             oriel_surface *sf);
/* Does this session surface have an xdg role attached? */
bool comp_xdg_has_role(const oriel_surface *sf);

/* ---- server_input.c ------------------------------------------------------

   (functions declared in the module itself; keymap helper shared with
   the client toolkit: evdev code -> X keysym, from scratch, US layout) */

uint32_t oriel_wl_keycode_to_keysym(uint32_t evdev_code, bool shift);
comp_surface *comp_surface_for_sf(oriel_comp *c, oriel_surface *sf);
void comp_seat_set_kb_focus(oriel_comp *c, comp_surface *cs);
void comp_input_init(oriel_comp *c);
void comp_input_finish(oriel_comp *c);

/* ---- server_glue.c ------------------------------------------------------- */

void comp_glue_install(oriel_comp *c);
void comp_glue_uninstall(oriel_comp *c);
void comp_glue_teardown(oriel_session *s);
/* Compose into c->fb from the session's visible surfaces. */
void comp_glue_render_frame(oriel_comp *c);
/* Attach/detach the internal xdg_role from the session surface. */
void comp_glue_surface_mapped(comp_surface *cs);
void comp_glue_surface_unmapped(comp_surface *cs);

/* ---- server_nested.c ------------------------------------------------------ */

bool comp_nested_init(oriel_comp *c, const char *host_socket);
void comp_nested_finish(oriel_comp *c);

/* ---- server_subsurface.c -------------------------------------------------- */

void comp_subsurface_init(oriel_comp *c);
/* Surface teardown: detach from the parent tree, free orphan entries. */
void comp_subsurface_surface_destroyed(comp_surface *cs);
/* Parent committed: apply pending positions + release sync caches. */
void comp_subsurface_parent_committed(comp_surface *parent);
/* Sync-mode attach interception (see server.c's commit path). */
bool comp_subsurface_child_attach(comp_surface *child,
                                  struct wl_resource **buffer_io,
                                  int32_t *dx_io, int32_t *dy_io);
/* Render the subsurface tree of 'parent' (recursive, list order). */
void comp_subsurface_render(oriel_comp *c, oriel_pixel_buffer *fb,
                            const comp_surface *parent,
                            int32_t px, int32_t py);

/* ---- server_inputdev.c ---------------------------------------------------- */

/* The shared input-device state (raw evdev fallback).  comp_inputdev_syn
 * applies one completed event batch: REL batches are deltas, ABS batches
 * are positions.  Unit tests drive it directly. */
struct comp_inputdev {
    oriel_comp   *comp;
    void         *li_ctx;    /* libinput path context (§3.1)   */
    uint32_t      li_watch; /* its loop watch id              */
    /* raw evdev: dynamic (fixed-limit removal; was [32] arrays) */
    int          *fds;            /* watched /dev/input/event* fds     */
    uint32_t     *watches;
    int           nfd;
    /* per-device ABS_X/Y ranges (EVIOCGABS): tablet/touchpanel units
     * must be scaled onto the output, not used as screen coordinates */
    int          *ax_min, *ax_max, *ay_min, *ay_max;
    /* pointer accumulators (evdev REL -> deltas; EV_ABS -> position) */
    int32_t       px, py;
    bool          batch_abs;   /* this event batch carried ABS_X/Y */
    /* range of the device feeding the current batch (set at EV_ABS) */
    int32_t       bx_min, bx_max, by_min, by_max;
    /* touch contact: batched to SYN_REPORT (kernel reports ABS then
     * BTN_TOUCH then SYN; emitting at BTN_TOUCH sent pre-batch coords
     * and raw device units -- audit C6) */
    bool          touch_pend, touch_down;
    int32_t       touch_id;
    bool          use_libinput;
};
typedef struct comp_inputdev comp_inputdev;
void comp_inputdev_syn(comp_inputdev *d);

int  oriel_comp_inputdev_open(oriel_comp *c);
void oriel_comp_inputdev_close(oriel_comp *c);

/* ---- server_egl.c --------------------------------------------------------- */

/* Present through EGL when usable; false = caller uses wl_shm. */
bool oriel_comp_egl_present(oriel_comp *c);

#endif
