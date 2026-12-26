/* xtestwin — a tiny X client used only by the E2E suite.
 *
 * Maps a 300x200 window titled "xtestwin".  After the WM configures it,
 * prints the REAL server-side geometry (from ConfigureNotify — proof
 * the WM's tiles were applied, not just computed):
 *     GEOM <x> <y> <width> <height> SCREEN <sw> <sh>
 *   (the SCREEN suffix carries the root size, so the expected tiled
 *   geometry follows the actual screen -- Xvfb versions differ in
 *   what '-screen 0 1024x768x24' gives you.)
 * Modes:
 *   default   print GEOM once, then park (the script kills us).
 *   -s        print nothing; stay mapped forever (workspace test).
 *   -m        print every ConfigureNotify and keep reading (geometry
 *             observation while other clients change the layout).
 *   -w <n>    §6.1 workspace switch: send _NET_CURRENT_DESKTOP(n);
 *             the window must leave the screen while the DOCK panel
 *             (found by _NET_WM_WINDOW_TYPE_DOCK) stays viewable --
 *             docks are chrome, visible on every workspace.
 *   -k        §4 minimize + panel restore: minimize via the real
 *             ICCCM WM_CHANGE_STATE message, wait for the unmap, then
 *             find the WM's panel (the root child with
 *             _NET_WM_WINDOW_TYPE_DOCK) and click OUR taskbar slot —
 *             a synthetic ButtonPress on the panel — and wait for
 *             the remap:
 *                 MINIMIZED / RESTORED / VIEWABLE
 *             (slot = our _NET_CLIENT_LIST index; the grid constants
 *             mirror eos.c: X0=56, SLOT=110, PANEL_H=26.)
 *   -f        §4 grant round-trip: after the first tile, send a real
 *             _NET_WM_STATE FULLSCREEN request (what an app sends for
 *             F11), report the filled geometry as
 *                 FULL <w> <h> SCREEN <sw> <sh>
 *             then request it back OFF and report
 *                 RESTORED <w> <h> SCREEN <sw> <sh>
 *             (the WM must restore the pre-fullscreen tile, EWMH 5.7)
 *             and park.  Both reports are the REAL server-side size.
 */
#define _DEFAULT_SOURCE
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>

static void report_geom(const XConfigureEvent *c, int sw, int sh)
{
    printf("GEOM %d %d %d %d SCREEN %d %d\n",
           c->x, c->y, c->width, c->height, sw, sh);
    fflush(stdout);
}

/* A real app's fullscreen wish: the EWMH _NET_WM_STATE ClientMessage
 * on the root (0 = REMOVE, 1 = ADD, 2 = TOGGLE). */
static void send_wm_state(Display *d, Window w, const char *state, long op)
{
    XClientMessageEvent cm = {0};
    cm.type = ClientMessage;
    cm.window = w;
    cm.message_type = XInternAtom(d, "_NET_WM_STATE", False);
    cm.format = 32;
    cm.data.l[0] = op;
    cm.data.l[1] = (long)XInternAtom(d, state, False);
    cm.data.l[2] = 0;
    XSendEvent(d, DefaultRootWindow(d), False,
               SubstructureRedirectMask | SubstructureNotifyMask,
               (XEvent *)&cm);
    XFlush(d);
}

static int wait_configure(Display *d, XConfigureEvent *out, int sw, int sh,
                          const char *tag)
{
    /* The LAST configure is the client's state, not the first
     * pending one: a real toolkit processes every event as it
     * arrives, and the WM's map-time synthetic ConfigureNotify
     * (ICCCM 4.2.3 -- required even when nothing moved) now sits in
     * the queue alongside the real ones.  Reading "the first event
     * after my request" was one-behind.  Wait for a first event,
     * then settle: return once ~400 ms pass with no new configure.
     */
    int seen = 0;
    int quiet = 0;
    for (int i = 0; i < 200; i++) {   /* ~20s cap */
        while (XPending(d)) {
            XEvent ev;
            XNextEvent(d, &ev);
            if (ev.type == ConfigureNotify) {
                *out = ev.xconfigure;
                seen = 1;
                quiet = 0;
            }
        }
        if (seen && ++quiet >= 4) {   /* 4 x 100 ms with no configure */
            printf("%s %d %d SCREEN %d %d\n", tag,
                   out->width, out->height, sw, sh);
            fflush(stdout);
            return 0;
        }
        usleep(100000);
    }
    fprintf(stderr, "xtestwin: no %s ConfigureNotify in 20s\n", tag);
    return 1;
}

int main(int argc, char **argv)
{
    int stay_only = 0;
    int monitor = 0;
    int fs_roundtrip = 0;
    int kb_roundtrip = 0;
    int ws_switch = -1;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-s") == 0)
            stay_only = 1;
        else if (strcmp(argv[i], "-m") == 0)
            monitor = 1;
        else if (strcmp(argv[i], "-f") == 0)
            fs_roundtrip = 1;
        else if (strcmp(argv[i], "-k") == 0)
            kb_roundtrip = 1;
        else if (strcmp(argv[i], "-w") == 0 && i + 1 < argc)
            ws_switch = atoi(argv[++i]);
    }

    Display *d = XOpenDisplay(NULL);
    if (!d) return 1;
    Window w = XCreateSimpleWindow(d, DefaultRootWindow(d),
                                   100, 100, 300, 200, 1, 0, 0x3366aa);
    XStoreName(d, w, "xtestwin");
    /* Select StructureNotify so the WM's ConfigureNotify reaches us. */
    XSelectInput(d, w, StructureNotifyMask);
    XMapWindow(d, w);
    XFlush(d);

    if (stay_only) {
        for (;;)
            sleep(3600);
        return 0;
    }

    if (monitor) {
        for (;;) {
            XEvent ev;
            XNextEvent(d, &ev);
            if (ev.type == ConfigureNotify)
                report_geom(&ev.xconfigure, DisplayWidth(d, 0),
                            DisplayHeight(d, 0));
        }
    }

    /* Wait for the WM's configuration, print the real geometry. */
    XConfigureEvent first = {0};
    for (int i = 0; i < 200; i++) {   /* ~20s max */
        while (XPending(d)) {
            XEvent ev;
            XNextEvent(d, &ev);
            if (ev.type == ConfigureNotify) {
                XConfigureEvent *c = &ev.xconfigure;
                report_geom(c, DisplayWidth(d, 0), DisplayHeight(d, 0));
                first = *c;
                if (ws_switch >= 0) {
                    /* §6.1: a real pager/desktop switch request.  The
                     * window leaves the screen; the panel does NOT. */
                    Window panel = 0;
                    {
                        Window r2, p2, *kids = NULL;
                        unsigned nk = 0;
                        if (XQueryTree(d, DefaultRootWindow(d), &r2,
                                       &p2, &kids, &nk)) {
                            Atom want = XInternAtom(d,
                                            "_NET_WM_WINDOW_TYPE_DOCK", False);
                            Atom tp = XInternAtom(d,
                                            "_NET_WM_WINDOW_TYPE", False);
                            for (unsigned k = 0; k < nk && !panel; k++) {
                                Atom t; int f; unsigned long n2, l2;
                                unsigned char *v = NULL;
                                if (XGetWindowProperty(d, kids[k], tp,
                                        0, 4, False, XA_ATOM, &t, &f,
                                        &n2, &l2, &v) == Success && v) {
                                    if (n2 >= 1 && ((Atom *)v)[0] == want)
                                        panel = kids[k];
                                    XFree(v);
                                }
                            }
                            XFree(kids);
                        }
                    }
                    if (!panel) {
                        fprintf(stderr, "xtestwin: no dock panel\n");
                        return 1;
                    }
                    XClientMessageEvent cm = {0};
                    cm.type = ClientMessage;
                    cm.window = w;
                    cm.message_type = XInternAtom(d,
                                            "_NET_CURRENT_DESKTOP", False);
                    cm.format = 32;
                    cm.data.l[0] = ws_switch;
                    XSendEvent(d, DefaultRootWindow(d), False,
                               SubstructureRedirectMask |
                               SubstructureNotifyMask,
                               (XEvent *)&cm);
                    XFlush(d);
                    usleep(500000);
                    XWindowAttributes wme, pe;
                    bool i_am_hidden =
                        !XGetWindowAttributes(d, w, &wme) ||
                        wme.map_state != IsViewable;
                    bool panel_up =
                        XGetWindowAttributes(d, panel, &pe) &&
                        pe.map_state == IsViewable;
                    printf(i_am_hidden && panel_up ? "SWITCH-OK\n"
                                                    : "SWITCH-BAD\n");
                    fflush(stdout);
                    for (;;)
                        sleep(3600);
                }
                if (!fs_roundtrip && !kb_roundtrip) {
                    /* Stay mapped: the suite keeps probing. */
                    for (;;)
                        sleep(3600);
                }
                goto have_tile;
            }
        }
        usleep(100000);   /* 100ms */
    }
    if (fs_roundtrip) {
        fprintf(stderr, "xtestwin: no ConfigureNotify in 20s\n");
        XCloseDisplay(d);
        return 1;
    }

have_tile:
    if (kb_roundtrip) {
        /* §4 minimize + panel restore, all through real X11. */
        XEvent ev2;
        /* minimize: ICCCM 4.1.4 WM_CHANGE_STATE(IconicState) */
        {
            XClientMessageEvent cm = {0};
            cm.type = ClientMessage;
            cm.window = w;
            cm.message_type = XInternAtom(d, "WM_CHANGE_STATE", False);
            cm.format = 32;
            cm.data.l[0] = IconicState;
            XSendEvent(d, DefaultRootWindow(d), False,
                       SubstructureRedirectMask | SubstructureNotifyMask,
                       (XEvent *)&cm);
            XFlush(d);
        }
        for (int i = 0; i < 200; i++) {
            while (XPending(d)) {
                XNextEvent(d, &ev2);
                if (ev2.type == UnmapNotify) {
                    printf("MINIMIZED\n");
                    fflush(stdout);
                    goto click_panel;
                }
            }
            usleep(100000);
        }
        fprintf(stderr, "xtestwin: no UnmapNotify after minimize\n");
        return 1;

click_panel:
        /* find the panel: the root child typed _NET_WM_WINDOW_TYPE_DOCK */
        {
            Window root_r, parent_r, *kids = NULL;
            unsigned nkids = 0;
            Window panel = 0;
            if (XQueryTree(d, DefaultRootWindow(d), &root_r, &parent_r,
                            &kids, &nkids)) {
                Atom want = XInternAtom(d, "_NET_WM_WINDOW_TYPE_DOCK", False);
                Atom type_prop = XInternAtom(d, "_NET_WM_WINDOW_TYPE", False);
                for (unsigned k = 0; k < nkids && !panel; k++) {
                    Atom t; int f; unsigned long n, left;
                    unsigned char *v = NULL;
                    if (XGetWindowProperty(d, kids[k], type_prop, 0, 4,
                                           False, XA_ATOM, &t, &f, &n,
                                           &left, &v) == Success && v) {
                        if (n >= 1 && ((Atom *)v)[0] == want)
                            panel = kids[k];
                        XFree(v);
                    }
                }
                XFree(kids);
            }
            if (!panel) {
                fprintf(stderr, "xtestwin: no dock panel found\n");
                return 1;
            }
            /* our slot: index in _NET_CLIENT_LIST (map order) */
            int idx = -1;
            {
                Atom cl = XInternAtom(d, "_NET_CLIENT_LIST", False);
                Atom t; int f; unsigned long n, left;
                unsigned char *v = NULL;
                if (XGetWindowProperty(d, DefaultRootWindow(d), cl, 0,
                                       1024, False, XA_WINDOW, &t, &f,
                                       &n, &left, &v) == Success && v) {
                    Window *list = (Window *)v;
                    for (unsigned i = 0; i < n; i++)
                        if (list[i] == w) { idx = (int)i; break; }
                    XFree(v);
                }
            }
            if (idx < 0) {
                fprintf(stderr, "xtestwin: not in _NET_CLIENT_LIST\n");
                return 1;
            }
            /* eos.c grid (mirrored): X0=56, SLOT=110, PANEL_H=26 */
            int px = 56 + idx * 110 + 8;
            XButtonEvent be = {0};
            be.type = ButtonPress;
            be.window = panel;
            be.button = 1;
            be.same_screen = True;
            be.x = px;
            be.y = 13;
            /* the WM reports root-relative coordinates: the panel sits
             * at the very top of the screen, so root == window here */
            be.x_root = px;
            be.y_root = 13;
            XSendEvent(d, panel, False, ButtonPressMask, (XEvent *)&be);
            XFlush(d);
        }
        for (int i = 0; i < 200; i++) {
            while (XPending(d)) {
                XNextEvent(d, &ev2);
                if (ev2.type == MapNotify) {
                    XWindowAttributes wa;
                    printf("RESTORED\n");
                    if (XGetWindowAttributes(d, w, &wa) &&
                        wa.map_state == IsViewable)
                        printf("VIEWABLE\n");
                    fflush(stdout);
                    for (;;)
                        sleep(3600);   /* stay mapped */
                }
            }
            usleep(100000);
        }
        fprintf(stderr, "xtestwin: no MapNotify after panel click\n");
        return 1;
    }

    /* §4: a real fullscreen request, granted geometry read back from
     * the server, then off again with the saved tile restored. */
    {
        int sw = DisplayWidth(d, 0), sh = DisplayHeight(d, 0);
        XConfigureEvent filled = {0}, restored = {0};
        send_wm_state(d, w, "_NET_WM_STATE_FULLSCREEN", 1);   /* ADD */
        if (wait_configure(d, &filled, sw, sh, "FULL") != 0)
            return 1;
        send_wm_state(d, w, "_NET_WM_STATE_FULLSCREEN", 0);   /* REMOVE */
        if (wait_configure(d, &restored, sw, sh, "RESTORED") != 0)
            return 1;
        (void)first;
        /* Stay mapped: the suite keeps probing the WM state. */
        for (;;)
            sleep(3600);
    }
    fprintf(stderr, "xtestwin: no ConfigureNotify in 20s\n");
    XCloseDisplay(d);
    return 1;
}
