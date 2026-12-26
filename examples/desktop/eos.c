/* Eos — the Oriel test DE (v0.6 roadmap).
 *
 * The executable proof of Oriel's reason to exist: a small but REAL
 * desktop environment whose every line is built on the installed
 * public API (`#include <oriel/oriel.h>` and friends) — the same
 * headers a DE author gets from `pkg-config oriel`.  If something is
 * awkward or missing here, that is a library bug, not an Eos bug; the
 * point of Eos is to surface exactly those.
 *
 * What Eos is:
 *   - a WM: workspaces, Master-Stack tiling with floating, focus
 *     cycling, mfact/layout keys, move/resize via the drag engine
 *   - a panel: top dock strip, software-rendered with the embedded
 *     5x7 font (no Xft): Eos wordmark, focused window title, clock,
 *     notification count, a live system-tray host
 *   - toasts: notification popups (the session notification center
 *     drives them; oriel-remote 'notify ...' pops them)
 *   - a launcher: Mod4+p opens a run dialog handled by the WM (spawn
 *     by name); Mod4+Return spawns a terminal
 *   - IPC: ping/info/notify/windows/tray commands (oriel-remote works
 *     against Eos out of the box)
 *   - a seat: VT/logind integration, degrading to NONE (nested)
 *
 * What Eos is NOT: a product.  No theming, no config file, no
 * animations — those belong to real DEs built on Oriel.  Eos proves
 * the plumbing; v1.0 keeps it as the living example.
 *
 * Usage: eos [-d DISPLAY]
 * Keys: Mod4+Return terminal | Mod4+p launcher-prompt | Mod4+j/k focus
 *       Mod4+h/l mfactor | Mod4+d layout | Mod4+f floating | Mod4+1..9 ws
 *       Mod4+Shift+Q quit | Mod4+click move/resize
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "oriel/oriel.h"

#ifndef ORIEL_WITHOUT_X11
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/keysym.h>

#define EOS_PANEL_H   26

/* Taskbar button grid: FIXED slots so a client (or a test) can find
 * its own button by its _NET_CLIENT_LIST index — a real taskbar is
 * laid out however it likes; a deterministic grid keeps the panel
 * clickable from the outside.  Mirrored in tests/xtestwin.c. */
#define EOS_TB_X0     56
#define EOS_TB_SLOT_W 110
#define EOS_TB_MAX    8
#define EOS_TOAST_W  260
#define EOS_TOAST_H   60
#define EOS_NWS        9
#define MOD            ORIEL_MOD_LOGO

typedef struct eos {
    oriel_x11            *x;
    oriel_session        *s;
    oriel_x11_tray       *tray;
    oriel_notify_center  *notify;
    oriel_ipc_server     *ipc;
    oriel_seat           *seat;

    /* Layout policy (the WM part). */
    oriel_layout_params params;

    /* Panel (the shell part). */
    Window              panel;
    oriel_pixel_buffer *panel_canvas;
    int                 panel_w;
    uint32_t            panel_bg, panel_fg, panel_accent;

    /* Tray placement inside the panel. */
    int                 tray_x;

    /* Taskbar: map-order model (MAP appends, DESTROY removes) — the
     * session list is focus-ordered and would reshuffle the buttons
     * under the pointer.  Same order as _NET_CLIENT_LIST. */
    oriel_surface      *tb[EOS_TB_MAX];
    int                 tb_n;

    /* Per-surface destroy watches (§2.2): one DE-owned listener per
     * window, subscribed to the surface's destroy signal on MAP, so
     * the panel refreshes the moment a window dies — not at the next
     * clock tick.  Grown with realloc; entries self-remove on fire. */
    struct eos_watch  **watches;
    int                 nwatch, watch_cap;

    /* Toast window + content (one at a time; the newest wins). */
    Window              toast;
    oriel_pixel_buffer *toast_canvas;
    char                toast_title[64];
    char                toast_body[128];
    int64_t             toast_deadline_ms;
    bool                toast_on;

    /* Launcher prompt state: Mod4+p starts it; the next KEY event is
     * the command; Return runs it, Escape cancels. */
    bool                prompting;
    char                prompt_cmd[256];
    size_t              prompt_len;
} eos;

/* Forward decls: the taskbar and panel call each other's refresh. */
static void eos_arrange(eos *e);
static void eos_panel_redraw(eos *e);

/* ---- taskbar ---------------------------------------------------------------- */

/* MAP order, removal on destroy: see the struct comment. */
static void eos_tb_add(eos *e, oriel_surface *sf)
{
    if (e->tb_n >= EOS_TB_MAX) return;
    for (int i = 0; i < e->tb_n; i++)
        if (e->tb[i] == sf) return;
    e->tb[e->tb_n++] = sf;
}

static void eos_tb_remove(eos *e, oriel_surface *sf)
{
    for (int i = 0; i < e->tb_n; i++) {
        if (e->tb[i] == sf) {
            /* MAP ORDER must survive a removal: shift, don't swap.
             * Swapping with the last entry reordered later slots under
             * the pointer -- a click hit the wrong window's button. */
            memmove(&e->tb[i], &e->tb[i + 1],
                    (size_t)(e->tb_n - i - 1) * sizeof(e->tb[0]));
            e->tb_n--;
            return;
        }
    }
}

/* A click on the panel: the slot under x restores (a minimized window
 * un-minimizes, focuses and re-tiles).
 * (eos_arrange/eos_panel_redraw are declared above.) */
static void eos_tb_click(eos *e, int x)
{
    int idx = (x - EOS_TB_X0) / EOS_TB_SLOT_W;
    if (x < EOS_TB_X0 || idx < 0 || idx >= e->tb_n) return;
    oriel_surface *sf = e->tb[idx];
    if (!sf || !oriel_surface_get_info(sf)) return;   /* tombstoned */
    const oriel_surface_info *si = oriel_surface_get_info(sf);
    if (si && si->hidden)
        oriel_surface_set_minimized(sf, false);   /* §4: restore */
    oriel_session_focus_surface(e->s, sf);
    oriel_x11_focus_window(e->x, oriel_surface_get_id(sf));
    eos_arrange(e);
    eos_panel_redraw(e);
}

/* ---- panel ------------------------------------------------------------------ */

static void eos_clock(char *buf, size_t cap)
{
    time_t t = time(NULL);
    struct tm tmv;
    localtime_r(&t, &tmv);
    strftime(buf, cap, "%H:%M", &tmv);
}

/* ---- surface destroy watches (API.md §2.2/§2.3) -------------------------------- */

static void eos_arrange(eos *e);

/* One heap watch per followed surface: the oriel_listener lives in the
 * watch itself, so the subscription is removable (and freeable) from
 * inside its own callback (§2.3).  The registry is a pointer array —
 * entries move freely; the watch objects never do. */
struct eos_watch {
    oriel_listener l;
    eos           *e;
    oriel_surface *sf;
};

static void eos_on_surface_destroyed(oriel_listener *l, void *data)
{
    oriel_surface *sf = data;
    struct eos_watch *w = oriel_list_entry(l, struct eos_watch, l);
    eos *e = w->e;

    oriel_signal_remove(oriel_surface_destroy_signal(sf), l);

    /* swap-remove the pointer (the watch itself is freed below) */
    for (int i = 0; i < e->nwatch; i++) {
        if (e->watches[i] == w) {
            e->watches[i] = e->watches[--e->nwatch];
            break;
        }
    }
    free(w);

    /* The surface is intact right here (§2.4) and dies right after:
     * refresh the panel now instead of waiting for the clock tick.
     * Skip during teardown, when the canvas is already gone. */
    if (e->panel_canvas)
        eos_panel_redraw(e);
}

static void eos_watch_surface(eos *e, oriel_surface *sf)
{
    if (!sf)
        return;
    for (int i = 0; i < e->nwatch; i++)
        if (e->watches[i]->sf == sf)
            return;   /* already watched */
    if (e->nwatch == e->watch_cap) {
        e->watch_cap = e->watch_cap ? e->watch_cap * 2 : 8;
        e->watches = realloc(e->watches,
                            (size_t)e->watch_cap * sizeof *e->watches);
    }
    struct eos_watch *w = calloc(1, sizeof *w);
    if (!w) return;   /* -fanalyzer: watch is optional bookkeeping */
    w->l.notify = eos_on_surface_destroyed;
    w->e = e;
    w->sf = sf;
    oriel_signal_add(oriel_surface_destroy_signal(sf), &w->l);
    e->watches[e->nwatch++] = w;
}

static void eos_panel_redraw(eos *e)
{
    oriel_clear(e->panel_canvas, e->panel_bg);

    /* Left: wordmark. */
    int x = 8;
    x = oriel_draw_text(e->panel_canvas, e->panel_fg, x,
                        (EOS_PANEL_H - oriel_text_height()) / 2, "Eos");

    /* Taskbar: one FIXED slot per managed window, in map order (the
     * same order as _NET_CLIENT_LIST).  Minimized windows keep their
     * slot — drawn dimmed with a leading dot — so the panel can
     * restore them (a real taskbar's core job).  The focused window's
     * slot is accented. */
    /* the focused surface = the LAST in the session list (focus
     * order) — same rule the old title strip used */
    oriel_surface *focused = NULL;
    for (oriel_surface *it = oriel_session_first_surface(e->s); it;
         it = oriel_session_next_surface(e->s, it))
        focused = it;
    for (int i = 0; i < e->tb_n; i++) {
        oriel_surface *sf = e->tb[i];
        const oriel_surface_info *si =
            sf ? oriel_surface_get_info(sf) : NULL;
        if (!si) continue;   /* gone or tombstoned */
        int bx = EOS_TB_X0 + i * EOS_TB_SLOT_W;
        if (bx + EOS_TB_SLOT_W > e->panel_w - 220)
            break;   /* tray + clock reserve; a real DE scrolls here */
        bool is_focused = sf == focused;
        bool mini = si->hidden;
        uint32_t col = is_focused ? e->panel_accent : e->panel_fg;
        char label[20];
        snprintf(label, sizeof(label), "%s%.10s",
                 mini ? "." : "", si->title[0] ? si->title : "?");
        oriel_draw_text(e->panel_canvas, col, bx + 4,
                        (EOS_PANEL_H - oriel_text_height()) / 2, label);
        oriel_draw_hline(e->panel_canvas, col, bx + 2, bx + EOS_TB_SLOT_W - 4,
                         EOS_PANEL_H - 2);
    }
    (void)x;

    /* Right: clock. */
    char clock[8];
    eos_clock(clock, sizeof(clock));
    oriel_draw_text(e->panel_canvas, e->panel_fg,
                    e->panel_w - oriel_text_width(clock) - 8,
                    (EOS_PANEL_H - oriel_text_height()) / 2, clock);

    /* Notification badge. */
    size_t nn = oriel_notify_count(e->notify);
    if (nn) {
        char badge[16];
        snprintf(badge, sizeof(badge), "N:%d", (int)(nn > 999 ? 999 : nn));
        oriel_draw_text(e->panel_canvas, e->panel_accent,
                        e->panel_w - oriel_text_width(clock) - 8 -
                        oriel_text_width(badge) - 10,
                        (EOS_PANEL_H - oriel_text_height()) / 2, badge);
    }

    /* Accent line under the panel. */
    oriel_draw_hline(e->panel_canvas, e->panel_accent, 0,
                     e->panel_w - 1, EOS_PANEL_H - 1);

    oriel_x11_draw_buffer(e->x, e->panel, NULL, e->panel_canvas, 0, 0);

    /* Tray host sits right of the clock. */
    if (e->tray)
        oriel_x11_tray_place(e->tray, 4,
                             (EOS_PANEL_H - 16) / 2,
                             EOS_PANEL_H - 8, EOS_PANEL_H - 8);
}

static void eos_panel_create(eos *e)
{
    Display *dpy = oriel_x11_display(e->x);
    oriel_output *o = oriel_session_primary_output(e->s);
    if (!o)
        return;
    const oriel_output_info *oi = oriel_output_get_info(o);
    e->panel_w = oi->width;

    e->panel = XCreateSimpleWindow(dpy, DefaultRootWindow(dpy),
                                   oi->x, oi->y, (unsigned)oi->width,
                                   EOS_PANEL_H, 0, 0, 0);
    /* ButtonPressMask: the panel is clickable (taskbar restore).  The
     * clicks arrive as ORIEL_EV_POINTER_BUTTON with our panel's xid —
     * eos and the WM part share the same X connection. */
    XSelectInput(dpy, e->panel,
                 ExposureMask | StructureNotifyMask | ButtonPressMask);

    /* EWMH dock: the WM part of Eos must keep the panel out of the
     * tiling area — Eos talks EWMH to itself, exactly like a real DE. */
    Atom t_dock = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_DOCK", False);
    Atom t_prop = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE", False);
    XChangeProperty(dpy, e->panel, t_prop, XA_ATOM, 32, PropModeReplace,
                    (unsigned char *)&t_dock, 1);
    Atom s_above = XInternAtom(dpy, "_NET_WM_STATE_ABOVE", False);
    Atom s_prop = XInternAtom(dpy, "_NET_WM_STATE", False);
    XChangeProperty(dpy, e->panel, s_prop, XA_ATOM, 32, PropModeReplace,
                    (unsigned char *)&s_above, 1);

    /* Strut: reserve the top strip so tiling starts below the panel. */
    Atom strut = XInternAtom(dpy, "_NET_WM_STRUT", False);
    Atom strutp = XInternAtom(dpy, "_NET_WM_STRUT_PARTIAL", False);
    long struts[12] = { 0, 0, EOS_PANEL_H, 0,   /* left/right/top/bottom */
                        0, 0, 0, 0, 0, 0, 0, 0 };
    XChangeProperty(dpy, e->panel, strut, XA_CARDINAL, 32, PropModeReplace,
                    (unsigned char *)struts, 4);
    XChangeProperty(dpy, e->panel, strutp, XA_CARDINAL, 32, PropModeReplace,
                    (unsigned char *)struts, 12);

    XMapRaised(dpy, e->panel);
    e->panel_canvas = oriel_pixbuf_new(oi->width, EOS_PANEL_H);
    e->panel_bg = oriel_rgb_hex(0x141420);
    e->panel_fg = oriel_rgb_hex(0xE0E0E8);
    e->panel_accent = oriel_rgb_hex(0x7C5CFF);
}

/* ---- toasts (notification popups) --------------------------------------------- */

static void eos_toast_show(eos *e, const char *title, const char *body,
                           uint32_t ms)
{
    Display *dpy = oriel_x11_display(e->x);
    oriel_output *o = oriel_session_primary_output(e->s);
    if (!o)
        return;
    const oriel_output_info *oi = oriel_output_get_info(o);

    if (!e->toast) {
        e->toast = XCreateSimpleWindow(dpy, DefaultRootWindow(dpy),
                                       oi->x + oi->width - EOS_TOAST_W - 12,
                                       oi->y + EOS_PANEL_H + 12,
                                       EOS_TOAST_W, EOS_TOAST_H, 0, 0, 0);
        XSelectInput(dpy, e->toast, ExposureMask);
        /* An override-redirect popup: no WM decoration, no focus. */
        XSetWindowAttributes attrs = { .override_redirect = True };
        XChangeWindowAttributes(dpy, e->toast, CWOverrideRedirect, &attrs);
        e->toast_canvas = oriel_pixbuf_new(EOS_TOAST_W, EOS_TOAST_H);
    }
    snprintf(e->toast_title, sizeof(e->toast_title), "%s", title);
    snprintf(e->toast_body, sizeof(e->toast_body), "%s", body);
    /* Notification semantics: -1 = DE default, 0 = sticky; Eos shows
     * defaults 4 s and stickies until the center removes them. */
    e->toast_deadline_ms = oriel_now_ms() +
                           ((ms > 0) ? ms : (ms == 0 ? 86400000 : 4000));
    e->toast_on = true;

    oriel_clear(e->toast_canvas, oriel_rgb_hex(0x202030E8));
    oriel_fill_rect(e->toast_canvas, e->panel_accent, 0, 0, 3,
                    EOS_TOAST_H);
    oriel_draw_text(e->toast_canvas, oriel_rgb_hex(0xFFFFFF), 12, 8,
                    e->toast_title);
    oriel_draw_text(e->toast_canvas, oriel_rgb_hex(0xC0C0D0), 12, 24,
                    e->toast_body);
    XMapRaised(dpy, e->toast);
    oriel_x11_draw_buffer(e->x, e->toast, NULL, e->toast_canvas, 0, 0);
}

static void eos_toast_tick(eos *e)
{
    if (e->toast_on && oriel_now_ms() >= e->toast_deadline_ms) {
        e->toast_on = false;
        XUnmapWindow(oriel_x11_display(e->x), e->toast);
    }
}

/* ---- WM core (tiling/focus/keys) ----------------------------------------------- */

static void eos_arrange(eos *e)
{
    /* Honor the panel strut: usable area = output minus the top strip. */
    for (oriel_output *out = oriel_session_first_output(e->s); out;
         out = oriel_session_next_output(e->s, out)) {
        const oriel_output_info *oi = oriel_output_get_info(out);
        oriel_workspace *vis_ws_o = oriel_output_visible_workspace(out);

        oriel_layout_surf snap[64];
        oriel_tile       tiles[64];
        size_t n = 0;
        for (oriel_surface *sf = oriel_session_first_surface(e->s); sf &&
             n < 64; sf = oriel_session_next_surface(e->s, sf)) {
            const oriel_surface_info *si = oriel_surface_get_info(sf);
            if (!si || si->hidden || si->role == ORIEL_ROLE_DOCK)
                continue;   /* docks (our panel) float above the tiles */
            if (si->fullscreen || si->maximized)
                continue;   /* §4 grants: the library filled the output
                             * and owns that geometry (plus the saved
                             * pre-fill tile for the EWMH 5.7 restore) */
            if (oriel_surface_workspace(sf) != vis_ws_o)
                continue;
            snap[n].id = oriel_surface_get_id(sf);
            snap[n].cur.x = si->x;
            snap[n].cur.y = si->y;
            snap[n].cur.w = si->w;
            snap[n].cur.h = si->h;
            snap[n].floating = si->floating;
            snap[n].hint.has_min = si->min_w > 0 || si->min_h > 0;
            snap[n].hint.min_w = si->min_w;
            snap[n].hint.min_h = si->min_h;
            snap[n].hint.has_max = si->max_w > 0 || si->max_h > 0;
            snap[n].hint.max_w = si->max_w;
            snap[n].hint.max_h = si->max_h;
            snap[n].hint.has_inc = si->inc_w > 1 || si->inc_h > 1;
            snap[n].hint.inc_w = si->inc_w;
            snap[n].hint.inc_h = si->inc_h;
            n++;
        }
        if (!n)
            continue;

        oriel_rect area = { .x = oi->x + 4,
                            .y = oi->y + EOS_PANEL_H + 4,
                            .w = oi->width - 8,
                            .h = oi->height - EOS_PANEL_H - 8 };
        size_t placed = oriel_layout_arrange(snap, n, &e->params, area,
                                             tiles);
        for (size_t i = 0; i < placed; i++) {
            oriel_surface *sf = oriel_session_find_surface(e->s, snap[i].id);
            if (sf && tiles[i].tiled)
                oriel_surface_set_geometry(e->s, sf,
                                           tiles[i].rect.x, tiles[i].rect.y,
                                           tiles[i].rect.w, tiles[i].rect.h);
        }
    }
    oriel_session_commit(e->s);
}

static void eos_spawn(eos *e, const char *cmd)
{
    ORIEL_UNUSED(e);
    oriel_info("eos: spawn '%s'", cmd);
    if (fork() == 0) {
        /* Child: detach from the WM's X connection policy. */
        setsid();
        execlp("sh", "sh", "-c", cmd, NULL);
        _exit(127);
    }
}


/* The focused surface: last in the session's focus order. */
static oriel_surface *eos_focused(eos *e)
{
    oriel_surface *cur = NULL;
    for (oriel_surface *it = oriel_session_first_surface(e->s); it;
         it = oriel_session_next_surface(e->s, it))
        cur = it;
    return cur;
}

/* ---- events --------------------------------------------------------------------- */

static bool eos_on_event(oriel_session *s, const oriel_event *ev, void *ud)
{
    eos *e = ud;
    ORIEL_UNUSED(s);
    switch (ev->type) {
    case ORIEL_EV_SURFACE_MAP: {
        oriel_surface *sf =
            oriel_session_find_surface(e->s, ev->surface);
        const oriel_surface_info *si =
            sf ? oriel_surface_get_info(sf) : NULL;
        if (si && si->role == ORIEL_ROLE_OR) {
            /* §6.1: a menu/tooltip is chrome -- no focus, no taskbar
             * slot, no arrange.  Focus especially: focusing a menu
             * stole the window the user was in. */
            break;
        }
        eos_arrange(e);
        oriel_x11_focus_window(e->x, (unsigned long)ev->surface);
        eos_watch_surface(e, sf);
        eos_tb_add(e, sf);   /* map order, like _NET_CLIENT_LIST */
        eos_panel_redraw(e);
        break;
    }
    case ORIEL_EV_SURFACE_DESTROY:
        eos_tb_remove(e, oriel_session_find_surface(e->s, ev->surface));
        /* the watch fires too (panel refresh), then the shared tail */
        /* fall through */
    case ORIEL_EV_SURFACE_UNMAP:
    case ORIEL_EV_SURFACE_GEOM:
        eos_arrange(e);
        eos_panel_redraw(e);   /* minimized windows keep their slot */
        break;
    case ORIEL_EV_SESSION_REQUEST: {
        /* §4 session-scoped: _NET_CURRENT_DESKTOP.  Switch the
         * primary output's view (§6: at most one output per ws). */
        if (ev->u.request.kind == ORIEL_REQUEST_SWITCH_WORKSPACE) {
            oriel_workspace *ws =
                oriel_session_workspace(e->s, ev->u.request.ws);
            oriel_output *prim = oriel_session_primary_output(e->s);
            if (ws && prim)
                oriel_output_show_workspace(prim, ws);
        }
        break;
    }
    case ORIEL_EV_SURFACE_REQUEST: {
        /* §4: the WM says yes or no.  Eos grants what a desktop can
         * (fullscreen, maximize, minimize, activate, close, the
         * interactive drags, geometry, attention); the backend
         * answers the wire either way. */
        oriel_surface *sf =
            oriel_session_find_surface(e->s, ev->surface);
        const oriel_request *rq = &ev->u.request;
        if (!sf)
            break;   /* request for an unmanaged window: refused */
        switch (rq->kind) {
        case ORIEL_REQUEST_GEOMETRY:
            oriel_surface_set_geometry(e->s, sf,
                                       rq->x, rq->y, rq->w, rq->h);
            break;
        case ORIEL_REQUEST_MINIMIZE:
            oriel_surface_set_minimized(sf, true);
            break;
        case ORIEL_REQUEST_ACTIVATE:
            if (oriel_surface_get_info(sf) &&
                oriel_surface_get_info(sf)->hidden)
                oriel_surface_set_minimized(sf, false);
            oriel_session_focus_surface(e->s, sf);
            oriel_x11_focus_window(e->x, (unsigned long)ev->surface);
            break;
        case ORIEL_REQUEST_CLOSE:
            oriel_surface_close(e->s, sf);
            break;
        case ORIEL_REQUEST_FULLSCREEN:
            oriel_surface_set_fullscreen(sf, NULL, rq->action);
            eos_arrange(e);
            break;
        case ORIEL_REQUEST_MAXIMIZE:
            oriel_surface_set_maximized(sf, rq->action);
            eos_arrange(e);
            break;
        case ORIEL_REQUEST_MOVE:
            oriel_surface_begin_move(sf, rq->serial);
            break;
        case ORIEL_REQUEST_RESIZE:
            oriel_surface_begin_resize(sf, rq->serial, rq->edges);
            break;
        case ORIEL_REQUEST_STICKY:
            oriel_surface_set_sticky(sf, rq->action);
            break;
        case ORIEL_REQUEST_ABOVE:
            oriel_surface_set_above(sf, rq->action);
            break;
        case ORIEL_REQUEST_BELOW:
            oriel_surface_set_below(sf, rq->action);
            break;
        case ORIEL_REQUEST_ATTENTION:
            oriel_surface_set_attention(sf, rq->action);
            break;
        case ORIEL_REQUEST_MOVE_TO_WORKSPACE: {
            oriel_workspace *ws = oriel_session_workspace(e->s, rq->ws);
            if (ws)
                oriel_surface_set_workspace(sf, ws);
            break;
        }
        case ORIEL_REQUEST_SWITCH_WORKSPACE: {
            oriel_workspace *ws = oriel_session_workspace(e->s, rq->ws);
            oriel_output *prim = oriel_session_primary_output(e->s);
            if (ws && prim)
                oriel_output_show_workspace(prim, ws);
            break;
        }
        }
        eos_arrange(e);
        eos_panel_redraw(e);
        break;
    }
    case ORIEL_EV_SURFACE_TITLE:
        eos_panel_redraw(e);
        break;
    case ORIEL_EV_POINTER_BUTTON:
        if (!ev->u.pointer.down)
            break;
        /* clicks on OUR panel: the taskbar (§4 restore from the
         * panel — the core job of a real taskbar) */
        if (ev->surface == (oriel_surface_id)e->panel) {
            eos_tb_click(e, ev->u.pointer.x);
            return true;
        }
        if (ev->u.pointer.mods == MOD &&
            (ev->u.pointer.button == ORIEL_BTN_LEFT ||
             ev->u.pointer.button == ORIEL_BTN_RIGHT)) {
            oriel_x11_begin_drag(e->x, ev->surface,
                                 ev->u.pointer.button == ORIEL_BTN_RIGHT,
                                 ev->u.pointer.x, ev->u.pointer.y);
            return true;
        }
        if (ev->u.pointer.mods == 0 && ev->u.pointer.button == ORIEL_BTN_LEFT) {
            oriel_surface *sf = oriel_session_find_surface(e->s, ev->surface);
            if (sf) {
                oriel_session_focus_surface(e->s, sf);
                oriel_x11_focus_window(e->x, ev->surface);
            }
        }
        break;
    case ORIEL_EV_KEY: {
        uint32_t ks = ev->u.key.keysym;
        if (!ev->u.key.down)
            break;

        /* Launcher prompt eats the next keypress. */
        if (e->prompting) {
            if (ks == XK_Escape) {
                e->prompting = false;
                e->prompt_len = 0;
                oriel_info("eos: launcher cancelled");
            } else if (ks == XK_Return) {
                e->prompt_cmd[e->prompt_len] = 0;
                e->prompting = false;
                if (e->prompt_len)
                    eos_spawn(e, e->prompt_cmd);
                e->prompt_len = 0;
            } else if (ks >= XK_space && ks <= XK_asciitilde &&
                       e->prompt_len + 1 < sizeof(e->prompt_cmd)) {
                e->prompt_cmd[e->prompt_len++] = (char)ks;
            }
            return true;   /* consumed */
        }

        if ((ev->u.key.mods & ~(ORIEL_MOD_SHIFT)) != MOD)
            break;
        switch (ks) {
        case XK_Return:
            eos_spawn(e, getenv("ORIEL_TERM") ? getenv("ORIEL_TERM") : "xterm");
            break;
        case XK_p:
            e->prompting = true;
            e->prompt_len = 0;
            oriel_info("eos: launcher: type a command, Enter runs it");
            break;
        case XK_q:
            if (ev->u.key.mods & ORIEL_MOD_SHIFT) {
                oriel_session_stop(e->s);
                return true;
            }
            break;
        case XK_j: case XK_k: {
            /* Cycle focus through the workspace (session focus order). */
            int px, py;
            oriel_x11_get_pointer(e->x, &px, &py);
            oriel_surface *nxt = oriel_session_focus_cycle_at(e->s, px, py,
                                                    ks == XK_j ? 1 : -1);
            if (nxt) {
                oriel_session_focus_surface(e->s, nxt);
                oriel_x11_focus_window(e->x,
                    (unsigned long)oriel_surface_get_id(nxt));
            }
            break;
        }
        case XK_h:
            oriel_layout_set_mfact(&e->params, e->params.mfact - 0.05f);
            eos_arrange(e);
            break;
        case XK_l:
            oriel_layout_set_mfact(&e->params, e->params.mfact + 0.05f);
            eos_arrange(e);
            break;
        case XK_d:
            oriel_layout_cycle_kind(&e->params);
            eos_arrange(e);
            break;
        case XK_f: {
            oriel_surface *sf = eos_focused(e);
            if (sf) {
                oriel_surface_info *si = (oriel_surface_info *)
                    oriel_surface_get_info(sf);
                si->floating = !si->floating;
                eos_arrange(e);
            }
            break;
        }
        default:
            if (ks >= XK_1 && ks <= XK_9) {
                int ws = (int)(ks - XK_1);
                if (ev->u.key.mods & ORIEL_MOD_SHIFT) {
                    oriel_surface *sf = eos_focused(e);
                    if (sf)
                        oriel_surface_set_workspace(
                        sf, oriel_session_workspace(e->s, ws));
                } else {
                    /* §6: switch the primary output's view (a
                     * workspace is visible on at most one output). */
                    oriel_output *prim =
                        oriel_session_primary_output(e->s);
                    if (prim)
                        oriel_output_show_workspace(
                            prim, oriel_session_workspace(e->s, ws));
                }
                eos_arrange(e);
            }
            break;
        }
        break;
    }
    case ORIEL_EV_NOTIFY_ADD: {
        const oriel_notification *n = ev->u.notify.n;
        if (n)
            eos_toast_show(e, n->summary, n->body, n->expire_ms);
        eos_panel_redraw(e);
        break;
    }
    case ORIEL_EV_NOTIFY_REMOVE:
        eos_panel_redraw(e);
        break;
    case ORIEL_EV_TRAY_ADD:
        eos_panel_redraw(e);
        break;
    default:
        break;
    }
    return false;
}

/* ---- IPC -------------------------------------------------------------------------- */

static int eos_ipc(const char *req, oriel_buffer *resp, void *ud)
{
    eos *e = ud;
    if (strcmp(req, "ping") == 0) {
        oriel_buffer_puts(resp, "pong eos\n");
        return 0;
    }
    if (strcmp(req, "info") == 0) {
        oriel_buffer_printf(resp,
                            "eos %s, seat %s, %zu window(s), "
                            "%zu notification(s), %zu tray icon(s)\n",
                            ORIEL_VERSION,
                            oriel_seat_mode_name(e->seat),
                            oriel_session_surface_count(e->s),
                            oriel_notify_count(e->notify),
                            e->tray ? oriel_x11_tray_count(e->tray) : 0);
        return 0;
    }
    if (oriel_starts_with(req, "notify") &&
        (req[6] == 0 || req[6] == ' ')) {
        /* The notification center parses its own line protocol. */
        return oriel_notify_ipc(req, resp, e->notify);
    }
    if (strcmp(req, "windows") == 0) {
        oriel_buffer_printf(resp, "%zu\n", oriel_session_surface_count(e->s));
        return 0;
    }
    if (oriel_starts_with(req, "spawn ")) {
        eos_spawn(e, req + 6);
        oriel_buffer_printf(resp, "spawned %s\n", req + 6);
        return 0;
    }
    if (strcmp(req, "quit") == 0) {
        oriel_session_stop(e->s);
        oriel_buffer_puts(resp, "bye\n");
        return 0;
    }
    oriel_buffer_printf(resp, "unknown command '%s'\n", req);
    return 1;
}

/* ---- housekeeping ------------------------------------------------------------------- */

static void eos_tick(void *ud)
{
    eos *e = ud;
    eos_toast_tick(e);
    eos_panel_redraw(e);   /* clock */
}

/* ---- main ----------------------------------------------------------------------------- */

int main(int argc, char **argv)
{
    const char *display = NULL;
    for (int i = 1; i < argc; i++)
        if (strcmp(argv[i], "-d") == 0 && i + 1 < argc)
            display = argv[++i];

    oriel_init();
    if (!getenv("ORIEL_LOG_LEVEL"))
        oriel_log_set_level(ORIEL_LOG_INFO);

    eos e = { 0 };
    e.params.kind = ORIEL_LAYOUT_MASTER_STACK;
    e.params.mfact = 0.55f;
    e.params.nmaster = 1;
    e.params.gaps = 4;
    e.params.inner = 4;

    e.x = oriel_x11_open(display);
    if (!e.x) {
        fprintf(stderr, "eos: cannot open display\n");
        return 1;
    }
    if (!oriel_x11_redirect_root(e.x)) {
        fprintf(stderr, "eos: another window manager is running\n");
        oriel_x11_close(e.x);
        return 1;
    }
    e.s = oriel_session_new(ORIEL_BACKEND_X11);
    oriel_x11_attach(e.x, e.s);
    oriel_x11_set_wm_name(e.x, "Eos");
    oriel_session_set_workspace_count(e.s, EOS_NWS);

    /* Panel first: the strut shapes the tiling area. */
    eos_panel_create(&e);
    if (!e.panel) {
        fprintf(stderr, "eos: no outputs, no panel\n");
        oriel_session_destroy(e.s);
        oriel_x11_close(e.x);
        return 1;
    }

    /* Shell services: tray host inside the panel, notification center,
     * IPC socket, seat. */
    e.tray = oriel_x11_tray_new(e.x, e.s);
    if (e.tray)
        oriel_x11_attach_tray(e.x, e.tray);
    e.notify = oriel_notify_new(e.s);
    e.seat = oriel_seat_open(e.s);
    e.ipc = oriel_ipc_new(NULL, "eos");
    if (e.ipc) {
        oriel_ipc_set_handler(e.ipc, eos_ipc, &e);
        oriel_ipc_attach(e.ipc, oriel_session_loop(e.s));
        oriel_info("eos: ipc on %s", oriel_ipc_path(e.ipc));
    }

    /* Keys. */
    struct { uint32_t mods; uint32_t sym; } keys[] = {
        { MOD, XK_Return }, { MOD, XK_p }, { MOD, XK_q }, { MOD, XK_j },
        { MOD, XK_k }, { MOD, XK_h }, { MOD, XK_l }, { MOD, XK_d },
        { MOD, XK_f },
        { MOD, XK_1 }, { MOD, XK_2 }, { MOD, XK_3 }, { MOD, XK_4 },
        { MOD, XK_5 }, { MOD, XK_6 }, { MOD, XK_7 }, { MOD, XK_8 },
        { MOD, XK_9 },
    };
    for (size_t i = 0; i < ORIEL_ARRAY_LEN(keys); i++)
        oriel_x11_grab_key(e.x, keys[i].mods, keys[i].sym);
    oriel_x11_grab_button(e.x, ORIEL_BTN_LEFT, MOD);
    oriel_x11_grab_button(e.x, ORIEL_BTN_RIGHT, MOD);

    oriel_session_add_listener(e.s, eos_on_event, &e);
    oriel_x11_set_desktop_props(e.x, EOS_NWS, 0);

    /* One-second tick: clock + toast expiry. */
    oriel_loop_add_interval(oriel_session_loop(e.s), 1000, 1000,
                            eos_tick, &e);

    eos_arrange(&e);
    eos_panel_redraw(&e);
    oriel_info("eos: up (seat %s, vt %d)", oriel_seat_mode_name(e.seat),
               oriel_seat_vt(e.seat));

    oriel_session_run(e.s);

    /* Teardown (reverse creation order; the session owns the windows
     * the shell created, so it goes before the backend). */
    oriel_seat_close(e.seat);
    oriel_notify_destroy(e.notify);
    if (e.tray)
        oriel_x11_tray_destroy(e.tray);
    oriel_ipc_destroy(e.ipc);
    if (e.toast_canvas) {
        oriel_pixbuf_destroy(e.toast_canvas);
        e.toast_canvas = NULL;   /* destroy watches check this */
    }
    if (e.panel_canvas) {
        oriel_pixbuf_destroy(e.panel_canvas);
        e.panel_canvas = NULL;   /* destroy watches check this */
    }
    /* Every surface dies here, so every destroy watch fires and frees
     * itself (§2.3); only the pointer array remains. */
    oriel_session_destroy(e.s);
    free(e.watches);
    oriel_x11_close(e.x);
    oriel_fini();
    return 0;
}

#else  /* ORIEL_WITHOUT_X11 */

int main(void)
{
    fprintf(stderr, "eos: built without the X11 backend\n");
    return 1;
}

#endif
