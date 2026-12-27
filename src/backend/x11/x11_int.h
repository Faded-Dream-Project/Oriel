/* Oriel X11 backend internals — NOT installed, NOT public. */
#ifndef ORIEL_X11_INT_H
#define ORIEL_X11_INT_H

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/Xproto.h>
#include <X11/keysym.h>

#include "oriel/session.h"
#include "oriel/x11.h"
#include "oriel/roles.h"
#include "oriel/drag.h"
#include "oriel/map.h"
#include "oriel/list.h"

#include "wm/session_int.h"
#include "dyn.h"
#include "x11_font.h"

/* Managed window wrapper: session surface + X specifics. */
typedef struct oriel_xwin {
    oriel_surface    *surf;      /* session graph node         */
    oriel_toplevel   *toplevel;  /* §2.1 public role object    */

    Window            xid;
    Window            transient_for;
    bool              is_dock;
    bool              has_delete;
    bool              takes_focus;  /* WM_TAKE_FOCUS in WM_PROTOCOLS */
    bool              wants_input;  /* WM_HINTS Input field (default true) */
    bool              mapped;    /* last X map state we pushed   */
    bool              start_iconic;  /* WM_HINTS initial_state == Iconic */
    bool              wm_unmapping; /* we initiated the unmap (workspace switch) */
    bool              urgent;
    Window            frame;       /* decoration frame (None = unframed) */
    struct oriel_x11_font *title_font;  /* Xft font for the title bar */
    /* Per-window key bindings (v0.2.1): grabs taken on this window. */
    KeySym            win_keys[16];
    uint32_t          win_mods[16];
    size_t            nwin_keys;
    XSizeHints        hints;
    long              hints_flags;
    oriel_list_link   link;       /* x11.managed list */
} oriel_xwin;

#include "wm/session_priv.h"   /* oriel_object base + §2.4 ctx */

/* §3.1: per-backend MIT-SHM segment for the draw path (was a
 * file-scope static shared by every backend in the process). */
typedef struct oriel_x11_shm {
    XShmSegmentInfo seg;
    XImage         *img;
    size_t         capacity;
    bool           attached;
    int            last_w, last_h;
} oriel_x11_shm;

typedef struct oriel_x11_drag {
    /* §3.1: per-backend drag state (was a file-scope static); two
     * backends drag independently.  xid is the XID, never an
     * oriel_xwin*: the client can die mid-drag (DestroyNotify ->
     * unmanage -> free) and the drag state must not hold the freed
     * pointer (audit D1). */
    bool        active;
    bool        is_resize;
    Window      xid;
    int         last_x, last_y;      /* last root position            */
    oriel_drag_state drag;           /* neutral engine state          */
    Window      outline;             /* outline window (None if off)  */
    GC          outline_gc;
    bool        outline_on;
    Cursor      grab_cursor;
    Cursor      invisible_cursor;    /* during drags (None if off)    */
    int         orig_ws;             /* workspace at grab             */
} oriel_x11_drag;

struct oriel_x11 {
    oriel_object      obj;      /* base: destroy + tombstone        */
    oriel_grave       grave;    /* queued instead of freed (§2.4)    */
    Display          *dpy;
    Window            root;
    int               screen;
    int               fd;
    oriel_x11_caps    caps;
    oriel_x11_atoms   atoms;
    int               randr_event_base;
    int               xss_event_base;

    oriel_list        managed;    /* oriel_xwin.link */
    oriel_map        *by_window;  /* Window -> oriel_xwin* */

    oriel_session    *session;    /* attached session (NULL until attach) */
    uint32_t          loop_watch; /* id of the X fd watch */

    bool              have_redirect;  /* we own SubstructureRedirect */
    bool              decorations;    /* §3.1: per-backend toggle    */
    oriel_x11_drag    d;              /* §3.1: per-backend drag state */
    struct oriel_gpu *gpu;            /* §3.1: per-backend texture cache */
    oriel_x11_shm     shm;            /* §3.1: per-backend draw segment */
    Window            focus_pending;  /* window to focus on its MapNotify */
    unsigned long     last_event_time; /* ICCCM 4.1.7: real server
                                        * timestamp for focus requests
                                        * (0 = none seen: CurrentTime) */
    char             *wm_name;
    /* ICCCM 4.3: the WM_S<screen> manager selection (0 = not taken).
     * Owned by a dedicated invisible window so the takeover can be
     * observed and forced. */
    Atom              wm_selection;
    Window            wm_sel_win;

    /* system tray (optional; created by oriel_x11_attach_tray) */
    struct oriel_x11_tray *tray;
    /* drag-and-drop (optional; created on first DND API use) */
    struct oriel_x11_dnd  *dnd;
    /* clipboard manager (optional; created by oriel_x11_attach_clip) */
    struct oriel_x11_clip *clip;

    /* keyboard */
    KeySym           *grabbed_keysyms;   /* dynamic: no fixed cap */
    uint32_t         *grabbed_mods;
    size_t            ngrabbed;

    /* software rendering support */
    GC                gc;
};

/* x11.c */
void oriel_x11_handle_event(oriel_x11 *x, XEvent *ev);

/* window.c */
bool oriel_x11_manage_window(oriel_x11 *x, Window w);
bool oriel_x11_manage_window_full(oriel_x11 *x, Window w, bool from_map_request);
void oriel_x11_unmanage_window(oriel_x11 *x, Window w);
oriel_xwin *oriel_x11_find_win(oriel_x11 *x, Window w);
void oriel_x11_sync_hints(oriel_x11 *x, oriel_xwin *win);
void oriel_x11_update_name(oriel_x11 *x, oriel_xwin *win);
void oriel_x11_update_wm_class(oriel_x11 *x, oriel_xwin *win);
void oriel_x11_update_state(oriel_x11 *x, oriel_xwin *win);
void oriel_x11_sync_state_prop(oriel_x11 *x, oriel_xwin *win);

/* ewmh.c */
void oriel_x11_intern_atoms(oriel_x11 *x);
void oriel_x11_set_client_list(oriel_x11 *x);
void oriel_x11_set_active_window(oriel_x11 *x, Window w);
void oriel_x11_set_desktop_props(oriel_x11 *x, int n, int current);
void oriel_x11_read_state(oriel_x11 *x, oriel_xwin *win);

/* input.c */
bool oriel_x11_grab_key_on(oriel_x11 *x, XID window, uint32_t mods, uint32_t keysym);
void oriel_x11_ungrab_keys_on(oriel_x11 *x, XID window);
void oriel_x11_grab_buttons(oriel_x11 *x, Window w);
uint32_t oriel_x11_xstate_to_mods(oriel_x11 *x, unsigned int state);
KeySym oriel_x11_keycode_to_keysym(oriel_x11 *x, KeyCode code, unsigned int state);
void oriel_x11_dispatch_key(oriel_x11 *x, XKeyEvent *ev);
void oriel_x11_dispatch_button(oriel_x11 *x, XButtonEvent *ev);
void oriel_x11_dispatch_motion(oriel_x11 *x, XMotionEvent *ev);
uint32_t oriel_x11_xbutton_to_oriel_public(unsigned int button);

/* outputs.c */
void oriel_x11_detect_outputs(oriel_x11 *x);
void oriel_x11_handle_randr_events(oriel_x11 *x, XEvent *ev);
void oriel_x11_watch_randr(oriel_x11 *x);

/* decor.c */
int  oriel_x11_decor_metrics(const oriel_x11 *x, int *border, int *title_h);
bool oriel_x11_decor_frame(oriel_x11 *x, oriel_xwin *win);
void oriel_x11_decor_unframe(oriel_x11 *x, oriel_xwin *win);
void oriel_x11_decor_client_to_frame(int cx, int cy, int cw, int ch,
                                     int *fx, int *fy, int *fw, int *fh);
void oriel_x11_decor_frame_to_client(int fx, int fy, int fw, int fh,
                                     int *cx, int *cy, int *cw, int *ch);
void oriel_x11_decor_paint(oriel_x11 *x, oriel_xwin *win);

/* xcursor.c */
void oriel_x11_handle_idle_event(oriel_x11 *x, XEvent *ev);

/* session_glue.c */
const oriel_backend_ops *oriel_x11_backend_ops(void);
long oriel_x11_read_wm_desktop(oriel_x11 *x, Window w);

/* tray.c */
struct oriel_x11_tray;
bool oriel_x11_tray_handle_event_raw(struct oriel_x11_tray *t, XEvent *ev);

/* dnd.c */
struct oriel_x11_dnd;
struct oriel_x11_dnd *oriel_x11_dnd_ctx_new(oriel_x11 *x);
void oriel_x11_dnd_ctx_destroy(struct oriel_x11_dnd *d);
bool oriel_x11_dnd_handle_event_raw(struct oriel_x11_dnd *d, XEvent *ev);

/* clip.c */
struct oriel_x11_clip;
bool oriel_x11_clip_handle_event_raw(struct oriel_x11_clip *c, XEvent *ev);

#endif


/* interactive.c: cancel an active drag when its window is unmanaged
 * (audit D1: the client dying mid-drag). */
void x11_drag_window_gone(oriel_x11 *x, Window w);

/* window.c: maintain WM_STATE (ICCCM 4.1.3.1, audit D2). */
void x11_set_wm_state(oriel_x11 *x, oriel_xwin *win, long state);
void oriel_x11_send_synthetic_configure(oriel_x11 *x, oriel_xwin *win);
void oriel_x11_apply_focus(oriel_x11 *x, oriel_xwin *win);
void oriel_x11_install_colormaps(oriel_x11 *x, oriel_xwin *win);
void oriel_x11_refresh_colormaps(oriel_x11 *x);
/* x11.c: iconify/restore on client request (ICCCM 4.1.4, audit D2). */
void x11_iconify_win(oriel_x11 *x, oriel_xwin *win);
void x11_restore_win(oriel_x11 *x, oriel_xwin *win);
