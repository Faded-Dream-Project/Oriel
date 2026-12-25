#define _GNU_SOURCE
/* Roadmap Phase 0: 'don't overwrite the workspace a map handler chose'.
 *
 * Mini-WM: on ORIEL_EV_SURFACE_MAP the handler sends the window to
 * workspace 2.  The X11 MapRequest path used to reset ws_idx to the
 * visible workspace AFTER managing (after the map event), clobbering
 * the handler's choice.  Runs under Xvfb (e2e_x11.sh).
 */
#include "oriel/oriel.h"

#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>   /* XWMHints, XStoreName */
#include <stdio.h>
#include <unistd.h>

#include "wm/session_priv.h"   /* oriel_surface.visible (in-tree test) */

static bool map_seen = false;
static int geom_intercept = 0;   /* armed: next GEOM -> fixed policy */
static int minimize_grant = 0;   /* §4: armed -> grant MINIMIZE */
static int maps_seen = 0;
static bool title_seen = false;
static bool urgent_seen = false;
static int focus_in_seen = 0;

static bool on_event(oriel_session *s, const oriel_event *ev, void *ud)
{
    (void)ud;
    switch (ev->type) {
    case ORIEL_EV_SURFACE_MAP:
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
    }

    printf("xmapws: PASS (map handler workspace respected)\n");
    return 0;
}
