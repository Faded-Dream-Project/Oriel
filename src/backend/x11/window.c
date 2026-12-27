/* X11 window management — ICCCM lifecycle, EWMH discovery, scan.
 *
 * Oriel is an *unobtrusive* WM library: it never reparents windows into
 * frames by default (no decoration chrome unless the WM author asks),
 * tracks every top-level window, honors size hints and delete requests.
 */
#include "x11_int.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#include "oriel/log.h"
#include "oriel/util.h"

/* ------------------------------------------------------------------------ */
/* Manage / unmanage                                                          */
/* ------------------------------------------------------------------------ */

__attribute__((visibility("hidden"))) oriel_xwin *oriel_x11_find_win(oriel_x11 *x, Window w)
{
    return oriel_map_get_u64(x->by_window, (uint64_t)w);
}

/* ICCCM 4.1.7 focus models -- the ONE place XSetInputFocus may
 * happen to a client window.  Shared by the WM-side focus entry
 * (oriel_x11_focus_window) and the session-API focus op
 * (x11_focus_surface in session_glue.c), which used to call
 * XSetInputFocus raw and force-focused WM_TAKE_FOCUS clients.
 * - WM_TAKE_FOCUS in WM_PROTOCOLS: send the ClientMessage with a
 *   REAL server timestamp; the locally-active client focuses
 *   itself (forcing focus on it is a spec violation).
 * - Input=false (WM_HINTS): a globally-active client -- the WM must
 *   NEVER SetInputFocus to it.
 * - otherwise: the passive model -- SetInputFocus with the tracked
 *   event timestamp (CurrentTime only until a real one arrives). */
__attribute__((visibility("hidden")))
void oriel_x11_apply_focus(oriel_x11 *x, oriel_xwin *win)
{
    if (!x || !win)
        return;
    if (win->takes_focus) {
        XEvent msg = { .type = ClientMessage };
        msg.xclient.window = win->xid;
        msg.xclient.message_type = x->atoms.wm_protocols;
        msg.xclient.format = 32;
        msg.xclient.data.l[0] = (long)x->atoms.wm_take_focus;
        msg.xclient.data.l[1] = (long)x->last_event_time;
        XSendEvent(x->dpy, win->xid, False, NoEventMask, &msg);
    } else if (win->wants_input) {
        XSetInputFocus(x->dpy, win->xid, RevertToPointerRoot,
                       x->last_event_time ? (Time)x->last_event_time
                                          : CurrentTime);
    }
    /* ICCCM 4.1.8: focus grants carry the colormap installation
     * (every focus model, not just the passive one). */
    oriel_x11_install_colormaps(x, win);
}

/* ICCCM 4.2.3 synthetic ConfigureNotify: whenever the WM maps a
 * window it must tell the client its FINAL geometry -- even when
 * nothing moved and no real XConfigureWindow event will be
 * generated.  Clients blocked on the first configure (toolkits
 * waiting for their real size before painting) hang without it. */
__attribute__((visibility("hidden")))
void oriel_x11_send_synthetic_configure(oriel_x11 *x, oriel_xwin *win)
{
    if (!x || !win || !win->surf)
        return;
    XConfigureEvent ce = {0};
    ce.type = ConfigureNotify;
    ce.event = win->xid;
    ce.window = win->xid;
    ce.x = win->surf->info.x;
    ce.y = win->surf->info.y;
    ce.width = win->surf->info.w > 0 ? win->surf->info.w : 1;
    ce.height = win->surf->info.h > 0 ? win->surf->info.h : 1;
    ce.border_width = 0;
    ce.override_redirect = False;
    XSendEvent(x->dpy, win->xid, False,
               StructureNotifyMask, (XEvent *)&ce);
}

__attribute__((visibility("hidden"))) bool oriel_x11_manage_window(oriel_x11 *x, Window w)
{
    /* from_map_request: at MapRequest time the window is legitimately
     * still unmapped (ICCCM 4.1.2: the WM maps it); the startup scan
     * instead only adopts windows that are already viewable. */
    return oriel_x11_manage_window_full(x, w, true);
}

__attribute__((visibility("hidden"))) bool oriel_x11_manage_window_full(oriel_x11 *x, Window w, bool from_map_request)
{
    if (!x || !w || w == x->root) return false;
    if (oriel_x11_find_win(x, w)) return true;   /* already managed */

    XWindowAttributes wa;
    if (!XGetWindowAttributes(x->dpy, w, &wa))
        return false;
    if (wa.override_redirect)
        return false;   /* never manage override-redirect windows */
    if (!from_map_request && wa.map_state != IsViewable)
        return false;   /* scan adopts only mapped windows */

    /* Subscribe BEFORE adopting anything, then re-verify the window is
     * still alive: it can die between the attributes round trip and
     * here, the SelectInput BadWindow is swallowed by the error
     * handler, and a phantom entry would stay managed forever (no
     * DestroyNotify -- the mask was never in place; audit D4).  With
     * StructureNotifyMask armed first, any later death delivers the
     * DestroyNotify that unmanges it. */
    XSelectInput(x->dpy, w,
                 StructureNotifyMask | PropertyChangeMask |
                 EnterWindowMask | LeaveWindowMask | FocusChangeMask);
    if (!XGetWindowAttributes(x->dpy, w, &wa))
        return false;   /* died in between: do not adopt */

    oriel_xwin *win = oriel_xcalloc(1, sizeof(*win));
    win->xid = w;
    win->surf = oriel_session_add_surface(x->session, ORIEL_SURFACE_X11);
    /* §2.1/§5: every managed window reports a toplevel role. */
    {
        static const oriel_object_type x11_toplevel_type = {
            .name = "oriel_toplevel",
            .free_ = NULL,   /* freed with the embedding xwin */
        };
        win->toplevel = oriel_xcalloc(1, sizeof(*win->toplevel));
        oriel_object_init(&win->toplevel->obj, &x11_toplevel_type, NULL);
        win->toplevel->sf = win->surf;
        if (win->surf) {
            win->surf->role_kind = ORIEL_ROLE_KIND_TOPLEVEL;
            win->surf->role_obj = win->toplevel;
        }
    }
    /* One id space: session surface id == window XID, so events, focus
     * cycling and geometry apply all agree (v0.2 fix). */
    oriel_session_set_surface_id(x->session, win->surf, (oriel_surface_id)w);
    /* New windows join the visible workspace of the primary output --
     * BEFORE the map event below, so a handler that assigns a
     * workspace is not overwritten afterwards (the MapRequest path
     * used to reset ws_idx after managing, clobbering the handler's
     * choice). */
    oriel_output *prim = oriel_session_primary_output(x->session);
    oriel_workspace *vis = prim ? oriel_output_visible_workspace(prim) : NULL;
    win->surf->ws_idx = vis ? vis->idx : 0;
    win->surf->map_dirty = true;
    win->surf->info.x = wa.x;
    win->surf->info.y = wa.y;
    win->surf->info.w = wa.width;
    win->surf->info.h = wa.height;
    win->surf->info.kind = ORIEL_SURFACE_X11;
    win->mapped = from_map_request ? false : wa.map_state == IsViewable;
    snprintf(win->surf->info.title, sizeof(win->surf->info.title), "window 0x%lx", w);

    oriel_list_append(&x->managed, &win->link);
    oriel_map_set_u64(x->by_window, (uint64_t)w, win);

    /* ICCCM 4.1.9 (save-set): if this WM crashes, the server
     * reparents its save-set windows to the root and REMAPS them --
     * windows the WM had iconified or parked on a hidden workspace
     * would otherwise stay invisible forever (the "WM died and took
     * my windows with it" failure).  Removed at unmanage so normal
     * exits do not remap already-withdrawn windows. */
    XAddToSaveSet(x->dpy, w);

    /* The masks were selected BEFORE adoption (see the top of the
     * function, audit D4); repeating is idempotent and documents the
     * same set here. */

    /* ICCCM properties + EWMH type. */
    oriel_x11_sync_hints(x, win);
    x11_set_wm_state(x, win, NormalState);   /* ICCCM 4.1.3.1 (audit D2) */
    oriel_x11_update_name(x, win);
    oriel_x11_update_wm_class(x, win);
    oriel_x11_update_state(x, win);
    /* Adopt the client's workspace when it advertises one (WM restarts
     * keep windows where the user put them). */
    long desk = oriel_x11_read_wm_desktop(x, w);
    if (desk >= 0 && desk < oriel_session_workspace_count(x->session))
        win->surf->ws_idx = (int)desk;
    /* Only a WM that owns the root grabs buttons; introspection tools
     * (oriel-info) manage nothing and must not steal grabs. */
    if (x->have_redirect)
        oriel_x11_grab_buttons(x, w);
    /* Opt-in reparenting decorations. */
    if (oriel_x11_decorations_on(x))
        oriel_x11_decor_frame(x, win);

    /* Copy BEFORE the dispatch: a handler may destroy the session,
     * the dispatch-leave flush frees the surfaces, and win->surf
     * would dangle at the debug below -- whose macro always evaluates
     * its arguments (audit D7). */
    char map_title[128];   /* same size as oriel_surface_info.title */
    snprintf(map_title, sizeof(map_title), "%s",
             win->surf ? win->surf->info.title : "");
    if (x->session) {
        oriel_event e = {
            .type = ORIEL_EV_SURFACE_MAP,
            .surface = (oriel_surface_id)w,
        };
        oriel_session_dispatch(x->session, &e);
        oriel_x11_set_client_list(x);
    }
    oriel_debug("x11: manage 0x%lx '%s'", w, map_title);
    return true;
}

__attribute__((visibility("hidden"))) void oriel_x11_unmanage_window(oriel_x11 *x, Window w)
{
    if (!x) return;
    oriel_xwin *win = oriel_x11_find_win(x, w);
    if (!win) return;

    /* An active drag on this window must end now: the client died
     * mid-drag and the drag state would hold the freed pointer (D1). */
    x11_drag_window_gone(x, w);
    /* The window will never map: drop any focus request still waiting
     * for its MapNotify, or a reused XID would focus an unrelated
     * window later (audit D8). */
    if (x->focus_pending == w)
        x->focus_pending = None;

    oriel_event e = {
        .type = ORIEL_EV_SURFACE_DESTROY,
        .surface = (oriel_surface_id)w,
    };
    if (x->session)
        oriel_session_dispatch(x->session, &e);

    oriel_x11_ungrab_keys_on(x, w);
    oriel_x11_decor_unframe(x, win);
    /* save-set off: this window is going away (destroyed or
     * withdrawn by its client) -- a later WM crash has no business
     * remapping it. */
    XRemoveFromSaveSet(x->dpy, w);
    /* Free any cached GPU texture for this surface. */
    oriel_gpu_tex_cache_drop(x->gpu, (uint64_t)w);
    oriel_list_unlink(&win->link);
    oriel_map_del_u64(x->by_window, (uint64_t)w);
    if (win->title_font)
        oriel_x11_font_close(x, win->title_font);
    /* The session may already be gone (destroyed from a callback): its
     * surfaces are freed and win->surf only dangles (NULLed at detach). */
    /* §2.1: the toplevel role is a CHILD of the surface -- clear
     * the link while the surface still lives, then signal + free. */
    if (win->toplevel && win->surf) {
        win->surf->role_kind = 0 /* ORIEL_ROLE_KIND_NONE */;
        win->surf->role_obj = NULL;
        win->toplevel->sf = NULL;
    }
    if (x->session && win->surf)
        oriel_session_remove_surface(x->session, win->surf);
    /* §2.1: the role object is a child -- signal, free (the link
     * was cleared above, while the surface was alive). */
    if (win->toplevel) {
        if (!win->toplevel->obj.tombstoned) {
            win->toplevel->obj.tombstoned = true;
            oriel_signal_emit(&win->toplevel->obj.destroy,
                              win->toplevel);
        }
        free(win->toplevel);
        win->toplevel = NULL;
    }
    free(win);
    if (x->session)
        oriel_x11_set_client_list(x);
    oriel_debug("x11: unmanage 0x%lx", w);
}

/* ICCCM 4.1.3.1: the WM "will place a WM_STATE property (of type
 * WM_STATE) on each top-level client window that is not in the
 * Withdrawn state" (audit D2: it was never written at all, so clients
 * could not query their state and toolkits could not detect an ICCCM
 * WM).  Layout: [state, icon-window]. */
void x11_set_wm_state(oriel_x11 *x, oriel_xwin *win, long state)
{
    long data[2] = { state, None };
    XChangeProperty(x->dpy, win->xid, x->atoms.wm_state,
                    x->atoms.wm_state, 32, PropModeReplace,
                    (const unsigned char *)data, 2);
}

/* ------------------------------------------------------------------------ */
/* Property parsing                                                            */
/* ------------------------------------------------------------------------ */

/* Fetch a text property (WM_NAME, _NET_WM_NAME, WM_CLASS) as UTF-8. */
static char *get_text_prop(oriel_x11 *x, Window w, Atom prop)
{
    XTextProperty tp;
    if (XGetTextProperty(x->dpy, w, &tp, prop) == 0 || !tp.value)
        return NULL;
    char *result = NULL;
    if (tp.encoding == x->atoms.utf8_string || tp.encoding == XA_STRING) {
        result = oriel_xstrndup((const char *)tp.value, tp.nitems);
    } else {
        /* ICCCM 4.1.2.1: any other encoding (COMPOUND_TEXT, a text
         * list, a locale charset) is CONVERTED by Xlib -- raw bytes
         * are not valid UTF-8 in those encodings. */
        char **list = NULL;
        int n = 0;
        if (Xutf8TextPropertyToTextList(x->dpy, &tp, &list, &n) >= Success &&
            n >= 1 && list && list[0])
            result = oriel_xstrdup(list[0]);
        if (list)
            XFreeStringList(list);
        if (!result)   /* conversion failed: raw bytes, best effort */
            result = oriel_xstrndup((const char *)tp.value, tp.nitems);
    }
    XFree(tp.value);
    return result;
}

__attribute__((visibility("hidden"))) void oriel_x11_update_name(oriel_x11 *x, oriel_xwin *win)
{
    if (!win->surf) return;   /* session gone: nothing to update */
    char *name = get_text_prop(x, win->xid, x->atoms.net_wm_name);
    if (!name)
        name = get_text_prop(x, win->xid, XA_WM_NAME);
    if (name) {
        snprintf(win->surf->info.title, sizeof(win->surf->info.title), "%s", name);
        free(name);
    }
}

__attribute__((visibility("hidden"))) void oriel_x11_update_wm_class(oriel_x11 *x, oriel_xwin *win)
{
    if (!win->surf) return;   /* session gone: nothing to update */
    XClassHint ch = { NULL, NULL };
    if (XGetClassHint(x->dpy, win->xid, &ch)) {
        snprintf(win->surf->info.appid, sizeof(win->surf->info.appid), "%s",
                 ch.res_class ? ch.res_class : "");
        if (ch.res_name) XFree(ch.res_name);
        if (ch.res_class) XFree(ch.res_class);
    }
}

/* ICCCM 4.1.8: install the focused window's colormaps -- the
 * WM_COLORMAP_WINDOWS list bottom-to-top, then the window's own
 * colormap (it ends on top when absent from its own list, exactly
 * the ordering the spec prescribes). */
__attribute__((visibility("hidden")))
void oriel_x11_install_colormaps(oriel_x11 *x, oriel_xwin *win)
{
    if (!x || !win)
        return;
    Atom type;
    int fmt;
    unsigned long n, left;
    unsigned long *ids = NULL;
    if (XGetWindowProperty(x->dpy, win->xid, x->atoms.wm_colormap_windows,
                           0, 64, False, XA_WINDOW, &type, &fmt,
                           &n, &left,
                           (unsigned char **)&ids) == Success && ids && n) {
        for (unsigned long i = 0; i < n; i++) {
            XWindowAttributes cwa;
            if (XGetWindowAttributes(x->dpy, (Window)ids[i], &cwa) &&
                cwa.colormap != None)
                XInstallColormap(x->dpy, cwa.colormap);
        }
    }
    if (ids)
        XFree(ids);
    XWindowAttributes wa;
    if (XGetWindowAttributes(x->dpy, win->xid, &wa) && wa.colormap != None)
        XInstallColormap(x->dpy, wa.colormap);
}

/* A colormap-related property changed: recompute the installation
 * for whoever holds the focus. */
__attribute__((visibility("hidden")))
void oriel_x11_refresh_colormaps(oriel_x11 *x)
{
    if (!x || !x->session)
        return;
    XID focus = oriel_x11_active_window(x);
    if (!focus)
        return;
    oriel_xwin *win = oriel_x11_find_win(x, (Window)focus);
    if (win && win->mapped)
        oriel_x11_install_colormaps(x, win);
}


__attribute__((visibility("hidden"))) void oriel_x11_sync_hints(oriel_x11 *x, oriel_xwin *win)
{
    long supplied = 0;
    XSizeHints h;
    oriel_surface_info *si = &win->surf->info;   /* sync_hints callers
                                                  * guarantee a live surf */
    if (XGetWMNormalHints(x->dpy, win->xid, &h, &supplied)) {
        win->hints = h;
        win->hints_flags = supplied;
        if (supplied & PMinSize) { si->min_w = h.min_width;  si->min_h = h.min_height; }
        if (supplied & PMaxSize) { si->max_w = h.max_width;  si->max_h = h.max_height; }
        if (supplied & PBaseSize) { si->base_w = h.base_width; si->base_h = h.base_height; }
        if (supplied & PResizeInc) { si->inc_w = h.width_inc; si->inc_h = h.height_inc; }
        /* ICCCM 4.1.2.3: aspect range and window gravity. */
        if (supplied & PAspect) {
            si->asp_min_num = (int32_t)h.min_aspect.x;
            si->asp_min_den = (int32_t)h.min_aspect.y;
            si->asp_max_num = (int32_t)h.max_aspect.x;
            si->asp_max_den = (int32_t)h.max_aspect.y;
        }
        if (supplied & PWinGravity)
            si->win_gravity = (int32_t)h.win_gravity;
    }
    /* ICCCM 4.1.2.6: transient-for (the dialog's leader). */
    Window tr = None;
    if (XGetTransientForHint(x->dpy, win->xid, &tr))
        win->transient_for = tr;
    si->transient_for = (oriel_surface_id)win->transient_for;
    /* WM_PROTOCOLS: WM_DELETE_WINDOW (close) and WM_TAKE_FOCUS
     * (the ICCCM 4.1.7 locally-active focus model). */
    Atom *protocols = NULL;
    int n = 0;
    if (XGetWMProtocols(x->dpy, win->xid, &protocols, &n)) {
        for (int i = 0; i < n; i++) {
            if (protocols[i] == x->atoms.wm_delete_window)
                win->has_delete = true;
            if (protocols[i] == x->atoms.wm_take_focus)
                win->takes_focus = true;
        }
        if (protocols) XFree(protocols);
    }
    /* ICCCM 4.1.7 focus models: the WM_HINTS Input field decides
     * whether the WM may SetInputFocus at all.  No WM_HINTS or no
     * InputHint flag: Input defaults to true (spec). */
    win->wants_input = true;
    si->group_leader = 0;
    XWMHints *hints = XGetWMHints(x->dpy, win->xid);
    if (hints) {
        if (hints->flags & InputHint)
            win->wants_input = hints->input != 0;
        /* ICCCM 4.1.2.4: the window-group leader (a client's toolbox
         * groups its image windows; group iconify follows). */
        if (hints->flags & WindowGroupHint)
            si->group_leader = (oriel_surface_id)hints->window_group;
        /* ICCCM 4.1.2.4 + 4.1.3.1: the client asked to START iconic;
         * honored at MapNotify (the map must be granted first, then
         * the WM iconifies it -- unmapping before the grant would
         * answer the MapRequest with nothing). */
        win->start_iconic = (hints->flags & StateHint) &&
                            hints->initial_state == IconicState;
        XFree(hints);
    }
}

/* §6.1: docks' struts become the output's reserved edges -- the
 * arrange area shrinks under chrome.  Walks every managed dock and
 * unions its strut per output edge (single-output semantics; the
 * partial coordinates refine later). */
static void x11_update_reserved(oriel_x11 *x)
{
    if (!x || !x->session) return;
    oriel_output *o;
    for (o = oriel_session_first_output(x->session); o;
         o = oriel_session_next_output(x->session, o)) {
        int top = 0, bottom = 0, left = 0, right = 0;
        /* session surfaces, ids == XIDs: read every dock's strut */
        for (oriel_surface *sf = oriel_session_first_surface(x->session);
             sf; sf = oriel_session_next_surface(x->session, sf)) {
            if (sf->info.role != ORIEL_ROLE_DOCK) continue;
            Atom actual;
            int fmt;
            unsigned long n, l2;
            unsigned char *data = NULL;
            if (XGetWindowProperty(x->dpy, (Window)sf->id,
                                   x->atoms.net_wm_strut_partial,
                                   0, 12, False, XA_CARDINAL, &actual,
                                   &fmt, &n, &l2,
                                   &data) == Success && data && n >= 4) {
                unsigned long *st = (unsigned long *)data;
                if ((int)st[0] > left)   left = (int)st[0];
                if ((int)st[1] > right)  right = (int)st[1];
                if ((int)st[2] > top)    top = (int)st[2];
                if ((int)st[3] > bottom) bottom = (int)st[3];
            }
            XFree(data);
        }
        oriel_output_set_reserved(o, top, bottom, left, right);
    }
}

/* Parse _NET_WM_WINDOW_TYPE into a role. */
static oriel_surface_role window_type_role(oriel_x11 *x, Window w)
{
    Atom actual;
    int fmt;
    unsigned long n, left;
    unsigned char *data = NULL;
    oriel_surface_role role = ORIEL_ROLE_NORMAL;
    if (XGetWindowProperty(x->dpy, w, x->atoms.net_wm_window_type,
                           0, 64, False, XA_ATOM, &actual, &fmt,
                           &n, &left, &data) == Success && data) {
        Atom *types = (Atom *)data;
        for (unsigned long i = 0; i < n; i++) {
            if (types[i] == x->atoms.net_wm_window_type_dock ||
                types[i] == x->atoms.net_wm_window_type_bar ||
                types[i] == x->atoms.net_wm_window_type_toolbar) {
                role = ORIEL_ROLE_DOCK;
                break;
            }
            if (types[i] == x->atoms.net_wm_window_type_dialog ||
                types[i] == x->atoms.net_wm_window_type_utility ||
                types[i] == x->atoms.net_wm_window_type_splash ||
                types[i] == x->atoms.net_wm_window_type_menu) {
                role = ORIEL_ROLE_OVERLAY;
                break;
            }
        }
        XFree(data);
    }
    return role;
}

__attribute__((visibility("hidden"))) void oriel_x11_update_state(oriel_x11 *x, oriel_xwin *win)
{
    if (!win->surf) return;   /* session gone: nothing to update */
    /* role from window type */
    oriel_surface_role role = window_type_role(x, win->xid);
    win->surf->info.role = role;
    win->is_dock = role == ORIEL_ROLE_DOCK;
    if (win->is_dock)
        x11_update_reserved(x);   /* §6.1: struts -> reserved edges */

    /* _NET_WM_STATE flags */
    Atom actual;
    int fmt;
    unsigned long n, left;
    unsigned char *data = NULL;
    win->surf->info.fullscreen = false;
    win->surf->info.maximized = false;
    win->surf->info.sticky = false;
    win->surf->info.urgent = false;
    win->surf->info.above = false;
    win->surf->info.below = false;
    if (XGetWindowProperty(x->dpy, win->xid, x->atoms.net_wm_state,
                           0, 64, False, XA_ATOM, &actual, &fmt,
                           &n, &left, &data) == Success && data) {
        Atom *states = (Atom *)data;
        for (unsigned long i = 0; i < n; i++) {
            if (states[i] == x->atoms.net_wm_state_fullscreen)
                win->surf->info.fullscreen = true;
            else if (states[i] == x->atoms.net_wm_state_max_vert ||
                     states[i] == x->atoms.net_wm_state_max_horz)
                win->surf->info.maximized = true;
            else if (states[i] == x->atoms.net_wm_state_sticky) {
                win->surf->info.sticky = true;
                /* §6.1: sticky = no workspace membership */
                win->surf->ws_idx = -1;
            }
            else if (states[i] == x->atoms.net_wm_state_urgent ||
                     states[i] == x->atoms.net_wm_state_demands_attention)
                win->surf->info.urgent = true;
            else if (states[i] == x->atoms.net_wm_state_above)
                win->surf->info.above = true;
            else if (states[i] == x->atoms.net_wm_state_below)
                win->surf->info.below = true;
        }
        XFree(data);
    }

    /* WM_STATE: iconified? */
    unsigned char *ws_data = NULL;
    if (XGetWindowProperty(x->dpy, win->xid, x->atoms.wm_state,
                           0, 2, False, x->atoms.wm_state, &actual, &fmt,
                           &n, &left, &ws_data) == Success && ws_data) {
        /* WM_STATE is a CARDINAL-ish property; state 3 = IconicState. */
        if (n > 0 && ((long *)ws_data)[0] == 3)
            win->surf->info.hidden = true;
        XFree(ws_data);
    }
}

/* ------------------------------------------------------------------------ */
/* Close / kill: implemented session-side (oriel_surface_close in
 * src/wm/session.c) through the backend ops table; X11's op is
 * x11_close_surface in session_glue.c. */
/* ------------------------------------------------------------------------ */

/* ------------------------------------------------------------------------ */
/* Scan on startup                                                              */
/* ------------------------------------------------------------------------ */

void oriel_x11_scan_windows(oriel_x11 *x, oriel_session *s)
{
    if (!x || !s) return;
    Window root_ret, parent_ret;
    Window *children = NULL;
    unsigned int nchildren = 0;
    if (!XQueryTree(x->dpy, x->root, &root_ret, &parent_ret, &children, &nchildren))
        return;
    for (unsigned int i = 0; i < nchildren; i++)
        oriel_x11_manage_window_full(x, children[i], false);
    if (children) XFree(children);
}
