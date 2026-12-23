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
#include <stdio.h>
#include <unistd.h>

#include "wm/session_priv.h"   /* oriel_surface.visible (in-tree test) */

static bool map_seen = false;

static bool on_event(oriel_session *s, const oriel_event *ev, void *ud)
{
    (void)ud;
    if (ev->type == ORIEL_EV_SURFACE_MAP) {
        map_seen = true;
        oriel_surface *sf = oriel_session_find_surface(s, ev->surface);
        if (sf)
            oriel_surface_send_to_workspace(s, sf, 2);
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
    oriel_session_add_handler(s, on_event, NULL);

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

    printf("xmapws: PASS (map handler workspace respected)\n");
    return 0;
}
