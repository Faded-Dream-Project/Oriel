/* orion — a minimal tiling window manager built on Oriel.
 *
 * This is the "hello world" of Oriel: a fully working, keyboard-driven
 * tiling WM in one file.  Everything hard (X event translation, EWMH,
 * size hints, outputs, layouts, timers, IPC) is Oriel; what remains is
 * policy: which keys do what, which layout, gaps.
 *
 * Key bindings (all with Mod4/Super):
 *   Return      spawn xterm (or $ORIEL_TERM)
 *   Q           close focused window
 *   J / K       focus next / previous window
 *   H / L       grow / shrink the master area
 *   D           cycle layout
 *   F           toggle floating on the focused window
 *   1..9        switch workspace
 *   Shift+1..9  send window to workspace
 *   Shift+Q     quit orion
 *
 * Mouse (Mod4 held):
 *   Button1    drag to move (floats the window)
 *   Button3    drag to resize
 *
 * v0.2: real workspaces (windows leave the screen on switch, EWMH
 * _NET_CURRENT_DESKTOP stays in sync), floating windows are tiled
 * around, and mouse move/resize runs through Oriel's drag engine.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "oriel/oriel.h"

#ifndef ORIEL_WITHOUT_X11
#include <X11/Xlib.h>
#include <X11/keysym.h>
#endif

#ifndef ORIEL_WITHOUT_X11

#define MOD ORIEL_MOD_LOGO
#define NWORKSPACES 9

typedef struct orion {
    oriel_x11     *x;
    oriel_session *s;
    oriel_config  *cfg;
    oriel_layout_params params;
    bool           running;
    oriel_x11_tray *tray;
    oriel_x11_clip *clip;        /* clipboard manager (lazy, like tray) */
    oriel_notify_center *notify; /* notification center                 */
    int            nnotify;      /* NOTIFY_ADD events seen (E2E proof)  */
    Window         dnd_zone;     /* DE-owned XDND drop target           */
} orion;

/* ---- layout application ---------------------------------------------------- */

static void orion_arrange(orion *o)
{
    /* Tile every window of the visible workspace of each output. */
    for (oriel_output *out = oriel_session_first_output(o->s); out;
         out = oriel_session_next_output(o->s, out)) {
        const oriel_output_info *oi = oriel_output_get_info(out);

        oriel_layout_surf surfs[64];
        oriel_tile tiles[64];
        size_t n = 0;
        for (oriel_surface *sf = oriel_session_first_surface(o->s); sf;
             sf = oriel_session_next_surface(o->s, sf)) {
            if (n >= ORIEL_ARRAY_LEN(surfs)) break;
            const oriel_surface_info *si = oriel_surface_get_info(sf);
            if (si->hidden || si->role == ORIEL_ROLE_DOCK ||
                si->role == ORIEL_ROLE_OR)
                continue;   /* docks float above the tiling area;
                             * §6.1: OR menus/tooltips never tile */
            if (si->fullscreen || si->maximized)
                continue;   /* §4 grants: the library filled the
                             * output and owns the geometry; tiling
                             * again would clobber the grant (and the
                             * saved pre-fill geometry it must restore) */
            surfs[n].id = oriel_surface_get_id(sf);
            surfs[n].cur.x = si->x;
            surfs[n].cur.y = si->y;
            surfs[n].cur.w = si->w;
            surfs[n].cur.h = si->h;
            surfs[n].floating = false;
            /* Size hints from the surface info. */
            surfs[n].hint.has_min = si->min_w > 0 || si->min_h > 0;
            surfs[n].hint.min_w = si->min_w;
            surfs[n].hint.min_h = si->min_h;
            surfs[n].hint.has_max = si->max_w > 0 || si->max_h > 0;
            surfs[n].hint.max_w = si->max_w;
            surfs[n].hint.max_h = si->max_h;
            surfs[n].hint.has_inc = si->inc_w > 1 || si->inc_h > 1;
            surfs[n].hint.inc_w = si->inc_w;
            surfs[n].hint.inc_h = si->inc_h;
            n++;
        }
        if (!n) continue;

        oriel_rect area = { .x = oi->x, .y = oi->y,
                           .w = oi->width, .h = oi->height };
        size_t placed = oriel_layout_arrange(surfs, n, &o->params, area, tiles);
        for (size_t i = 0; i < placed; i++) {
            oriel_surface *sf = oriel_session_find_surface(o->s, surfs[i].id);
            if (sf && tiles[i].tiled)
                oriel_surface_set_geometry(o->s, sf,
                                           tiles[i].rect.x, tiles[i].rect.y,
                                           tiles[i].rect.w, tiles[i].rect.h);
        }
    }
    oriel_session_commit(o->s);
}

/* ---- actions ---------------------------------------------------------------- */

static void orion_spawn(orion *o, const char *cmd)
{
    ORIEL_UNUSED(o);
    if (fork() == 0) {
        setsid();
        /* Inherit DISPLAY so children land on the right server. */
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(1);
    }
}

/* The focused surface: the session's focus order keeps it last. */
static oriel_surface *orion_focused(orion *o)
{
    oriel_surface *cur = NULL;
    for (oriel_surface *sf = oriel_session_first_surface(o->s); sf;
         sf = oriel_session_next_surface(o->s, sf))
        cur = sf;
    return cur;
}

/* Focus cycling restricted to the output the pointer is on (v0.2.1):
 * multi-head friendly — J/K never pull focus to another monitor. */
static void orion_focus_cycle_at(orion *o, int dir)
{
    int px, py;
    oriel_x11_get_pointer(o->x, &px, &py);
    oriel_surface *nxt = oriel_session_focus_cycle_at(o->s, px, py, dir);
    if (nxt)
        oriel_x11_focus_window(o->x,
                               (unsigned long)oriel_surface_get_id(nxt));
}

static void orion_quit(orion *o)
{
    o->running = false;
    oriel_session_stop(o->s);
}

/* ---- heartbeat (diagnostics) ---------------------------------------------------- */

static void orion_beat(void *ud)
{
    int *beat = ud;
    (*beat)++;
    oriel_debug("orion: heartbeat %d", *beat);
}

/* ---- event handling ----------------------------------------------------------- */

static bool orion_on_event(oriel_session *s, const oriel_event *ev, void *ud)
{
    orion *o = ud;
    ORIEL_UNUSED(s);
    switch (ev->type) {
    case ORIEL_EV_WM_REPLACED: {
        /* ICCCM 4.3 --replace takeover: another WM now owns the
         * root.  Exit cleanly so the new WM can adopt our clients
         * (the backend already released the redirect). */
        oriel_info("orion: replaced by another WM; exiting");
        oriel_session_stop(s);
        break;
    }
    case ORIEL_EV_SURFACE_MAP: {
        /* A window appeared: arrange and focus it.  §6.1: a mapping
         * override-redirect menu is chrome -- never focused (it would
         * steal the window the user was in) and never tiled. */
        oriel_surface *sf =
            oriel_session_find_surface(o->s, ev->surface);
        const oriel_surface_info *si =
            sf ? oriel_surface_get_info(sf) : NULL;
        if (si && si->role == ORIEL_ROLE_OR)
            break;
        orion_arrange(o);
        oriel_x11_focus_window(o->x, (unsigned long)ev->surface);
        break;
    }
    case ORIEL_EV_SURFACE_DESTROY:
    case ORIEL_EV_SURFACE_UNMAP:
        orion_arrange(o);
        break;
    case ORIEL_EV_SURFACE_REQUEST: {
        /* §4: the WM says yes or no.  Orion grants what a tiling WM
         * can, refuses what would break its own policy, and the
         * backend answers the wire either way. */
        oriel_surface *sf =
            oriel_session_find_surface(o->s, ev->surface);
        const oriel_request *rq = &ev->u.request;
        if (!sf)
            break;   /* request for an unmanaged window: refused */
        switch (rq->kind) {
        case ORIEL_REQUEST_GEOMETRY:
            oriel_surface_set_geometry(o->s, sf,
                                       rq->x, rq->y, rq->w, rq->h);
            break;
        case ORIEL_REQUEST_MINIMIZE:
            oriel_surface_set_minimized(sf, true);
            break;
        case ORIEL_REQUEST_ACTIVATE:
            /* Activating a MINIMIZED window must restore it first:
             * focus alone is a no-op on a hidden surface (found
             * testing against a real xterm: _NET_ACTIVE_WINDOW after
             * WM_CHANGE_STATE(IconicState) left the client iconified
             * forever). */
            oriel_surface_set_minimized(sf, false);
            oriel_session_focus_surface(o->s, sf);
            break;
        case ORIEL_REQUEST_CLOSE:
            oriel_surface_close(o->s, sf);
            break;
        case ORIEL_REQUEST_FULLSCREEN:
            oriel_surface_set_fullscreen(sf, NULL, rq->action);
            orion_arrange(o);
            break;
        case ORIEL_REQUEST_MAXIMIZE:
            oriel_surface_set_maximized(sf, rq->action);
            orion_arrange(o);
            break;
        case ORIEL_REQUEST_MOVE:
            oriel_surface_begin_move(sf, rq->serial);
            break;
        case ORIEL_REQUEST_RESIZE:
            oriel_surface_begin_resize(sf, rq->serial, rq->edges);
            break;
        case ORIEL_REQUEST_STICKY:
        case ORIEL_REQUEST_ABOVE:
        case ORIEL_REQUEST_BELOW:
        case ORIEL_REQUEST_ATTENTION:
            oriel_surface_set_attention(sf, ORIEL_REQUEST_ON);
            break;   /* urgency is cheap; stacking stays ours */
        case ORIEL_REQUEST_MOVE_TO_WORKSPACE: {
            oriel_workspace *ws = oriel_session_workspace(o->s, rq->ws);
            if (ws)
                oriel_surface_set_workspace(sf, ws);
            break;
        }
        case ORIEL_REQUEST_SWITCH_WORKSPACE: {
            oriel_workspace *ws = oriel_session_workspace(o->s, rq->ws);
            oriel_output *prim = oriel_session_primary_output(o->s);
            if (ws && prim)
                oriel_output_show_workspace(prim, ws);
            break;
        }
        }
        orion_arrange(o);
        break;
    }
    case ORIEL_EV_SURFACE_GEOM:
        /* Observed geometry changes (Wayland self-resize): re-tile. */
        orion_arrange(o);
        break;
    case ORIEL_EV_POINTER_BUTTON: {
        /* Mod4 + click: interactive move / resize via the drag engine. */
        if (!ev->u.pointer.down)
            break;
        if (ev->u.pointer.mods == MOD &&
            (ev->u.pointer.button == ORIEL_BTN_LEFT ||
             ev->u.pointer.button == ORIEL_BTN_RIGHT)) {
            oriel_x11_begin_drag(o->x, ev->surface,
                                 ev->u.pointer.button == ORIEL_BTN_RIGHT,
                                 ev->u.pointer.x, ev->u.pointer.y);
            return true;   /* consumed: the drag owns the pointer */
        }
        /* Click-to-focus: any unmodified click on a client focuses it
         * (the async grab still delivers the click to the client). */
        if (ev->u.pointer.mods == 0 && ev->u.pointer.button == ORIEL_BTN_LEFT) {
            oriel_surface *sf = oriel_session_find_surface(o->s, ev->surface);
            if (sf) {
                oriel_session_focus_surface(o->s, sf);
                oriel_x11_focus_window(o->x, ev->surface);
            }
        }
        break;
    }
    case ORIEL_EV_KEY: {
        uint32_t mods = ev->u.key.mods & ~(ORIEL_MOD_SHIFT);
        uint32_t ks = ev->u.key.keysym;
        if (!ev->u.key.down)
            break;
        if (mods == MOD) {
            switch (ks) {
            case XK_Return:
                orion_spawn(o, getenv("ORIEL_TERM") ? getenv("ORIEL_TERM") : "xterm");
                break;
            case XK_q:
                if (ev->u.key.mods & ORIEL_MOD_SHIFT)
                    orion_quit(o);
                break;
            case XK_j: orion_focus_cycle_at(o, +1); break;
            case XK_k: orion_focus_cycle_at(o, -1); break;
            case XK_h:
                oriel_layout_set_mfact(&o->params, o->params.mfact - 0.05f);
                orion_arrange(o);
                break;
            case XK_l:
                oriel_layout_set_mfact(&o->params, o->params.mfact + 0.05f);
                orion_arrange(o);
                break;
            case XK_d:
                oriel_layout_cycle_kind(&o->params);
                orion_arrange(o);
                break;
            case XK_f: {
                /* Toggle floating on the focused window. */
                oriel_surface *sf = orion_focused(o);
                if (sf) {
                    oriel_surface_info *si = (oriel_surface_info *)
                        oriel_surface_get_info(sf);
                    si->floating = !si->floating;
                    orion_arrange(o);
                }
                break;
            }
            default:
                if (ks >= XK_1 && ks <= XK_9) {
                    int ws = (int)(ks - XK_1);
                    oriel_workspace *wso = oriel_session_workspace(o->s, ws);
                    if (ev->u.key.mods & ORIEL_MOD_SHIFT) {
                        oriel_surface *sf = orion_focused(o);
                        if (sf && wso)
                            oriel_surface_set_workspace(sf, wso);
                    } else if (wso) {
                        /* §6: at most one output shows a workspace --
                         * switch the primary output's view. */
                        oriel_output *prim =
                            oriel_session_primary_output(o->s);
                        if (prim)
                            oriel_output_show_workspace(prim, wso);
                    }
                    orion_arrange(o);
                }
                break;
            }
        }
        break;
    }
    case ORIEL_EV_NOTIFY_ADD:
        /* Count for the E2E proof; a real DE would draw a toast here. */
        o->nnotify++;
        break;
    case ORIEL_EV_DND_ENTER:
    case ORIEL_EV_DND_POSITION:
        /* Policy: orion accepts every drop with Copy.  A real DE would
         * consult the offered types and the surface under the pointer. */
        oriel_x11_dnd_reply(o->x, true, ORIEL_DND_ACTION_COPY);
        break;
    case ORIEL_EV_DND_DROP:
        /* Fetch as text/uri-list; the data arrives as DND_DATA and we
         * immediately confirm (oriel_x11_dnd_request() already sends
         * XdndFinished when the bytes land). */
        oriel_x11_dnd_request(o->x, "text/uri-list");
        break;
    default:
        break;
    }
    return false;
}

/* ---- IPC ----------------------------------------------------------------------- */

static int orion_ipc(const char *req, oriel_buffer *resp, void *ud)
{
    orion *o = ud;
    if (strcmp(req, "ping") == 0) {
        oriel_buffer_puts(resp, "pong orion\n");
        return 0;
    }
    if (strcmp(req, "tray") == 0) {
        /* Lazily create the system tray on first query, then report. */
        if (!o->tray) {
            o->tray = oriel_x11_tray_new(o->x, o->s);
            if (o->tray)
                oriel_x11_attach_tray(o->x, o->tray);
        }
        if (!o->tray) {
            oriel_buffer_puts(resp, "err no-tray\n");
            return 1;
        }
        oriel_buffer_printf(resp, "%zu icons, host 0x%lx\n",
                            oriel_x11_tray_count(o->tray),
                            oriel_x11_tray_host(o->tray));
        return 0;
    }
    if (strcmp(req, "windows") == 0) {
        oriel_buffer_printf(resp, "%zu\n", oriel_session_surface_count(o->s));
        return 0;
    }
    if (oriel_starts_with(req, "notify ")) {
        /* Notifications: the IPC vocabulary ships with the library
         * (oriel_notify_ipc); the center is created lazily here. */
        if (!o->notify)
            o->notify = oriel_notify_new(o->s);
        return oriel_notify_ipc(req, resp, o->notify);
    }
    if (strcmp(req, "notify-count") == 0) {
        oriel_buffer_printf(resp, "%zu active, %d seen\n",
                            o->notify ? oriel_notify_count(o->notify) : 0,
                            o->nnotify);
        return 0;
    }
    if (strcmp(req, "clip") == 0) {
        /* Clipboard manager, lazily created like the tray. */
        if (!o->clip) {
            o->clip = oriel_x11_clip_new(o->x, o->s);
            if (o->clip)
                oriel_x11_attach_clip(o->x, o->clip);
        }
        if (!o->clip) {
            oriel_buffer_puts(resp, "err no-clip\n");
            return 1;
        }
        oriel_buffer_printf(resp, "%s, %zu target(s)\n",
                            oriel_x11_clip_is_owning(o->clip) ? "owning" : "idle",
                            oriel_x11_clip_count(o->clip));
        return 0;
    }
    if (strcmp(req, "dnd") == 0) {
        /* Create a DE-owned drop zone (the desktop-icon pattern: a
         * WM may only receive XDND on windows IT created — XSendEvent
         * delivers to the creator, so client windows get their own
         * messages).  An override-redirect strip at the screen bottom
         * accepts drops; orion answers Position with Copy and fetches
         * the data on Drop. */
        if (!o->dnd_zone) {
            Display *dpy = oriel_x11_display(o->x);
            int scr = DefaultScreen(dpy);
            Window root = RootWindow(dpy, scr);
            int w = DisplayWidth(dpy, scr);
            int h = DisplayHeight(dpy, scr);
            XSetWindowAttributes attrs = {
                .override_redirect = True,
                .event_mask = ExposureMask,
                .background_pixel = BlackPixel(dpy, scr),
            };
            o->dnd_zone = XCreateWindow(dpy, root, 0, h - 64, (unsigned)w,
                                        64, 0, CopyFromParent, InputOutput,
                                        CopyFromParent,
                                        CWOverrideRedirect | CWEventMask |
                                        CWBackPixel, &attrs);
            XMapRaised(dpy, o->dnd_zone);
            oriel_x11_dnd_target_enable(o->x, (XID)o->dnd_zone);
            XFlush(dpy);
            oriel_info("orion: dnd drop zone 0x%lx armed", o->dnd_zone);
        }
        oriel_buffer_printf(resp, "drop-zone 0x%lx\n",
                            (unsigned long)o->dnd_zone);
        return 0;
    }
    if (strcmp(req, "shot") == 0) {
        /* Screen capture through the library API (v0.5): grab the
         * root, write a PPM next to the socket, report the size. */
        oriel_pixel_buffer *pb = oriel_x11_capture_screen(o->x);
        if (!pb) {
            oriel_buffer_puts(resp, "err capture-failed\n");
            return 1;
        }
        char path[256];
        snprintf(path, sizeof(path), "%s/orion-shot.ppm",
                 getenv("XDG_RUNTIME_DIR")
                     ? getenv("XDG_RUNTIME_DIR") : "/tmp");
        FILE *f = fopen(path, "wb");
        if (!f) {
            oriel_pixbuf_destroy(pb);
            oriel_buffer_puts(resp, "err open-failed\n");
            return 1;
        }
        fprintf(f, "P6\n%d %d\n255\n", pb->width, pb->height);
        for (int y = 0; y < pb->height; y++) {
            uint8_t *row = pb->pixels + (size_t)y * pb->stride;
            for (int x = 0; x < pb->width; x++)
                fwrite(row + x * 4, 1, 3, f);   /* [R,G,B,X] -> RGB */
        }
        fclose(f);
        oriel_pixbuf_destroy(pb);
        oriel_buffer_printf(resp, "shot %s\n", path);
        return 0;
    }
    if (oriel_starts_with(req, "temp ")) {
        /* temp <kelvin>: warm/cool every output via the gamma API. */
        int k = atoi(req + 5);
        if (k < 1000 || k > 10000)
            return 1;
        uint16_t r[256], g[256], b[256];
        oriel_gamma_temperature(r, g, b, 256, k, 1.0f);
        int done = 0;
        for (oriel_output *out = oriel_session_first_output(o->s); out;
             out = oriel_session_next_output(o->s, out))
            if (oriel_x11_output_set_gamma(o->x,
                    oriel_output_get_info(out)->id, r, g, b, 256))
                done++;
        oriel_buffer_printf(resp, "temp %d on %d output(s)\n", k, done);
        return 0;
    }
    if (strcmp(req, "icc") == 0) {
        /* ICC roundtrip through the library: write a marker blob,
         * read it back, report the size. */
        static const uint8_t blob[16] = "oriel-icc-e2e!!";
        if (!oriel_x11_icc_set(o->x, blob, sizeof(blob)))
            return 1;
        uint8_t back[64];
        size_t n = oriel_x11_icc_get(o->x, back, sizeof(back));
        oriel_buffer_printf(resp, "icc %zu bytes%s\n", n,
                            n == sizeof(blob) &&
                            memcmp(back, blob, sizeof(blob)) == 0
                                ? " ok" : " mismatch");
        return 0;
    }
    if (oriel_starts_with(req, "send ")) {
        /* send <ws>: move the focused window to workspace <ws>. */
        int ws = atoi(req + 5);
        oriel_surface *sf = orion_focused(o);
        if (!sf) return 1;
        oriel_workspace *wso = oriel_session_workspace(o->s, ws);
        if (wso)
            oriel_surface_set_workspace(sf, wso);
        orion_arrange(o);
        oriel_buffer_printf(resp, "sent %d\n",
                             oriel_workspace_index(oriel_surface_workspace(sf)));
        return 0;
    }
    if (oriel_starts_with(req, "ws ")) {
        /* ws <n>: switch the visible workspace (per-output). */
        int ws = atoi(req + 3);
        oriel_workspace *wso = oriel_session_workspace(o->s, ws);
        for (oriel_output *out = oriel_session_first_output(o->s); out;
             out = oriel_session_next_output(o->s, out)) {
            if (!wso) break;
            /* §6 invariant: showing on a later output steals from an
             * earlier one -- the LAST output would win the old way.
             * Show on the primary only. */
            if (out == oriel_session_primary_output(o->s))
                oriel_output_show_workspace(out, wso);
        }
        orion_arrange(o);
        oriel_buffer_printf(resp, "ws %d\n", ws);
        return 0;
    }
    if (strcmp(req, "visible") == 0) {
        /* How many managed windows are on the current visible workspace. */
        oriel_output *prim = oriel_session_primary_output(o->s);
        oriel_workspace *vis =
            prim ? oriel_output_visible_workspace(prim) : NULL;
        size_t n = 0;
        for (oriel_surface *sf = oriel_session_first_surface(o->s); sf;
             sf = oriel_session_next_surface(o->s, sf))
            if (oriel_surface_workspace(sf) == vis &&
                !oriel_surface_get_info(sf)->hidden)
                n++;
        oriel_buffer_printf(resp, "%zu\n", n);
        return 0;
    }
    if (oriel_starts_with(req, "layout ")) {
        const char *name = req + 7;
        for (int k = 0; k < ORIEL_LAYOUT_COUNT; k++) {
            if (oriel_strcasecmp_ascii(oriel_layout_name((oriel_layout_kind)k),
                                        name) == 0) {
                o->params.kind = (oriel_layout_kind)k;
                orion_arrange(o);
                oriel_buffer_printf(resp, "layout %s\n", name);
                return 0;
            }
        }
        return 1;
    }
    return 1;
}

/* ---- main ------------------------------------------------------------------------ */

int main(int argc, char **argv)
{
    const char *display = NULL;
    bool replace = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0 && i + 1 < argc)
            display = argv[++i];
        else if (strcmp(argv[i], "--replace") == 0)
            replace = true;
    }

    oriel_init();
    /* Log level: ORIEL_LOG_LEVEL env if set, else INFO. */
    if (!getenv("ORIEL_LOG_LEVEL"))
        oriel_log_set_level(ORIEL_LOG_INFO);

    orion o = { 0 };
    o.params.kind = ORIEL_LAYOUT_MASTER_STACK;
    o.params.mfact = 0.55f;
    o.params.nmaster = 1;
    o.params.gaps = 4;
    o.params.inner = 4;

    o.x = oriel_x11_open(display);
    if (!o.x) {
        fprintf(stderr, "orion: cannot open display (is X running?)\n");
        return 1;
    }
    if (!oriel_x11_redirect_root(o.x)) {
        /* --replace (ICCCM 4.3): take WM_S<screen> from the running
         * WM; it sees SelectionClear, releases the root redirect, and
         * we take over its clients. */
        if (!replace || !oriel_x11_replace_wm(o.x)) {
            fprintf(stderr, "orion: another window manager is running "
                    "(--replace to take over)\n");
            oriel_x11_close(o.x);
            return 1;
        }
    }
    /* Announce ourselves: WM_S<screen> ownership + the MANAGER
     * broadcast, so pagers/trays/replacing WMs can find us. */
    if (!oriel_x11_take_wm_selection(o.x))
        oriel_warn("orion: could not take the manager selection");
    o.s = oriel_session_new(ORIEL_BACKEND_X11);
    oriel_x11_attach(o.x, o.s);
    oriel_x11_set_wm_name(o.x, "orion");
    oriel_session_set_workspace_count(o.s, NWORKSPACES);

    /* Keys. */
    struct { uint32_t mods; uint32_t sym; } keys[] = {
        { MOD, XK_Return }, { MOD, XK_q }, { MOD, XK_j }, { MOD, XK_k },
        { MOD, XK_h }, { MOD, XK_l }, { MOD, XK_d }, { MOD, XK_1 },
        { MOD, XK_2 }, { MOD, XK_3 }, { MOD, XK_4 }, { MOD, XK_5 },
        { MOD, XK_6 }, { MOD, XK_7 }, { MOD, XK_8 }, { MOD, XK_9 },
    };
    for (size_t i = 0; i < ORIEL_ARRAY_LEN(keys); i++)
        oriel_x11_grab_key(o.x, keys[i].mods, keys[i].sym);
    /* Mod4+click anywhere = move/resize. */
    oriel_x11_grab_button(o.x, ORIEL_BTN_LEFT,  MOD);
    oriel_x11_grab_button(o.x, ORIEL_BTN_RIGHT, MOD);

    /* IPC socket. */
    oriel_ipc_server *ipc = oriel_ipc_new(NULL, "orion");
    if (ipc) {
        oriel_ipc_set_handler(ipc, orion_ipc, &o);
        oriel_ipc_attach(ipc, oriel_session_loop(o.s));
        oriel_info("orion: ipc on %s", oriel_ipc_path(ipc));
    }

    oriel_session_add_listener(o.s, orion_on_event, &o);

    /* Heartbeat: proves the loop runs and events are pumped. */
    static int beat = 0;
    oriel_loop_add_interval(oriel_session_loop(o.s), 700, 700, orion_beat, &beat);

    oriel_info("orion: managing %zu window(s) on %zu output(s)",
               oriel_session_surface_count(o.s),
               oriel_session_output_count(o.s));
    oriel_x11_set_desktop_props(o.x, NWORKSPACES, 0);
    orion_arrange(&o);

    oriel_session_run(o.s);

    oriel_notify_destroy(o.notify);
    if (o.clip)
        oriel_x11_clip_destroy(o.clip);
    oriel_ipc_destroy(ipc);
    oriel_session_destroy(o.s);
    oriel_x11_close(o.x);
    oriel_fini();
    return 0;
}

#else

int main(void)
{
    fprintf(stderr, "orion: built without the X11 backend\n");
    return 1;
}

#endif
