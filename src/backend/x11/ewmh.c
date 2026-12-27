/* EWMH property bookkeeping — see x11_int.h. */
#include "x11_int.h"

#include <string.h>

#include "oriel/log.h"
#include "oriel/util.h"

__attribute__((visibility("hidden"))) void oriel_x11_intern_atoms(oriel_x11 *x)
{
    oriel_x11_atoms *a = &x->atoms;
    a->net_supported            = XInternAtom(x->dpy, "_NET_SUPPORTED", False);
    a->net_active_window        = XInternAtom(x->dpy, "_NET_ACTIVE_WINDOW", False);
    a->net_client_list          = XInternAtom(x->dpy, "_NET_CLIENT_LIST", False);
    a->net_wm_name              = XInternAtom(x->dpy, "_NET_WM_NAME", False);
    a->net_wm_icon              = XInternAtom(x->dpy, "_NET_WM_ICON", False);
    a->net_wm_state             = XInternAtom(x->dpy, "_NET_WM_STATE", False);
    a->net_wm_state_fullscreen  = XInternAtom(x->dpy, "_NET_WM_STATE_FULLSCREEN", False);
    a->net_wm_state_above       = XInternAtom(x->dpy, "_NET_WM_STATE_ABOVE", False);
    a->net_wm_state_below       = XInternAtom(x->dpy, "_NET_WM_STATE_BELOW", False);
    a->net_wm_state_urgent      = XInternAtom(x->dpy, "_NET_WM_STATE_URGENT", False);
    a->net_wm_state_sticky      = XInternAtom(x->dpy, "_NET_WM_STATE_STICKY", False);
    a->net_wm_state_demands_attention =
        XInternAtom(x->dpy, "_NET_WM_STATE_DEMANDS_ATTENTION", False);
    a->net_wm_state_max_vert   = XInternAtom(x->dpy, "_NET_WM_STATE_MAXIMIZED_VERT", False);
    a->net_wm_state_max_horz   = XInternAtom(x->dpy, "_NET_WM_STATE_MAXIMIZED_HORZ", False);
    a->net_wm_strut_partial    = XInternAtom(x->dpy, "_NET_WM_STRUT_PARTIAL", False);
    a->net_wm_strut            = XInternAtom(x->dpy, "_NET_WM_STRUT", False);
    a->net_close_window        = XInternAtom(x->dpy, "_NET_CLOSE_WINDOW", False);
    a->net_wm_moveresize       = XInternAtom(x->dpy, "_NET_WM_MOVERESIZE", False);
    a->net_wm_window_type       = XInternAtom(x->dpy, "_NET_WM_WINDOW_TYPE", False);
    a->net_wm_window_type_dock  = XInternAtom(x->dpy, "_NET_WM_WINDOW_TYPE_DOCK", False);
    a->net_wm_window_type_bar   = XInternAtom(x->dpy, "_NET_WM_WINDOW_TYPE_BAR", False);
    a->net_wm_window_type_dialog= XInternAtom(x->dpy, "_NET_WM_WINDOW_TYPE_DIALOG", False);
    a->net_wm_window_type_utility = XInternAtom(x->dpy, "_NET_WM_WINDOW_TYPE_UTILITY", False);
    a->net_wm_window_type_splash= XInternAtom(x->dpy, "_NET_WM_WINDOW_TYPE_SPLASH", False);
    a->net_wm_window_type_menu  = XInternAtom(x->dpy, "_NET_WM_WINDOW_TYPE_MENU", False);
    a->net_wm_window_type_toolbar = XInternAtom(x->dpy, "_NET_WM_WINDOW_TYPE_TOOLBAR", False);
    a->net_wm_desktop           = XInternAtom(x->dpy, "_NET_WM_DESKTOP", False);
    a->net_current_desktop      = XInternAtom(x->dpy, "_NET_CURRENT_DESKTOP", False);
    a->net_number_of_desktops   = XInternAtom(x->dpy, "_NET_NUMBER_OF_DESKTOPS", False);
    a->net_wm_pid               = XInternAtom(x->dpy, "_NET_WM_PID", False);
    a->net_wm_icon_name         = XInternAtom(x->dpy, "_NET_WM_ICON_NAME", False);
    a->wm_protocols             = XInternAtom(x->dpy, "WM_PROTOCOLS", False);
    a->wm_delete_window         = XInternAtom(x->dpy, "WM_DELETE_WINDOW", False);
    a->wm_state                 = XInternAtom(x->dpy, "WM_STATE", False);
    a->wm_take_focus            = XInternAtom(x->dpy, "WM_TAKE_FOCUS", False);
    a->wm_change_state          = XInternAtom(x->dpy, "WM_CHANGE_STATE", False);
    a->net_supporting_wm_check  = XInternAtom(x->dpy, "_NET_SUPPORTING_WM_CHECK", False);
    a->net_wm_allowed_actions   = XInternAtom(x->dpy, "_NET_WM_ALLOWED_ACTIONS", False);
    a->net_wm_action_fullscreen = XInternAtom(x->dpy, "_NET_WM_ACTION_FULLSCREEN", False);
    a->net_wm_action_close      = XInternAtom(x->dpy, "_NET_WM_ACTION_CLOSE", False);
    a->utf8_string              = XInternAtom(x->dpy, "UTF8_STRING", False);
    a->net_wm_visible_name      = XInternAtom(x->dpy, "_NET_WM_VISIBLE_NAME", False);
    a->manager_atom             = XInternAtom(x->dpy, "MANAGER", False);
    a->wm_colormap_windows      = XInternAtom(x->dpy,
                                               "WM_COLORMAP_WINDOWS", False);
}

void oriel_x11_set_supported(oriel_x11 *x)
{
    if (!x) return;
    static Atom supported[] = { 0 };   /* filled lazily below */
    /* Build from the interned set (keeps the two in sync). */
    Atom list[32];
    int n = 0;
    oriel_x11_atoms *a = &x->atoms;
    list[n++] = a->net_supported;
    list[n++] = a->net_active_window;
    list[n++] = a->net_client_list;
    list[n++] = a->net_wm_name;
    list[n++] = a->net_wm_state;
    list[n++] = a->net_wm_state_fullscreen;
    list[n++] = a->net_wm_state_max_vert;
    list[n++] = a->net_wm_state_max_horz;
    list[n++] = a->net_wm_state_sticky;
    list[n++] = a->net_wm_state_above;
    list[n++] = a->net_wm_state_below;
    list[n++] = a->net_wm_state_urgent;
    list[n++] = a->net_wm_state_demands_attention;
    list[n++] = a->net_wm_window_type;
    list[n++] = a->net_wm_desktop;
    list[n++] = a->net_current_desktop;
    list[n++] = a->net_number_of_desktops;
    list[n++] = a->net_close_window;
    list[n++] = a->net_wm_moveresize;
    list[n++] = a->net_supporting_wm_check;
    XChangeProperty(x->dpy, x->root, a->net_supported, XA_ATOM, 32,
                    PropModeReplace, (unsigned char *)list, n);
    (void)supported;
}

__attribute__((visibility("hidden"))) void oriel_x11_set_client_list(oriel_x11 *x)
{
    if (!x || !x->session) return;
    /* Fixed-limit removal (the old Window wins[256] silently dropped
     * every client after the 256th from _NET_CLIENT_LIST, so pagers
     * and taskbars missed windows): count, allocate, list them all.
     * Allocation failure is reported and the property is left as
     * is -- an empty list would lie about the session. */
    size_t n = 0;
    oriel_list_link *p;
    oriel_list_foreach(&x->managed, p) n++;
    if (!n) {
        XChangeProperty(x->dpy, x->root, x->atoms.net_client_list,
                        XA_WINDOW, 32, PropModeReplace, (unsigned char *)"", 0);
        return;
    }
    Window *wins = calloc(n, sizeof(*wins));
    if (!wins) {
        oriel_warn("ewmh: out of memory listing %zu clients", n);
        return;
    }
    size_t k = 0;
    oriel_list_foreach(&x->managed, p) {
        oriel_xwin *w = oriel_list_entry(p, oriel_xwin, link);
        wins[k++] = w->xid;
    }
    XChangeProperty(x->dpy, x->root, x->atoms.net_client_list, XA_WINDOW, 32,
                    PropModeReplace, (unsigned char *)wins, (int)k);
    free(wins);
}

__attribute__((visibility("hidden"))) void oriel_x11_set_active_window(oriel_x11 *x, Window w)
{
    if (!x) return;
    XChangeProperty(x->dpy, x->root, x->atoms.net_active_window, XA_WINDOW, 32,
                    PropModeReplace, (unsigned char *)&w, 1);
}

void oriel_x11_set_desktop_props(oriel_x11 *x, int n, int current)
{
    if (!x) return;
    long v_n = n, v_c = current;
    XChangeProperty(x->dpy, x->root, x->atoms.net_number_of_desktops, XA_CARDINAL, 32,
                    PropModeReplace, (unsigned char *)&v_n, 1);
    XChangeProperty(x->dpy, x->root, x->atoms.net_current_desktop, XA_CARDINAL, 32,
                    PropModeReplace, (unsigned char *)&v_c, 1);
}

__attribute__((visibility("hidden"))) void oriel_x11_read_state(oriel_x11 *x, oriel_xwin *win)
{
    oriel_x11_update_state(x, win);
}

/* EWMH 5.7: "_NET_WM_STATE, ATOM[] ... The Window Manager MUST keep
 * this property updated to reflect the current state of the window."
 * Write the atoms for every granted state; replacing the property is
 * enough (PropertyNotify re-reads the same flags, no loop). */
__attribute__((visibility("hidden"))) void oriel_x11_sync_state_prop(oriel_x11 *x, oriel_xwin *win)
{
    if (!x || !win || !win->surf) return;
    const oriel_surface_info *si = &win->surf->info;
    Atom states[8];
    int n = 0;
    if (si->fullscreen)
        states[n++] = x->atoms.net_wm_state_fullscreen;
    if (si->maximized) {
        states[n++] = x->atoms.net_wm_state_max_vert;
        states[n++] = x->atoms.net_wm_state_max_horz;
    }
    if (si->sticky)
        states[n++] = x->atoms.net_wm_state_sticky;
    if (si->above)
        states[n++] = x->atoms.net_wm_state_above;
    if (si->below)
        states[n++] = x->atoms.net_wm_state_below;
    if (si->urgent)
        states[n++] = x->atoms.net_wm_state_demands_attention;
    if (n == 0) {
        XDeleteProperty(x->dpy, win->xid, x->atoms.net_wm_state);
        return;
    }
    XChangeProperty(x->dpy, win->xid, x->atoms.net_wm_state,
                    XA_ATOM, 32, PropModeReplace,
                    (unsigned char *)states, n);
}
