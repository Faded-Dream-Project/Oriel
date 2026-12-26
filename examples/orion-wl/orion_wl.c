/* orion-wl — a small tiling Wayland compositor built on Oriel v0.4.
 *
 * The same policy as orion (X11): nine workspaces, Master-Stack first,
 * focus cycling, window close.  This is example code, deliberately
 * small: the library is supposed to make "a few hundred lines" real.
 *
 * Run:  orion-wl                       (headless socket oriel-wl-<pid>)
 *       orion-wl -n                    (nested under $WAYLAND_DISPLAY)
 *       WAYLAND_DISPLAY=oriel-wl-... some-client
 */
#include "oriel/compositor.h"
#include "oriel/session.h"
#include "oriel/event.h"
#include "oriel/layout.h"
#include "oriel/log.h"
#include "oriel/util.h"
#include "oriel/loop.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static oriel_comp *g_comp;

/* Alt-key bindings (ORIEL_MOD_ALT = Mod1), matching orion's spirit. */
enum {
    A_ENTER  = 0xff0d,   /* Return: cycle focus */
    A_Q      = 0x0071,   /* q: close window    */
    A_T      = 0x0074,   /* t: cycle layout    */
};

static void stop_cb(int signo, void *ud)
{
    ORIEL_UNUSED(signo);
    oriel_session *s = ud;
    oriel_session_stop(s);
}

/* Frame tick: compose + deliver frame callbacks.  Headless has no
 * vblank, so a ~60Hz interval drives presentation (nested mode uses
 * the host frame callback instead). */
static void frame_tick(void *ud)
{
    oriel_comp_frame((oriel_comp *)ud);
}

static void on_request(oriel_session *s, const oriel_event *ev)
{
    /* §4: the WM says yes or no.  This tiny compositor grants what
     * the library can do for it -- state changes, activate, close,
     * geometry, workspaces -- and REFUSES interactive move/resize
     * (it has no drag engine; a refusal is a valid §4 answer and the
     * client learns it from the next configure: the state never
     * appears). */
    oriel_surface *sf = oriel_session_find_surface(s, ev->surface);
    const oriel_request *rq = &ev->u.request;
    if (!sf)
        return;
    switch (rq->kind) {
    case ORIEL_REQUEST_GEOMETRY:
        oriel_surface_set_geometry(s, sf, rq->x, rq->y, rq->w, rq->h);
        break;
    case ORIEL_REQUEST_MINIMIZE:
        oriel_surface_set_minimized(sf, true);
        oriel_info("orion-wl: granted minimize (surface %u)",
                   (unsigned)oriel_surface_get_id(sf));
        break;
    case ORIEL_REQUEST_ACTIVATE:
        if (oriel_surface_get_info(sf) &&
            oriel_surface_get_info(sf)->hidden)
            oriel_surface_set_minimized(sf, false);
        oriel_session_focus_surface(s, sf);
        break;
    case ORIEL_REQUEST_CLOSE:
        oriel_surface_close(s, sf);
        break;
    case ORIEL_REQUEST_FULLSCREEN:
        oriel_surface_set_fullscreen(sf, NULL, rq->action);
        break;
    case ORIEL_REQUEST_MAXIMIZE:
        oriel_surface_set_maximized(sf, rq->action);
        break;
    case ORIEL_REQUEST_ATTENTION:
        oriel_surface_set_attention(sf, rq->action);
        break;
    case ORIEL_REQUEST_MOVE_TO_WORKSPACE: {
        oriel_workspace *ws = oriel_session_workspace(s, rq->ws);
        if (ws)
            oriel_surface_set_workspace(sf, ws);
        break;
    }
    case ORIEL_REQUEST_SWITCH_WORKSPACE: {
        oriel_workspace *ws = oriel_session_workspace(s, rq->ws);
        oriel_output *prim = oriel_session_primary_output(s);
        if (ws && prim)
            oriel_output_show_workspace(prim, ws);
        break;
    }
    case ORIEL_REQUEST_MOVE:
    case ORIEL_REQUEST_RESIZE:
    case ORIEL_REQUEST_STICKY:
    case ORIEL_REQUEST_ABOVE:
    case ORIEL_REQUEST_BELOW:
        oriel_info("orion-wl: refusing %s (no %s engine here)",
                   rq->kind == ORIEL_REQUEST_MOVE ? "move" :
                   rq->kind == ORIEL_REQUEST_RESIZE ? "resize" : "stacking",
                   rq->kind == ORIEL_REQUEST_MOVE ||
                   rq->kind == ORIEL_REQUEST_RESIZE ? "drag" : "stacking");
        break;
    }
}

static bool on_event(oriel_session *s, const oriel_event *ev, void *ud)
{
    ORIEL_UNUSED(ud);
    if (ev->type == ORIEL_EV_SURFACE_REQUEST) {
        on_request(s, ev);
        return false;
    }
    if (ev->type == ORIEL_EV_SESSION_REQUEST) {
        /* session-scoped (SWITCH_WORKSPACE): no surface to hang on */
        const oriel_request *rq = &ev->u.request;
        if (rq->kind == ORIEL_REQUEST_SWITCH_WORKSPACE) {
            oriel_workspace *ws = oriel_session_workspace(s, rq->ws);
            oriel_output *prim = oriel_session_primary_output(s);
            if (ws && prim)
                oriel_output_show_workspace(prim, ws);
        }
        return false;
    }
    if (ev->type != ORIEL_EV_KEY || !ev->u.key.down)
        return false;
    if ((ev->u.key.mods & ORIEL_MOD_ALT) == 0)
        return false;

    switch (ev->u.key.keysym) {
    case A_ENTER: {
        oriel_surface *next = oriel_session_focus_cycle_at(
            s, 0, 0, +1);
        if (next)
            oriel_session_focus_surface(s, next);
        break;
    }
    case A_Q: {
        oriel_surface *sf = oriel_session_find_surface(s, ev->surface);
        if (sf)
            oriel_surface_close(s, sf);
        break;
    }
    case A_T: {
        oriel_ws_state ws = *oriel_workspace_state(
            oriel_session_workspace(s, 0));
        ws.layout = (ws.layout + 1) % ORIEL_LAYOUT_COUNT;
        break;
    }
    }
    return false;
}

int main(int argc, char **argv)
{
    bool nested = false;
    const char *socket = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-n") == 0) nested = true;
        else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc)
            socket = argv[++i];
        else if (strcmp(argv[i], "-h") == 0) {
            printf("usage: orion-wl [-n] [-s socket]\n");
            return 0;
        }
    }

    oriel_comp_config cfg = {0};
    cfg.mode = nested ? ORIEL_COMP_MODE_NESTED : ORIEL_COMP_MODE_HEADLESS;
    cfg.socket_name = socket;
    cfg.width = 1024;
    cfg.height = 640;

    oriel_comp *comp = oriel_comp_new(&cfg);
    if (!comp) {
        oriel_error("orion-wl: compositor startup failed");
        return 1;
    }
    g_comp = comp;
    oriel_session *s = oriel_comp_session(comp);
    oriel_loop *loop = oriel_comp_loop(comp);
    oriel_session_add_listener(s, on_event, comp);
    oriel_loop_watch_signal(loop, SIGINT, stop_cb, s);
    oriel_loop_watch_signal(loop, SIGTERM, stop_cb, s);
    /* Presentation tick (headless); nested mode's host frame callback
     * drives its own frames — the interval is only wired headless. */
    if (!nested)
        oriel_loop_add_interval(loop, 16, 16, frame_tick, comp);

    /* Master-Stack on all workspaces, like orion's default. */
    for (int i = 0; i < oriel_session_workspace_count(s); i++) {
        oriel_ws_state *st = (oriel_ws_state *)oriel_workspace_state(
            oriel_session_workspace(s, i));
        st->layout = ORIEL_LAYOUT_MASTER_STACK;
        st->mfact = 0.55f;
        st->nmaster = 1;
    }

    oriel_info("orion-wl: ready (socket %s, %s)",
               oriel_comp_socket(comp),
               nested ? "nested" : "headless");
    fflush(stdout);
    oriel_session_run(s);

    oriel_comp_destroy(comp);
    return 0;
}
