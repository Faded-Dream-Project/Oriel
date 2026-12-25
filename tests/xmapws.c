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
#include <X11/Xutil.h>   /* XWMHints, XStoreName */
#include <stdio.h>
#include <unistd.h>

#include "wm/session_priv.h"   /* oriel_surface.visible (in-tree test) */

static bool map_seen = false;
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
                oriel_surface_send_to_workspace(s, sf, 2);
        }
        break;
    case ORIEL_EV_SURFACE_TITLE:
        title_seen = true;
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
    if (oriel_surface_workspace(sf) != 2) {
        printf("xmapws: FAIL (workspace %d, handler chose 2)\n",
               oriel_surface_workspace(sf));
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

    printf("xmapws: PASS (map handler workspace respected)\n");
    return 0;
}
