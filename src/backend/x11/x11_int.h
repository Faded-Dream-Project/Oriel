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
#include "oriel/map.h"
#include "oriel/list.h"

#include "wm/session_int.h"
#include "dyn.h"

/* Managed window wrapper: session surface + X specifics. */
typedef struct oriel_xwin {
    oriel_surface    *surf;      /* session graph node         */
    Window            xid;
    Window            transient_for;
    bool              is_dock;
    bool              has_delete;
    XSizeHints        hints;
    long              hints_flags;
    oriel_list_link   link;       /* x11.managed list */
} oriel_xwin;

struct oriel_x11 {
    Display          *dpy;
    Window            root;
    int               screen;
    int               fd;
    oriel_x11_caps    caps;
    oriel_x11_atoms   atoms;

    oriel_list        managed;    /* oriel_xwin.link */
    oriel_map        *by_window;  /* Window -> oriel_xwin* */

    oriel_session    *session;    /* attached session (NULL until attach) */
    uint32_t          loop_watch; /* id of the X fd watch */

    bool              have_redirect;  /* we own SubstructureRedirect */
    Window            focus_pending;  /* window to focus on its MapNotify */
    char             *wm_name;

    /* keyboard */
    KeySym            grabbed_keysyms[64];
    uint32_t          grabbed_mods[64];
    size_t            ngrabbed;

    /* software rendering support */
    GC                gc;
    XVisualInfo       visinfo_stub_unused;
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

/* ewmh.c */
void oriel_x11_intern_atoms(oriel_x11 *x);
void oriel_x11_set_client_list(oriel_x11 *x);
void oriel_x11_set_active_window(oriel_x11 *x, Window w);
void oriel_x11_set_desktop_props(oriel_x11 *x, int n, int current);
void oriel_x11_read_state(oriel_x11 *x, oriel_xwin *win);

/* input.c */
void oriel_x11_grab_buttons(oriel_x11 *x, Window w);
uint32_t oriel_x11_xstate_to_mods(oriel_x11 *x, unsigned int state);
KeySym oriel_x11_keycode_to_keysym(oriel_x11 *x, KeyCode code, unsigned int state);
void oriel_x11_dispatch_key(oriel_x11 *x, XKeyEvent *ev);
void oriel_x11_dispatch_button(oriel_x11 *x, XButtonEvent *ev);
void oriel_x11_dispatch_motion(oriel_x11 *x, XMotionEvent *ev);
uint32_t oriel_x11_xbutton_to_oriel_public(unsigned int button);

/* outputs.c */
void oriel_x11_detect_outputs(oriel_x11 *x);

#endif
