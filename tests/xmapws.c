#define _GNU_SOURCE
/* Roadmap Phase 0: 'don't overwrite the workspace a map handler chose'.
 *
 * Mini-WM: on ORIEL_EV_SURFACE_MAP the handler sends the window to
 * workspace 2.  The X11 MapRequest path used to reset ws_idx to the
 * visible workspace AFTER managing (after the map event), clobbering
 * the handler's choice.  Runs under Xvfb (e2e_x11.sh).
 */
#include "oriel/oriel.h"
#include "oriel/roles.h"

#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>   /* XWMHints, XStoreName */
#include <stdio.h>
#include <unistd.h>

#include "wm/session_priv.h"   /* oriel_surface.visible (in-tree test) */

static bool map_seen = false;
static int geom_intercept = 0;   /* armed: next GEOM -> fixed policy */
static int minimize_grant = 0;   /* §4: armed -> grant MINIMIZE */
static oriel_surface_id or_win = 0;   /* §6.1: OR window under test */
static int or_map_seen = 0, or_unmap_seen = 0;
static int tl_role_destroyed = 0;    /* §2.1 X11 toplevel role */
static int maps_seen = 0;
static bool title_seen = false;
static bool urgent_seen = false;
static int focus_in_seen = 0;


static void on_tl_role_destroyed(oriel_listener *l, void *data)
{
    (void)l;
    /* §2.1: the X11 toplevel role object dies with its window,
     * intact, exactly once. */
    if (data && strcmp(oriel_object_type_name(data), "oriel_toplevel") == 0)
        tl_role_destroyed++;
}

static int wm_replaced_seen;   /* ORIEL_EV_WM_REPLACED fires once */

static bool on_event(oriel_session *s, const oriel_event *ev, void *ud)
{
    (void)ud;
    switch (ev->type) {
    case ORIEL_EV_WM_REPLACED:
        wm_replaced_seen++;
        break;
    case ORIEL_EV_SURFACE_MAP:
        if (or_win && ev->surface == or_win)
            or_map_seen++;   /* §6.1: OR windows report map/unmap */
        map_seen = true;
        maps_seen++;
        /* Only the FIRST window is pushed to workspace 2; the second
         * one stays on the visible workspace for the property and
         * enter/focus checks below. */
        if (maps_seen == 1) {
            oriel_surface *sf = oriel_session_find_surface(s, ev->surface);
            if (sf)
                oriel_surface_set_workspace(sf, oriel_session_workspace(s, 2));
        }
        break;
    case ORIEL_EV_SURFACE_UNMAP:
        if (or_win && ev->surface == or_win)
            or_unmap_seen++;   /* §6.1: OR unmaps are reported */
        break;
    case ORIEL_EV_SURFACE_TITLE:
        title_seen = true;
        break;
    case ORIEL_EV_SURFACE_REQUEST:
        /* §4: a ConfigureRequest is now a GEOMETRY REQUEST the WM
         * answers.  audit D3 (the backend must not overwrite the
         * policy) continues to apply: the armed interception grants
         * with our OWN geometry; every other request gets the
         * client's (clamped) proposal granted. */
        if (ev->u.request.kind == ORIEL_REQUEST_GEOMETRY) {
            oriel_surface *sf = oriel_session_find_surface(s, ev->surface);
            if (geom_intercept) {
                geom_intercept = 0;
                if (sf)
                    oriel_surface_set_geometry(s, sf, 30, 30, 111, 121);
            } else if (sf) {
                oriel_surface_set_geometry(s, sf,
                                           ev->u.request.x, ev->u.request.y,
                                           ev->u.request.w, ev->u.request.h);
            }
        }
        /* §4: MINIMIZE is granted ONLY when this WM chooses to -- the
         * first (refuse) phase asserts the default is refuse. */
        if (ev->u.request.kind == ORIEL_REQUEST_MINIMIZE && minimize_grant) {
            oriel_surface *sf = oriel_session_find_surface(s, ev->surface);
            if (sf)
                oriel_surface_set_minimized(sf, true);
        }
        /* §4: WM_CHANGE_STATE(Normal) arrives as an ACTIVATE request;
         * this WM grants it by restoring (un-minimizing + focusing). */
        if (ev->u.request.kind == ORIEL_REQUEST_ACTIVATE) {
            oriel_surface *sf = oriel_session_find_surface(s, ev->surface);
            if (sf) {
                oriel_surface_set_minimized(sf, false);
                oriel_session_focus_surface(s, sf);
            }
        }
        /* §4: state requests are granted with the requested action;
         * the backend must resize the real window, write
         * _NET_WM_STATE, and restore the old geometry on leave. */
        if (ev->u.request.kind == ORIEL_REQUEST_FULLSCREEN) {
            oriel_surface *sf = oriel_session_find_surface(s, ev->surface);
            if (sf)
                oriel_surface_set_fullscreen(sf, NULL, ev->u.request.action);
        }
        if (ev->u.request.kind == ORIEL_REQUEST_MAXIMIZE) {
            oriel_surface *sf = oriel_session_find_surface(s, ev->surface);
            if (sf)
                oriel_surface_set_maximized(sf, ev->u.request.action);
        }
        break;
    case ORIEL_EV_SURFACE_STATE:
        urgent_seen = true;
        break;
    case ORIEL_EV_FOCUS_IN:
        focus_in_seen++;
        break;
    default:
        break;
    }
    return false;
}

static void send_wm_state(Display *cd, Window w, long action,
                          Atom a1, Atom a2)
{
    XClientMessageEvent cm = {0};
    cm.type = ClientMessage;
    cm.window = w;
    cm.message_type = XInternAtom(cd, "_NET_WM_STATE", False);
    cm.format = 32;
    cm.data.l[0] = action;   /* 0 = remove, 1 = add, 2 = toggle */
    cm.data.l[1] = (long)a1;
    cm.data.l[2] = (long)a2;
    XSendEvent(cd, RootWindow(cd, DefaultScreen(cd)), False,
               SubstructureRedirectMask | SubstructureNotifyMask,
               (XEvent *)&cm);
    XFlush(cd);
}

static int window_has_state(Display *cd, Window w, Atom want)
{
    Atom prop = XInternAtom(cd, "_NET_WM_STATE", False);
    Atom actual;
    int fmt;
    unsigned long n = 0, left = 0;
    unsigned char *data = NULL;
    int found = 0;
    if (XGetWindowProperty(cd, w, prop, 0, 64, False, XA_ATOM,
                           &actual, &fmt, &n, &left, &data) == Success &&
        data) {
        Atom *states = (Atom *)data;
        for (unsigned long i = 0; i < n; i++)
            if (states[i] == want)
                found = 1;
        XFree(data);
    }
    return found;
}

static void client_geometry(Display *cd, Window w, int *x, int *y,
                            int *gw, int *gh)
{
    XWindowAttributes wa;
    *x = *y = *gw = *gh = -1;
    if (XGetWindowAttributes(cd, w, &wa)) {
        Window child;
        int rx = 0, ry = 0;
        /* Translate the OUTER top-left (minus border, since the
         * inside origin sits at +border_width). */
        XTranslateCoordinates(cd, w, DefaultRootWindow(cd),
                              -wa.border_width, -wa.border_width,
                              &rx, &ry, &child);
        *x = rx;
        *y = ry;
        *gw = wa.width;
        *gh = wa.height;
    }
}

/* XQueryTree lists children bottom-to-top: is above_w stacked
 * above below_w on the root?  (file scope: -Wpedantic forbids
 * nested functions) */
static int stack_ok(Display *dpy, Window below_w, Window above_w)
{
    Window root_ret, parent_ret, *kids = NULL;
    unsigned int nk = 0;
    int pbelow = -1, pabove = -1;
    if (XQueryTree(dpy, DefaultRootWindow(dpy), &root_ret,
                   &parent_ret, &kids, &nk)) {
        for (unsigned int i = 0; i < nk; i++) {
            if (kids[i] == below_w) pbelow = (int)i;
            if (kids[i] == above_w) pabove = (int)i;
        }
        XFree(kids);
    }
    return pbelow >= 0 && pabove >= 0 && pabove > pbelow;
}

int main(void)
{
    oriel_init();
    oriel_x11 *x = oriel_x11_open(NULL);
    if (!x) {
        printf("xmapws: no display\n");
        return 1;
    }
    if (!oriel_x11_redirect_root(x)) {
        printf("xmapws: redirect failed\n");
        return 1;
    }
    oriel_session *s = oriel_session_new(ORIEL_BACKEND_X11);
    oriel_x11_attach(x, s);
    oriel_session_set_workspace_count(s, 4);
    oriel_session_add_listener(s, on_event, NULL);

    /* Client side: a second connection maps a window. */
    Display *cd = XOpenDisplay(NULL);
    if (!cd) {
        printf("xmapws: client display failed\n");
        return 1;
    }
    Window w = XCreateSimpleWindow(cd, DefaultRootWindow(cd),
                                   10, 10, 120, 80, 1,
                                   BlackPixel(cd, DefaultScreen(cd)),
                                   WhitePixel(cd, DefaultScreen(cd)));
    XMapWindow(cd, w);
    XFlush(cd);

    /* Pump the WM loop until the map event is handled. */
    oriel_loop *loop = oriel_session_loop(s);
    for (int i = 0; i < 200 && !map_seen; i++) {
        oriel_loop_poll_once(loop);
        usleep(10000);
    }
    if (!map_seen) {
        printf("xmapws: FAIL (map event never arrived)\n");
        return 1;
    }
    /* let the send_to_workspace commit land */
    for (int i = 0; i < 20; i++) {
        oriel_loop_poll_once(loop);
        usleep(10000);
    }

    oriel_surface *sf = oriel_session_first_surface(s);
    if (!sf) {
        printf("xmapws: FAIL (no surface)\n");
        return 1;
    }
    if (oriel_workspace_index(oriel_surface_workspace(sf)) != 2) {
        printf("xmapws: FAIL (workspace %d, handler chose 2)\n",
               oriel_workspace_index(oriel_surface_workspace(sf)));
        return 1;
    }
    if (sf->visible) {
        printf("xmapws: FAIL (window still visible on ws 0)\n");
        return 1;
    }
    /* Roadmap Phase 0: 'answer ConfigureRequest for managed windows'.
     * The client resizes itself; the WM must apply the geometry (and
     * the client gets its ConfigureNotify). */
    XResizeWindow(cd, w, 200, 150);
    XFlush(cd);
    for (int i = 0; i < 50; i++) {
        oriel_loop_poll_once(loop);
        usleep(10000);
    }
    const oriel_surface_info *info = oriel_surface_get_info(sf);
    if (!info || info->w != 200 || info->h != 150) {
        printf("xmapws: FAIL (ConfigureRequest unanswered: %dx%d)\n",
               info ? info->w : -1, info ? info->h : -1);
        return 1;
    }

    /* Roadmap Phase 0: 'unmanage withdrawn windows'.  The client
     * withdraws (unmap not initiated by the WM): the window must be
     * unmanaged, not kept as a hidden phantom. */
    XUnmapWindow(cd, w);
    XFlush(cd);
    for (int i = 0; i < 50 && oriel_session_surface_count(s) != 0; i++) {
        oriel_loop_poll_once(loop);
        usleep(10000);
    }
    if (oriel_session_surface_count(s) != 0) {
        printf("xmapws: FAIL (withdrawn window still managed)\n");
        return 1;
    }

    /* Roadmap Phase 0: 'subscribe to events on managed X11 windows
     * (title, urgency, state, enter, focus)'.  The handlers existed
     * but nothing selected the masks on the client window, so none of
     * these ever fired.  Second window: stays mapped on workspace 0. */
    Window b = XCreateSimpleWindow(cd, DefaultRootWindow(cd),
                                   40, 40, 120, 80, 1,
                                   BlackPixel(cd, DefaultScreen(cd)),
                                   WhitePixel(cd, DefaultScreen(cd)));
    XMapWindow(cd, b);
    XFlush(cd);
    for (int i = 0; i < 100 && maps_seen < 2; i++) {
        oriel_loop_poll_once(loop);
        usleep(10000);
    }
    oriel_surface *sfb = oriel_session_first_surface(s);
    if (!sfb || maps_seen != 2) {
        printf("xmapws: FAIL (second window not managed)\n");
        return 1;
    }

    /* Title change -> PropertyNotify -> SURFACE_TITLE + info.title. */
    XStoreName(cd, b, "xmapws-title");
    XFlush(cd);
    for (int i = 0; i < 100 && !title_seen; i++) {
        oriel_loop_poll_once(loop);
        usleep(10000);
    }
    if (!title_seen || strcmp(oriel_surface_get_info(sfb)->title, "xmapws-title") != 0) {
        printf("xmapws: FAIL (title event/title update missing: '%s')\n",
               oriel_surface_get_info(sfb)->title);
        return 1;
    }

    /* Urgency hint -> PropertyNotify (WM_HINTS) -> urgent state. */
    XWMHints hints = { .flags = XUrgencyHint };
    XSetWMHints(cd, b, &hints);
    XFlush(cd);
    for (int i = 0; i < 100 && !urgent_seen; i++) {
        oriel_loop_poll_once(loop);
        usleep(10000);
    }
    if (!urgent_seen || !oriel_surface_get_info(sfb)->urgent) {
        printf("xmapws: FAIL (urgency hint not observed)\n");
        return 1;
    }

    /* Pointer enters the managed window -> EnterNotify -> focus. */
    XWarpPointer(cd, None, DefaultRootWindow(cd), 0, 0, 0, 0, 100, 80);
    XFlush(cd);
    for (int i = 0; i < 100 && focus_in_seen == 0; i++) {
        oriel_loop_poll_once(loop);
        usleep(10000);
    }
    if (focus_in_seen == 0) {
        printf("xmapws: FAIL (no focus after pointer enter)\n");
        return 1;
    }

    /* ---- audit D2: WM_CHANGE_STATE requests + WM_STATE upkeep -------
     * ICCCM 4.1.4: "If the transition is from the Normal to the Iconic
     * state, the client should send a ClientMessage event to the root
     * with: Type == the atom WM_CHANGE_STATE, Data[0] == IconicState".
     * These used to be dropped: a client's minimize button did
     * nothing.  ICCCM 4.1.3.1: the WM "will place a WM_STATE property
     * on each top-level client window that is not in the Withdrawn
     * state" -- never written before. */
    {
        Atom wmstate = XInternAtom(cd, "WM_STATE", False);
        long *prop = NULL;
        Atom t;
        int f;
        unsigned long n, left;

        if (XGetWindowProperty(cd, b, wmstate, 0, 2, False, wmstate,
                               &t, &f, &n, &left,
                               (unsigned char **)&prop) != Success ||
            !prop || n < 1 || prop[0] != NormalState) {
            printf("xmapws: FAIL (WM_STATE not NormalState while mapped)\n");
            XFree(prop);
            return 1;
        }
        XFree(prop);

        /* §4 FIRST PHASE -- REFUSE: with no grant installed the
         * request changes NOTHING (the backend applies nothing by
         * default).  On the pre-§4 code this window would iconify
         * here. */
        XClientMessageEvent cm = {0};
        cm.type = ClientMessage;
        cm.window = b;
        cm.message_type = XInternAtom(cd, "WM_CHANGE_STATE", False);
        cm.format = 32;
        cm.data.l[0] = IconicState;
        XSendEvent(cd, RootWindow(cd, DefaultScreen(cd)), False,
                   SubstructureRedirectMask | SubstructureNotifyMask,
                   (XEvent *)&cm);
        XFlush(cd);
        for (int i = 0; i < 50; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        if (XGetWindowProperty(cd, b, wmstate, 0, 2, False, wmstate,
                               &t, &f, &n, &left,
                               (unsigned char **)&prop) != Success ||
            !prop || n < 1 || prop[0] != NormalState) {
            printf("xmapws: FAIL (iconify applied without a grant: "
                   "§4 default must be refuse)\n");
            XFree(prop);
            return 1;
        }
        XFree(prop);

        /* §4 SECOND PHASE -- GRANT: the WM's handler says yes and the
         * window STAYS managed, just hidden. */
        minimize_grant = 1;
        cm.type = ClientMessage;
        cm.window = b;
        cm.message_type = XInternAtom(cd, "WM_CHANGE_STATE", False);
        cm.format = 32;
        cm.data.l[0] = IconicState;
        XSendEvent(cd, RootWindow(cd, DefaultScreen(cd)), False,
                   SubstructureRedirectMask | SubstructureNotifyMask,
                   (XEvent *)&cm);
        XFlush(cd);
        for (int i = 0; i < 100; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        if (oriel_session_surface_count(s) != 1) {
            printf("xmapws: FAIL (iconify request unmanaged the window)\n");
            return 1;
        }
        if (XGetWindowProperty(cd, b, wmstate, 0, 2, False, wmstate,
                               &t, &f, &n, &left,
                               (unsigned char **)&prop) != Success ||
            !prop || n < 1 || prop[0] != IconicState) {
            printf("xmapws: FAIL (WM_STATE not IconicState after iconify)\n");
            XFree(prop);
            return 1;
        }
        XFree(prop);
        if (!oriel_surface_get_info(sfb)->hidden) {
            printf("xmapws: FAIL (iconify did not mark the surface hidden)\n");
            return 1;
        }

        /* restore request: remapped + NormalState again */
        cm.data.l[0] = NormalState;
        XSendEvent(cd, RootWindow(cd, DefaultScreen(cd)), False,
                   SubstructureRedirectMask | SubstructureNotifyMask,
                   (XEvent *)&cm);
        XFlush(cd);
        for (int i = 0; i < 100; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        XWindowAttributes wa;
        if (!XGetWindowAttributes(cd, b, &wa) ||
            wa.map_state != IsViewable) {
            printf("xmapws: FAIL (restore request did not remap)\n");
            return 1;
        }
        if (XGetWindowProperty(cd, b, wmstate, 0, 2, False, wmstate,
                               &t, &f, &n, &left,
                               (unsigned char **)&prop) != Success ||
            !prop || n < 1 || prop[0] != NormalState) {
            printf("xmapws: FAIL (WM_STATE not NormalState after restore)\n");
            XFree(prop);
            return 1;
        }
        XFree(prop);
        if (oriel_surface_get_info(sfb)->hidden) {
            printf("xmapws: FAIL (restore did not clear the hidden flag)\n");
            return 1;
        }

        /* a REAL unmap still withdraws (unchanged behavior) */
        XUnmapWindow(cd, b);
        XFlush(cd);
        for (int i = 0; i < 100 && oriel_session_surface_count(s) != 0; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        if (oriel_session_surface_count(s) != 0) {
            printf("xmapws: FAIL (real unmap no longer withdraws)\n");
            return 1;
        }
    }

    /* ---- audit D3: ConfigureRequest stacking, policy, hints ----
     * and audit D9: session-API focus keeps _NET_ACTIVE_WINDOW in
     * step (ICCCM 4.1.5: the WM must answer configure requests, and
     * it determines stacking). */
    {
        Window c1 = XCreateSimpleWindow(cd, DefaultRootWindow(cd),
                                        10, 10, 100, 80, 1,
                                        BlackPixel(cd, DefaultScreen(cd)),
                                        WhitePixel(cd, DefaultScreen(cd)));
        Window c2 = XCreateSimpleWindow(cd, DefaultRootWindow(cd),
                                        150, 10, 100, 80, 1,
                                        BlackPixel(cd, DefaultScreen(cd)),
                                        WhitePixel(cd, DefaultScreen(cd)));
        /* c2 declares its own max size (ICCCM 4.2.9): a request past
         * it must be clamped, not applied raw. */
        XSizeHints sh;
        sh.flags = PMaxSize;
        sh.max_width = 150;
        sh.max_height = 120;
        XSetWMNormalHints(cd, c2, &sh);
        XMapWindow(cd, c1);
        XMapWindow(cd, c2);
        XFlush(cd);
        for (int i = 0; i < 200 && oriel_session_surface_count(s) != 2; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        if (oriel_session_surface_count(s) != 2) {
            printf("xmapws: FAIL (D3 windows not managed)\n");
            return 1;
        }

        /* stacking: c2 is on top (created later).  The client raises
         * c1 -- XRaiseWindow is a ConfigureRequest(CWStackMode Above)
         * the WM must answer; XQueryTree lists topmost first. */
        XRaiseWindow(cd, c1);
        XFlush(cd);
        for (int i = 0; i < 100; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        Window root_ret, parent_ret, *kids = NULL;
        unsigned int nkids = 0;
        int c1_on_top = 0;
        if (XQueryTree(cd, DefaultRootWindow(cd), &root_ret, &parent_ret,
                       &kids, &nkids)) {
            int p1 = -1, p2 = -1;
            for (unsigned int i = 0; i < nkids; i++) {
                if (kids[i] == c1) p1 = (int)i;
                if (kids[i] == c2) p2 = (int)i;
            }
            /* XQueryTree lists children bottom-to-top: c1 on top
             * means it comes AFTER c2. */
            c1_on_top = p1 >= 0 && p2 >= 0 && p1 > p2;
            XFree(kids);
        }
        if (!c1_on_top) {
            printf("xmapws: FAIL (stacking request dropped)\n");
            return 1;
        }

        /* audit D9: focus via the session API moves the real focus
         * and _NET_ACTIVE_WINDOW follows. */
        oriel_surface *sfc1 =
            oriel_session_find_surface(s, (oriel_surface_id)c1);
        if (!sfc1) { printf("xmapws: FAIL (c1 surface)\n"); return 1; }
        oriel_session_focus_surface(s, sfc1);
        for (int i = 0; i < 50; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        Atom net_active = XInternAtom(cd, "_NET_ACTIVE_WINDOW", False);
        Atom t;
        int f;
        unsigned long n, left;
        unsigned char *d = NULL;
        if (XGetWindowProperty(cd, DefaultRootWindow(cd), net_active,
                               0, 1, False, XA_WINDOW, &t, &f, &n,
                               &left, &d) != Success || !d || n < 1 ||
            *(Window *)d != c1) {
            printf("xmapws: FAIL (_NET_ACTIVE_WINDOW not updated by the "
                   "session focus op)\n");
            XFree(d);
            return 1;
        }
        XFree(d);

        /* audit D3 clobber: the handler's policy must win over the
         * raw client values. */
        geom_intercept = 1;
        XMoveResizeWindow(cd, c1, 5, 5, 500, 400);
        XFlush(cd);
        for (int i = 0; i < 100; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        const oriel_surface_info *i1 = oriel_surface_get_info(sfc1);
        if (!i1 || i1->x != 30 || i1->y != 30 ||
            i1->w != 111 || i1->h != 121) {
            printf("xmapws: FAIL (configure handler policy clobbered: "
                   "%d,%d %dx%d)\n",
                   i1 ? i1->x : -1, i1 ? i1->y : -1,
                   i1 ? i1->w : -1, i1 ? i1->h : -1);
            return 1;
        }

        /* audit D3 hints: the 900x700 request clamps to c2's own
         * declared max. */
        XResizeWindow(cd, c2, 900, 700);
        XFlush(cd);
        for (int i = 0; i < 100; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        oriel_surface *sfc2 =
            oriel_session_find_surface(s, (oriel_surface_id)c2);
        const oriel_surface_info *i2 =
            sfc2 ? oriel_surface_get_info(sfc2) : NULL;
        if (!i2 || i2->w != 150 || i2->h != 120) {
            printf("xmapws: FAIL (WM_NORMAL_HINTS max not clamped: %dx%d)\n",
                   i2 ? i2->w : -1, i2 ? i2->h : -1);
            return 1;
        }

        /* §4/EWMH 5.7: granted fullscreen/maximize must change the REAL
         * window geometry and keep _NET_WM_STATE in sync; leaving the
         * state restores the old geometry (client-visible through
         * XGetWindowAttributes and the X property). */
        Atom fs_atom = XInternAtom(cd, "_NET_WM_STATE_FULLSCREEN", False);
        Atom mv_atom = XInternAtom(cd, "_NET_WM_STATE_MAXIMIZED_VERT", False);
        Atom mh_atom = XInternAtom(cd, "_NET_WM_STATE_MAXIMIZED_HORZ", False);
        int ox, oy, ow, oh;
        client_geometry(cd, c2, &ox, &oy, &ow, &oh);
        /* Assert against the WM's OWN output, not the X screen: on a
         * host whose RandR advertises modes larger than the screen
         * (the arch CI runner), the WM legitimately fullscreens to its
         * output size and DisplayWidth/Height lie about what to
         * expect. */
        int sw = 0, screen_h = 0;
        oriel_output *pout = oriel_session_primary_output(s);
        const oriel_output_info *poi = oriel_output_get_info(pout);
        if (poi) {
            sw = poi->width;
            screen_h = poi->height;
        }
        if (ow != 150 || oh != 120) {
            printf("xmapws: FAIL (base geometry before fullscreen %dx%d)\n",
                   ow, oh);
            return 1;
        }

        /* fullscreen ON: a CONDITION-WAIT, not a fixed soak -- the
         * emulated aarch64 CI runner can take far longer than the
         * WM's reply round-trip on native hardware.  Same assertion,
         * more patience. */
        send_wm_state(cd, c2, 1, fs_atom, 0);
        int fx = -1, fy = -1, fw = -1, fh = -1;
        for (int i = 0; i < 600; i++) {
            oriel_loop_poll_once(loop);
            usleep(20000);
            client_geometry(cd, c2, &fx, &fy, &fw, &fh);
            if (fw == sw && fh == screen_h && fx == 0 && fy == 0 &&
                window_has_state(cd, c2, fs_atom))
                break;
        }
        if (fw != sw || fh != screen_h || fx != 0 || fy != 0 ||
            !window_has_state(cd, c2, fs_atom)) {
            printf("xmapws: FAIL (fullscreen not applied: geometry "
                   "%d,%d %dx%d (screen %dx%d), state=%d)\n",
                   fx, fy, fw, fh, sw, screen_h,
                   window_has_state(cd, c2, fs_atom));
            return 1;
        }
        /* fullscreen OFF: old geometry restored, atom removed */
        send_wm_state(cd, c2, 0, fs_atom, 0);
        for (int i = 0; i < 100 && window_has_state(cd, c2, fs_atom); i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        for (int i = 0; i < 20; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        client_geometry(cd, c2, &fx, &fy, &fw, &fh);
        if (fx != ox || fy != oy || fw != ow || fh != oh ||
            window_has_state(cd, c2, fs_atom)) {
            printf("xmapws: FAIL (leave fullscreen did not restore: "
                   "%d,%d %dx%d want %d,%d %dx%d, state=%d)\n",
                   fx, fy, fw, fh, ox, oy, ow, oh,
                   window_has_state(cd, c2, fs_atom));
            return 1;
        }

        /* maximize ON: same output-filling geometry, both EWMH atoms */
        send_wm_state(cd, c2, 1, mv_atom, mh_atom);
        for (int i = 0; i < 100; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        client_geometry(cd, c2, &fx, &fy, &fw, &fh);
        if (fw != sw || fh != screen_h ||
            !window_has_state(cd, c2, mv_atom) ||
            !window_has_state(cd, c2, mh_atom)) {
            printf("xmapws: FAIL (maximize not applied: geometry "
                   "%d,%d %dx%d, state=%d/%d)\n",
                   fx, fy, fw, fh,
                   window_has_state(cd, c2, mv_atom),
                   window_has_state(cd, c2, mh_atom));
            return 1;
        }
        /* maximize OFF: geometry restored, both atoms removed */
        send_wm_state(cd, c2, 0, mv_atom, mh_atom);
        for (int i = 0;
             i < 100 && (window_has_state(cd, c2, mv_atom) ||
                         window_has_state(cd, c2, mh_atom)); i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        for (int i = 0; i < 20; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        client_geometry(cd, c2, &fx, &fy, &fw, &fh);
        if (fx != ox || fy != oy || fw != ow || fh != oh ||
            window_has_state(cd, c2, mv_atom) ||
            window_has_state(cd, c2, mh_atom)) {
            printf("xmapws: FAIL (leave maximize did not restore: "
                   "%d,%d %dx%d want %d,%d %dx%d, state=%d/%d)\n",
                   fx, fy, fw, fh, ox, oy, ow, oh,
                   window_has_state(cd, c2, mv_atom),
                   window_has_state(cd, c2, mh_atom));
            return 1;
        }
    }

    /* ---- §6.1: override-redirect windows (menus, tooltips) ------
     * They map without WM involvement; oriel reports map/unmap and
     * nothing else: no workspace, never focusable, never tiled. */
    {
        XSetWindowAttributes sa = {0};
        sa.override_redirect = True;
        Window menu = XCreateWindow(cd, DefaultRootWindow(cd),
                                    100, 100, 80, 20, 0,
                                    CopyFromParent, CopyFromParent,
                                    CopyFromParent,
                                    CWOverrideRedirect, &sa);
        or_win = (oriel_surface_id)menu;
        or_map_seen = 0;
        XMapRaised(cd, menu);
        XFlush(cd);
        for (int i = 0; i < 50; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        if (or_map_seen < 1) {
            printf("xmapws: FAIL (OR window map not reported)\n");
            return 1;
        }
        oriel_surface *orsf = oriel_session_find_surface(s, menu);
        if (!orsf) {
            printf("xmapws: FAIL (OR window has no surface)\n");
            return 1;
        }
        if (oriel_surface_workspace(orsf) != NULL) {
            printf("xmapws: FAIL (OR window has workspace membership)\n");
            return 1;
        }
        const oriel_surface_info *osi = oriel_surface_get_info(orsf);
        if (!osi || osi->role != ORIEL_ROLE_OR) {
            printf("xmapws: FAIL (OR window role not OR)\n");
            return 1;
        }
        or_unmap_seen = 0;
        XUnmapWindow(cd, menu);
        XFlush(cd);
        for (int i = 0; i < 50; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        if (or_unmap_seen < 1) {
            printf("xmapws: FAIL (OR window unmap not reported)\n");
            return 1;
        }
        XDestroyWindow(cd, menu);
        XFlush(cd);
        for (int i = 0; i < 50; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        if (oriel_session_find_surface(s, menu) != NULL) {
            printf("xmapws: FAIL (OR surface outlived its window)\n");
            return 1;
        }
        /* The regression: a menu closing is followed by the WM
         * re-arranging (a real DE re-tiles on surface destroy).  The
         * old DestroyNotify path unlinked nothing, so this walked the
         * freed surface -- a use-after-free under ASan, a segfault
         * for orion in orion_arrange. */
        if (!oriel_session_arrange(s)) {
            printf("xmapws: FAIL (arrange after OR destroy)\n");
            return 1;
        }
    }

    /* ---- §2.1/§5: every managed window reports a toplevel role ---- */
    {
        /* 'tsf': the function already has an 'sf' in scope (shadowing
         * it broke -Werror on a fresh clone). */
        oriel_surface *tsf = oriel_session_first_surface(s);
        oriel_toplevel *tl = NULL;
        while (tsf && !tl) {
            tl = oriel_surface_toplevel(tsf);
            if (!tl)
                tsf = oriel_session_next_surface(s, tsf);
        }
        if (!tsf || !tl) {
            printf("xmapws: FAIL (no managed window for role test)\n");
            return 1;
        }
        if (oriel_surface_role_kind(tsf) != ORIEL_ROLE_KIND_TOPLEVEL ||
            oriel_toplevel_surface(tl) != tsf ||
            oriel_toplevel_title(tl) == NULL) {
            printf("xmapws: FAIL (toplevel role object accessors)\n");
            return 1;
        }
        oriel_listener tldl = { .notify = on_tl_role_destroyed };
        oriel_signal_add(oriel_toplevel_destroy_signal(tl), &tldl);
        /* destroy the client: the role must signal exactly once */
        Window w1 = (Window)oriel_surface_get_id(tsf);
        XDestroyWindow(cd, w1);
        XFlush(cd);
        for (int i = 0; i < 50; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        if (tl_role_destroyed != 1) {
            printf("xmapws: FAIL (toplevel role destroy signal %d)\n",
                   tl_role_destroyed);
            return 1;
        }
    }

    /* ---- ICCCM 4.1.7: the three focus models ----
     * WM_TAKE_FOCUS clients get the ClientMessage with a REAL
     * timestamp and are never force-focused; Input=false clients are
     * never SetInputFocus'd; plain passive clients get the focus. */
    {
        Atom take_focus = XInternAtom(cd, "WM_TAKE_FOCUS", False);

        /* (a) locally active: WM_TAKE_FOCUS in WM_PROTOCOLS */
        Window la = XCreateSimpleWindow(cd, DefaultRootWindow(cd),
                                        10, 10, 100, 60, 1,
                                        BlackPixel(cd, DefaultScreen(cd)),
                                        WhitePixel(cd, DefaultScreen(cd)));
        XSetWMProtocols(cd, la, &take_focus, 1);
        XMapWindow(cd, la);
        XFlush(cd);
        for (int i = 0; i < 50; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        oriel_x11_focus_window(x, la);
        XFlush(cd);
        int got_msg = 0;
        unsigned long msg_ts = 0;
        for (int i = 0; i < 100 && !got_msg; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
            while (XPending(cd)) {
                XEvent ev;
                XNextEvent(cd, &ev);
                if (ev.type == ClientMessage &&
                    ev.xclient.message_type ==
                        XInternAtom(cd, "WM_PROTOCOLS", False) &&
                    ev.xclient.window == la &&
                    (Atom)ev.xclient.data.l[0] == take_focus) {
                    got_msg = 1;
                    msg_ts = (unsigned long)ev.xclient.data.l[1];
                }
            }
        }
        if (!got_msg) {
            printf("xmapws: FAIL (WM_TAKE_FOCUS message never arrived)\n");
            return 1;
        }
        if (msg_ts == 0) {
            printf("xmapws: FAIL (WM_TAKE_FOCUS timestamp is CurrentTime"
                   ", not a real event time)\n");
            return 1;
        }
        Window focus_back = None;
        int revert_to = 0;
        XGetInputFocus(cd, &focus_back, &revert_to);
        if (focus_back == la) {
            printf("xmapws: FAIL (WM force-focused a WM_TAKE_FOCUS"
                   " client -- spec violation)\n");
            return 1;
        }

        /* (b) globally active: WM_HINTS Input = false */
        Window ga = XCreateSimpleWindow(cd, DefaultRootWindow(cd),
                                        10, 10, 100, 60, 1,
                                        BlackPixel(cd, DefaultScreen(cd)),
                                        WhitePixel(cd, DefaultScreen(cd)));
        XWMHints noinput = { .flags = InputHint, .input = False };
        XSetWMHints(cd, ga, &noinput);
        XMapWindow(cd, ga);
        XFlush(cd);
        for (int i = 0; i < 50; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        oriel_x11_focus_window(x, ga);
        for (int i = 0; i < 50; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        XGetInputFocus(cd, &focus_back, &revert_to);
        if (focus_back == ga) {
            printf("xmapws: FAIL (WM focused an Input=false client)\n");
            return 1;
        }

        /* (c) passive (no protocols, default Input): gets the focus.
         * Own window: everything earlier was either withdrawn by the
         * sections before this one or lives on a hidden workspace. */
        Window pa = XCreateSimpleWindow(cd, DefaultRootWindow(cd),
                                        10, 10, 100, 60, 1,
                                        BlackPixel(cd, DefaultScreen(cd)),
                                        WhitePixel(cd, DefaultScreen(cd)));
        XMapWindow(cd, pa);
        XFlush(cd);
        for (int i = 0; i < 50; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        oriel_x11_focus_window(x, pa);
        for (int i = 0; i < 50; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        XGetInputFocus(cd, &focus_back, &revert_to);
        if (focus_back != pa) {
            printf("xmapws: FAIL (passive client did not get the focus:"
                   " 0x%lx vs 0x%lx)\n", focus_back, pa);
            return 1;
        }
        XDestroyWindow(cd, la);
        XDestroyWindow(cd, ga);
        XDestroyWindow(cd, pa);
        XFlush(cd);
        for (int i = 0; i < 50; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
    }

    /* ---- ICCCM 4.2.3: the map-time synthetic ConfigureNotify ----
     * A window that NOTHING moves (no geometry handler installed:
     * the SS4 refuse default) still must receive a ConfigureNotify
     * with its final geometry at map -- no real XConfigureWindow
     * event can exist for it, so the ONLY possible source is the
     * WM's synthetic. */
    {
        Window quiet = XCreateSimpleWindow(cd, DefaultRootWindow(cd),
                                           33, 44, 120, 80, 1,
                                           BlackPixel(cd, DefaultScreen(cd)),
                                           WhitePixel(cd, DefaultScreen(cd)));
        XSelectInput(cd, quiet, StructureNotifyMask);
        XMapWindow(cd, quiet);
        XFlush(cd);
        int got = 0;
        XConfigureEvent *seen = NULL;
        XConfigureEvent storage;
        for (int i = 0; i < 100 && !got; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
            while (XPending(cd)) {
                XEvent ev;
                XNextEvent(cd, &ev);
                if (ev.type == ConfigureNotify && ev.xconfigure.window == quiet) {
                    storage = ev.xconfigure;
                    seen = &storage;
                    got = 1;
                }
            }
        }
        if (!got) {
            printf("xmapws: FAIL (no synthetic ConfigureNotify at map)\n");
            return 1;
        }
        if (seen->x != 33 || seen->y != 44 ||
            seen->width != 120 || seen->height != 80) {
            printf("xmapws: FAIL (synthetic configure geometry %d,%d %dx%d"
                   ", expected the unmoved 33,44 120x80)\n",
                   seen->x, seen->y, seen->width, seen->height);
            return 1;
        }
        XDestroyWindow(cd, quiet);
        XFlush(cd);
        for (int i = 0; i < 50; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
    }

    /* ---- ICCCM 4.3: the WM_S<screen> manager selection -------------
     * Take it, broadcast MANAGER, then a replacing WM takes it from
     * us: we must see WM_REPLACED, release the root redirect, and
     * re-take everything afterwards (the sections below still need
     * the redirect). */
    {
        /* hear the MANAGER broadcast on the root.  XSync, not
         * XFlush: the broadcast is sent on the WM's connection, so
         * the order of our bytes leaving the socket proves nothing
         * -- the server may process the broadcast before it
         * processes our select, and the event goes nowhere (this
         * exact race failed every run on Ubuntu 24.04).  XSync
         * round-trips: the select is server-side before the WM
         * sends. */
        XSelectInput(cd, DefaultRootWindow(cd), SubstructureNotifyMask);
        XSync(cd, False);
        if (!oriel_x11_take_wm_selection(x)) {
            printf("xmapws: FAIL (could not take the manager "
                   "selection)\n");
            return 1;
        }
        Atom wm_s0 = XInternAtom(cd, "WM_S0", False);
        Window owner = XGetSelectionOwner(cd, wm_s0);
        if (owner == None) {
            printf("xmapws: FAIL (nobody owns WM_S0 after taking it)\n");
            return 1;
        }
        int saw_manager = 0;
        for (int i = 0; i < 100 && !saw_manager; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
            while (XPending(cd)) {
                XEvent ev;
                XNextEvent(cd, &ev);
                if (ev.type == ClientMessage &&
                    ev.xclient.message_type ==
                        XInternAtom(cd, "MANAGER", False) &&
                    (Atom)ev.xclient.data.l[1] == wm_s0)
                    saw_manager = 1;
            }
        }
        if (!saw_manager) {
            printf("xmapws: FAIL (no MANAGER broadcast for WM_S0)\n");
            return 1;
        }

        /* a replacing WM takes the selection from us */
        Window usurper = XCreateSimpleWindow(cd, DefaultRootWindow(cd),
                                             -1, -1, 1, 1, 0, 0, 0);
        XSetSelectionOwner(cd, wm_s0, usurper, CurrentTime);
        XFlush(cd);
        wm_replaced_seen = 0;
        for (int i = 0; i < 100 && !wm_replaced_seen; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        if (!wm_replaced_seen) {
            printf("xmapws: FAIL (SelectionClear never became "
                   "ORIEL_EV_WM_REPLACED)\n");
            return 1;
        }
        /* the usurper does not hold SubstructureRedirect, and we
         * released it: the root must be claimable from the client
         * connection now */
        XSelectInput(cd, DefaultRootWindow(cd),
                     SubstructureRedirectMask | SubstructureNotifyMask);
        XSync(cd, False);   /* BadAccess here would abort the test */
        /* restore: give the redirect back to the WM.  XSync: the
         * WM's redirect_root (its own connection) succeeds only
         * once the server has processed this drop -- a flush is
         * not a guarantee, a sync is. */
        XSelectInput(cd, DefaultRootWindow(cd), SubstructureNotifyMask);
        XSync(cd, False);
        for (int i = 0; i < 50; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        if (!oriel_x11_redirect_root(x)) {
            printf("xmapws: FAIL (could not re-take the root redirect)\n");
            return 1;
        }
        if (!oriel_x11_take_wm_selection(x)) {
            printf("xmapws: FAIL (could not re-take the selection)\n");
            return 1;
        }
    }

    /* ---- fixed-limit removal: _NET_CLIENT_LIST holds EVERY client ----
     * The old Window wins[256] dropped every client after the 256th
     * from the root property, so pagers and taskbars missed windows.
     * 257 windows must all be listed. */
    {
        enum { N_LIST = 257 };
        Window many[N_LIST];
        for (int i = 0; i < N_LIST; i++) {
            many[i] = XCreateSimpleWindow(cd, DefaultRootWindow(cd),
                                          20, 20, 60, 40, 0,
                                          BlackPixel(cd, DefaultScreen(cd)),
                                          WhitePixel(cd, DefaultScreen(cd)));
            XMapWindow(cd, many[i]);
        }
        XFlush(cd);
        for (int i = 0; i < 300; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        if (oriel_session_surface_count(s) < N_LIST) {
            printf("xmapws: FAIL (only %d surfaces for the client list)\n",
                   (int)oriel_session_surface_count(s));
            return 1;
        }
        Atom a_list = XInternAtom(cd, "_NET_CLIENT_LIST", False);
        Atom type = None;
        int fmt = 0;
        unsigned long nitems = 0, rest = 0;
        unsigned char *prop = NULL;
        if (XGetWindowProperty(cd, DefaultRootWindow(cd), a_list, 0, 1024,
                               False, XA_WINDOW, &type, &fmt,
                               &nitems, &rest, &prop) != Success || !prop) {
            printf("xmapws: FAIL (no _NET_CLIENT_LIST)\n");
            return 1;
        }
        if (nitems < N_LIST) {
            printf("xmapws: FAIL (_NET_CLIENT_LIST has %lu of %d)\n",
                   nitems, N_LIST);
            XFree(prop);
            return 1;
        }
        /* every XID must be present -- a set-membership scan */
        Window *ids = (Window *)prop;
        int missing = 0;
        for (int i = 0; i < N_LIST && !missing; i++) {
            int found = 0;
            for (unsigned long k = 0; k < nitems; k++)
                if (ids[k] == many[i]) { found = 1; break; }
            if (!found) missing = 1;
        }
        XFree(prop);
        if (missing) {
            printf("xmapws: FAIL (a 257-window client missing from "
                   "_NET_CLIENT_LIST)\n");
            return 1;
        }
        for (int i = 0; i < N_LIST; i++)
            XDestroyWindow(cd, many[i]);
        XFlush(cd);
        for (int i = 0; i < 300; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
    }

    /* ---- ICCCM 4.1.2.3: WM_NORMAL_HINTS aspect + gravity, real X ----
     * Derive the tile first: a plain window in the same slot, then
     * the same slot with a 2:1 aspect range + Center gravity.  The
     * aspect must hold (w == 2*h whatever the tile size) and the
     * window must be CENTERED in that tile; the server-side
     * geometry must match what the session applied. */
    {
        Window probe = XCreateSimpleWindow(cd, DefaultRootWindow(cd),
                                           10, 10, 100, 80, 1,
                                           BlackPixel(cd, DefaultScreen(cd)),
                                           WhitePixel(cd, DefaultScreen(cd)));
        XMapWindow(cd, probe);
        XFlush(cd);
        for (int i = 0; i < 50; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        if (!oriel_session_arrange(s)) {
            printf("xmapws: FAIL (arrange with the probe)\n");
            return 1;
        }
        oriel_session_commit(s);   /* a DE applies what it arranged */
        oriel_surface *sp = oriel_session_find_surface(s, (oriel_surface_id)probe);
        const oriel_surface_info *ip = sp ? oriel_surface_get_info(sp) : NULL;
        if (!ip) {
            printf("xmapws: FAIL (probe not managed)\n");
            return 1;
        }
        int32_t tx = ip->x, ty = ip->y, tw = ip->w, th = ip->h;
        XDestroyWindow(cd, probe);
        XFlush(cd);
        for (int i = 0; i < 50; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }

        /* the same slot, now with aspect 2:1 and center gravity */
        Window ag = XCreateSimpleWindow(cd, DefaultRootWindow(cd),
                                        10, 10, 100, 80, 1,
                                        BlackPixel(cd, DefaultScreen(cd)),
                                        WhitePixel(cd, DefaultScreen(cd)));
        XSizeHints sh = {0};
        sh.flags = PAspect | PWinGravity;
        sh.min_aspect.x = 2; sh.min_aspect.y = 1;
        sh.max_aspect.x = 2; sh.max_aspect.y = 1;
        sh.win_gravity = CenterGravity;   /* the X number 5 */
        XSetWMNormalHints(cd, ag, &sh);
        XMapWindow(cd, ag);
        XFlush(cd);
        for (int i = 0; i < 50; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        if (!oriel_session_arrange(s)) {
            printf("xmapws: FAIL (arrange with the aspect window)\n");
            return 1;
        }
        oriel_session_commit(s);   /* a DE applies what it arranged */
        for (int i = 0; i < 50; i++) {   /* the loop flushes the WM's
                                          * connection to the server */
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        oriel_surface *sag = oriel_session_find_surface(s, (oriel_surface_id)ag);
        const oriel_surface_info *iag = sag ? oriel_surface_get_info(sag) : NULL;
        if (!iag) {
            printf("xmapws: FAIL (aspect/gravity client not managed)\n");
            return 1;
        }
        if (iag->w != 2 * iag->h) {
            printf("xmapws: FAIL (aspect not applied: %dx%d, expected "
                   "w == 2*h)\n", iag->w, iag->h);
            return 1;
        }
        if (iag->x != tx + (tw - iag->w) / 2 ||
            iag->y != ty + (th - iag->h) / 2) {
            printf("xmapws: FAIL (center gravity not applied: +%d+%d, "
                   "expected +%d+%d for the tile %dx%d+%d+%d)\n",
                   iag->x, iag->y,
                   (int)(tx + (tw - iag->w) / 2),
                   (int)(ty + (th - iag->h) / 2),
                   (int)tw, (int)th, (int)tx, (int)ty);
            return 1;
        }
        /* the server-side truth must match the session's apply */
        Window root_ret;
        int px, py;
        unsigned int pw, ph, bw, dep;
        if (!XGetGeometry(cd, ag, &root_ret, &px, &py, &pw, &ph, &bw, &dep) ||
            px != iag->x || py != iag->y ||
            (int)pw != iag->w || (int)ph != iag->h) {
            printf("xmapws: FAIL (server geometry %ux%u+%d+%d vs applied "
                   "%dx%d+%d+%d)\n", pw, ph, px, py,
                   iag->w, iag->h, iag->x, iag->y);
            return 1;
        }
        XDestroyWindow(cd, ag);
        XFlush(cd);
        for (int i = 0; i < 50; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
    }

    /* ---- ICCCM 4.1.2.6: WM_TRANSIENT_FOR + window groups ----------
     * A main window M with a dialog D (transient for M, grouped via
     * WM_HINTS window_group).  Real X clients; every check reads
     * back from the server: the session's parsed fields, stacking
     * order (XQueryTree lists bottom-to-top), the leader raise
     * carrying the dialog, and group iconify/restore (WM_STATE on
     * the dialog read from the server). */
    {
        Window M = XCreateSimpleWindow(cd, DefaultRootWindow(cd),
                                       10, 10, 200, 100, 1,
                                       BlackPixel(cd, DefaultScreen(cd)),
                                       WhitePixel(cd, DefaultScreen(cd)));
        Window D = XCreateSimpleWindow(cd, DefaultRootWindow(cd),
                                       20, 20, 120, 60, 1,
                                       BlackPixel(cd, DefaultScreen(cd)),
                                       WhitePixel(cd, DefaultScreen(cd)));
        XSetTransientForHint(cd, D, M);
        XWMHints gh = { .flags = WindowGroupHint, .window_group = M };
        XSetWMHints(cd, D, &gh);
        XMapWindow(cd, M);
        XMapWindow(cd, D);
        XFlush(cd);
        for (int i = 0; i < 50; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        oriel_surface *sd = oriel_session_find_surface(s, (oriel_surface_id)D);
        const oriel_surface_info *id_ = sd ? oriel_surface_get_info(sd) : NULL;
        if (!id_) {
            printf("xmapws: FAIL (dialog not managed)\n");
            return 1;
        }
        if (id_->transient_for != (oriel_surface_id)M) {
            printf("xmapws: FAIL (WM_TRANSIENT_FOR not parsed: %llu vs "
                   "0x%lx)\n",
                   (unsigned long long)id_->transient_for, M);
            return 1;
        }
        if (id_->group_leader != (oriel_surface_id)M) {
            printf("xmapws: FAIL (window_group not parsed: %llu vs "
                   "0x%lx)\n",
                   (unsigned long long)id_->group_leader, M);
            return 1;
        }
        /* stacking: D above M (XQueryTree: bottom-to-top) */
        if (!stack_ok(cd, M, D)) {
            printf("xmapws: FAIL (dialog not above its leader)\n");
            return 1;
        }
        /* raising the leader carries the dialog */
        XRaiseWindow(cd, M);
        XFlush(cd);
        for (int i = 0; i < 50; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        if (!stack_ok(cd, M, D)) {
            printf("xmapws: FAIL (dialog lost above its leader on the "
                   "leader's raise)\n");
            return 1;
        }
        /* group iconify: minimize M, the dialog follows (WM_STATE on
         * D read back from the server) */
        oriel_surface *sm = oriel_session_find_surface(s, (oriel_surface_id)M);
        if (!sm) {
            printf("xmapws: FAIL (leader surface not found; M=0x%lx "
                   "D=0x%lx count=%zu)\n", M, D,
                   oriel_session_surface_count(s));
            XWindowAttributes mwa;
            int m_alive = XGetWindowAttributes(cd, M, &mwa);
            printf("  M alive=%d map_state=%d\n", m_alive,
                   m_alive ? (int)mwa.map_state : -1);
            for (oriel_surface *it = oriel_session_first_surface(s); it;
                 it = oriel_session_next_surface(s, it))
                printf("  surf id=0x%llx hidden=%d tf=%llu\n",
                       (unsigned long long)oriel_surface_get_id(it),
                       oriel_surface_get_info(it)->hidden,
                       (unsigned long long)
                           oriel_surface_get_info(it)->transient_for);
            return 1;
        }
        if (!oriel_surface_set_minimized(sm, true)) {
            printf("xmapws: FAIL (set_minimized refused)\n");
            return 1;
        }
        for (int i = 0; i < 50; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        Atom wmstate = XInternAtom(cd, "WM_STATE", False);
        Atom t;
        int f;
        unsigned long n, left;
        long *prop = NULL;
        if (XGetWindowProperty(cd, D, wmstate, 0, 2, False, AnyPropertyType,
                               &t, &f, &n, &left,
                               (unsigned char **)&prop) != Success ||
            !prop || n < 1 || prop[0] != IconicState) {
            printf("xmapws: FAIL (dialog did not iconify with its "
                   "leader; WM_STATE raw=%ld n=%lu)\n",
                   prop ? prop[0] : -999, n);
            XFree(prop);
            return 1;
        }
        XFree(prop);
        /* group restore: M back up, the dialog with it */
        if (!oriel_surface_set_minimized(sm, false)) {
            printf("xmapws: FAIL (could not restore the leader)\n");
            return 1;
        }
        for (int i = 0; i < 50; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        if (XGetWindowProperty(cd, D, wmstate, 0, 2, False, AnyPropertyType,
                               &t, &f, &n, &left,
                               (unsigned char **)&prop) != Success ||
            !prop || n < 1 || prop[0] != NormalState) {
            printf("xmapws: FAIL (dialog did not restore with its "
                   "leader)\n");
            XFree(prop);
            return 1;
        }
        XFree(prop);
        XDestroyWindow(cd, M);
        XDestroyWindow(cd, D);
        XFlush(cd);
        for (int i = 0; i < 50; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
    }

    /* ---- ICCCM 4.1.2.4: WM_HINTS initial_state == IconicState -----
     * The client asks to START iconic: the map is granted, then the
     * WM iconifies at once.  WM_STATE read back from the server. */
    {
        Window ic = XCreateSimpleWindow(cd, DefaultRootWindow(cd),
                                        10, 10, 90, 60, 1,
                                        BlackPixel(cd, DefaultScreen(cd)),
                                        WhitePixel(cd, DefaultScreen(cd)));
        XWMHints ih = { .flags = StateHint | InputHint,
                        .initial_state = IconicState,
                        .input = True };
        XSetWMHints(cd, ic, &ih);
        XMapWindow(cd, ic);
        XFlush(cd);
        for (int i = 0; i < 50; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        oriel_surface *sic = oriel_session_find_surface(s, (oriel_surface_id)ic);
        const oriel_surface_info *iic = sic ? oriel_surface_get_info(sic) : NULL;
        if (!iic) {
            printf("xmapws: FAIL (initial_state window not managed)\n");
            return 1;
        }
        if (!iic->hidden) {
            printf("xmapws: FAIL (initial_state IconicState not honored: "
                   "hidden=%d)\n", iic->hidden);
            return 1;
        }
        Atom wmstate = XInternAtom(cd, "WM_STATE", False);
        Atom t;
        int f;
        unsigned long n, left;
        long *prop = NULL;
        if (XGetWindowProperty(cd, ic, wmstate, 0, 2, False,
                               AnyPropertyType, &t, &f, &n, &left,
                               (unsigned char **)&prop) != Success ||
            !prop || n < 1 || prop[0] != IconicState) {
            printf("xmapws: FAIL (initial_state: WM_STATE not Iconic)\n");
            XFree(prop);
            return 1;
        }
        XFree(prop);
        /* and it restores normally */
        if (!oriel_surface_set_minimized(sic, false)) {
            printf("xmapws: FAIL (initial_state: restore refused)\n");
            return 1;
        }
        for (int i = 0; i < 50; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        if (XGetWindowProperty(cd, ic, wmstate, 0, 2, False,
                               AnyPropertyType, &t, &f, &n, &left,
                               (unsigned char **)&prop) != Success ||
            !prop || n < 1 || prop[0] != NormalState) {
            printf("xmapws: FAIL (initial_state: restore left WM_STATE "
                   "non-Normal)\n");
            XFree(prop);
            return 1;
        }
        XFree(prop);
        XDestroyWindow(cd, ic);
        XFlush(cd);
        for (int i = 0; i < 50; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
    }

    /* ---- ICCCM 4.1.2.5: WM_CLASS changes at any time ---------------
     * The app-id (res_class) follows a live WM_CLASS change. */
    {
        Window cl = XCreateSimpleWindow(cd, DefaultRootWindow(cd),
                                        10, 10, 90, 60, 1,
                                        BlackPixel(cd, DefaultScreen(cd)),
                                        WhitePixel(cd, DefaultScreen(cd)));
        XClassHint ch1 = { .res_name = "before", .res_class = "Before" };
        XSetClassHint(cd, cl, &ch1);
        XMapWindow(cd, cl);
        XFlush(cd);
        for (int i = 0; i < 50; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        oriel_surface *scl = oriel_session_find_surface(s, (oriel_surface_id)cl);
        if (!scl || strcmp(oriel_surface_get_info(scl)->appid, "Before") != 0) {
            printf("xmapws: FAIL (WM_CLASS not parsed: '%s')\n",
                   scl ? oriel_surface_get_info(scl)->appid : "(null)");
            return 1;
        }
        XClassHint ch2 = { .res_name = "after", .res_class = "After" };
        XSetClassHint(cd, cl, &ch2);
        XFlush(cd);
        for (int i = 0; i < 50; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        if (strcmp(oriel_surface_get_info(scl)->appid, "After") != 0) {
            printf("xmapws: FAIL (WM_CLASS change not tracked: '%s')\n",
                   oriel_surface_get_info(scl)->appid);
            return 1;
        }
        XDestroyWindow(cd, cl);
        XFlush(cd);
        for (int i = 0; i < 50; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
    }

    /* ---- ICCCM 4.1.2.1: COMPOUND_TEXT converted, not copied ---------
     * A real COMPOUND_TEXT WM_NAME ("héllo") must arrive in the
     * title as UTF-8. */
    {
        Window tn = XCreateSimpleWindow(cd, DefaultRootWindow(cd),
                                        10, 10, 90, 60, 1,
                                        BlackPixel(cd, DefaultScreen(cd)),
                                        WhitePixel(cd, DefaultScreen(cd)));
        char *src = oriel_xstrdup("h\xc3\xa9llo");   /* UTF-8 in */
        XTextProperty tp;
        /* client-side conversion: our UTF-8 text -> COMPOUND_TEXT
         * property (exactly what toolkit clients do) */
        if (Xutf8TextListToTextProperty(cd, &src, 1, XCompoundTextStyle,
                                        &tp) != Success) {
            printf("xmapws: FAIL (client COMPOUND_TEXT conversion)\n");
            return 1;
        }
        XSetWMName(cd, tn, &tp);
        XFree(tp.value);
        free(src);
        XMapWindow(cd, tn);
        XFlush(cd);
        for (int i = 0; i < 50; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        oriel_surface *stn = oriel_session_find_surface(s, (oriel_surface_id)tn);
        if (!stn || strcmp(oriel_surface_get_info(stn)->title, "h\xc3\xa9llo") != 0) {
            printf("xmapws: FAIL (COMPOUND_TEXT title: '%s' vs 'h\xc3\xa9llo')\n",
                   stn ? oriel_surface_get_info(stn)->title : "(null)");
            return 1;
        }
        XDestroyWindow(cd, tn);
        XFlush(cd);
        for (int i = 0; i < 50; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
    }

    /* ---- ICCCM 4.1.8: WM_COLORMAP_WINDOWS + installation --------------
     * A window with its own colormap and a colormap subwindow: on
     * focus, the WM installs the list bottom-to-top and the window's
     * own on top -- read back with XListInstalledColormaps. */
    {
        Window cm = XCreateSimpleWindow(cd, DefaultRootWindow(cd),
                                        10, 10, 90, 60, 1,
                                        BlackPixel(cd, DefaultScreen(cd)),
                                        WhitePixel(cd, DefaultScreen(cd)));
        Window sub = XCreateSimpleWindow(cd, cm, 5, 5, 40, 20, 0, 0, 0);
        Colormap cmap_main = XCreateColormap(cd, DefaultRootWindow(cd),
                                             DefaultVisual(cd, DefaultScreen(cd)),
                                             AllocNone);
        Colormap cmap_sub = XCreateColormap(cd, DefaultRootWindow(cd),
                                            DefaultVisual(cd, DefaultScreen(cd)),
                                            AllocNone);
        XSetWindowColormap(cd, cm, cmap_main);
        XSetWindowColormap(cd, sub, cmap_sub);
        Window list[1] = { sub };
        XChangeProperty(cd, cm, XInternAtom(cd, "WM_COLORMAP_WINDOWS", False),
                        XA_WINDOW, 32, PropModeReplace,
                        (unsigned char *)list, 1);
        XMapWindow(cd, cm);
        XFlush(cd);
        for (int i = 0; i < 50; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        oriel_x11_focus_window(x, cm);
        for (int i = 0; i < 50; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
        /* The server keeps ONE hardware colormap slot per screen
         * (single TrueColor visual): the LAST install wins.  The
         * WM installs the WM_COLORMAP_WINDOWS list first and the
         * window's own colormap LAST (spec order), so the focused
         * window's own colormap must be the one installed -- and
         * that ordering is exactly what is verified: had the WM
         * installed main before sub, cmap_sub would be on top. */
        Colormap *installed = NULL;
        int ninst = 0;
        installed = XListInstalledColormaps(cd, DefaultRootWindow(cd),
                                            &ninst);
        int have_main = 0;
        for (int i = 0; installed && i < ninst; i++) {
            if (installed[i] == cmap_main) have_main = 1;
        }
        if (installed) XFree(installed);
        if (!have_main || ninst < 1) {
            printf("xmapws: FAIL (colormap not installed: main=%d of "
                   "%d)\n", have_main, ninst);
            return 1;
        }
        XDestroyWindow(cd, cm);
        XFlush(cd);
        for (int i = 0; i < 50; i++) {
            oriel_loop_poll_once(loop);
            usleep(10000);
        }
    }

    printf("xmapws: PASS (map handler workspace respected)\n");
    return 0;
}
