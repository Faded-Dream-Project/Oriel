#define _GNU_SOURCE
/* §2.4 under the real X11 path (runs under Xvfb, e2e_x11.sh).
 *
 * Destroys issued from callbacks delivered by oriel_x11_process_events:
 *  - the MAP handler kills the first window (async XKillClient) and
 *    shrinks the workspace count (synchronous destroy of ws objects);
 *  - when the kill's DestroyNotify is processed, the surface's destroy
 *    signal fires — from inside that listener, this runs the tombstone
 *    battery on the dying surface (focus_surface is the relink UAF);
 *  - afterwards the session is arranged, iterated, and a new window
 *    is managed through the same backend.
 *
 * Under ASan/UBSan any touch of freed memory aborts the process.
 */
#include "oriel/oriel.h"

#include <X11/Xlib.h>
#include <stdio.h>
#include <unistd.h>

static oriel_session *g_s;
static oriel_surface *s1, *s2, *s3, *s4;
static oriel_surface_id id1;
static int n_maps, n_destroyed;
static int fails;

#define XCHECK(c) do { \
    if (!(c)) { \
        printf("x11reent: FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
        fails++; \
    } \
} while (0)

/* The destroy-signal listener: runs inside the remove_surface bracket
 * while the DestroyNotify is being processed. */
static void on_destroy(oriel_listener *l, void *data)
{
    (void)l;
    oriel_surface *sf = data;
    n_destroyed++;
    if (sf != s1)
        return;
    /* Tombstone battery on the dying surface, under the real X11 path.
     * Every mutator must no-op (focus_surface used to relink the
     * queued surface — the UAF this catches); every getter must return
     * the NULL-argument value. */
    oriel_session_focus_surface(g_s, sf);
    XCHECK(!oriel_surface_set_output(sf, NULL));   /* tombstoned: no-op */
    oriel_surface_set_geometry(g_s, sf, 1, 2, 3, 4);
    oriel_surface_set_workspace(sf, oriel_session_workspace(g_s, 1));
    oriel_surface_close(g_s, sf);
    oriel_surface_kill(g_s, sf);
    XCHECK(oriel_surface_get_info(sf) == NULL);
    XCHECK(oriel_surface_get_id(sf) == 0);
    XCHECK(oriel_surface_output(sf) == NULL);
    XCHECK(oriel_surface_workspace(sf) == NULL);
    XCHECK(oriel_session_find_surface(g_s, id1) == NULL);
    XCHECK(oriel_session_next_surface(g_s, sf) == NULL);
    XCHECK(oriel_surface_destroy_signal(sf) != NULL);
}

/* The event-stream listener: destroys issued from a callback that
 * oriel_x11_process_events delivered. */
static bool on_event(oriel_session *s, const oriel_event *ev, void *ud)
{
    (void)ud;
    if (ev->type != ORIEL_EV_SURFACE_MAP)
        return false;
    n_maps++;
    oriel_surface *sf = oriel_session_find_surface(s, ev->surface);
    if (n_maps == 1)
        s1 = sf;
    if (n_maps == 2) {
        s2 = sf;
        id1 = oriel_surface_get_id(s1);
        /* Destroy, from inside this callback: the first window (the
         * kill is async X-side — no WM_DELETE protocol means
         * XKillClient, so its DestroyNotify arrives later) and four
         * workspaces (synchronous: their destroy signals fire inside
         * this dispatch bracket). */
        oriel_surface_kill(s, s1);
        oriel_session_set_workspace_count(s, 5);
    }
    if (n_maps == 3)
        s3 = sf;
    if (n_maps == 4)
        s4 = sf;
    return false;
}

/* audit D7: a MAP handler that destroys the WHOLE session, mid-dispatch.
 * The dispatch-leave flush frees every surface; manage_window_full keeps
 * running after the callback returns.  Pre-fix it read
 * win->surf->info.title at its final oriel_debug -- a use-after-free
 * under ASan. */
static bool g_s2_destroyed;
static bool on_event_kill_session(oriel_session *sn, const oriel_event *ev,
                                  void *ud)
{
    (void)ud;
    if (ev->type == ORIEL_EV_SURFACE_MAP && !g_s2_destroyed) {
        g_s2_destroyed = true;
        oriel_session_destroy(sn);
    }
    return false;
}

/* Phase 1 (API.md §2.5): the backend emits its destroy signal at
 * close AND at the teardown a session destroy performs -- both while
 * the backend is intact. */
static int x11_sig_a, x11_sig_b;
static void on_x11_destroyed(oriel_listener *l, void *data)
{
    (void)l;
    if (strcmp(oriel_object_type_name(data), "oriel_x11") != 0)
        return;
    if (x11_sig_a == 0)
        x11_sig_a = 1;
    else
        x11_sig_b = 1;
}

static Window make_win(Display *cd)
{
    Window w = XCreateSimpleWindow(cd, DefaultRootWindow(cd),
                                   10, 10, 120, 80, 1,
                                   BlackPixel(cd, DefaultScreen(cd)),
                                   WhitePixel(cd, DefaultScreen(cd)));
    XMapWindow(cd, w);
    XFlush(cd);
    return w;
}

/* Drive oriel_x11_process_events until *cnt reaches want (the client's
 * requests are async; the WM connection needs a moment to see them). */
static bool pump(oriel_x11 *x, volatile int *cnt, int want)
{
    for (int i = 0; i < 200 && *cnt < want; i++) {
        oriel_x11_process_events(x);
        if (*cnt >= want) return true;
        usleep(10000);
    }
    oriel_x11_process_events(x);
    return *cnt >= want;
}

/* audit D6 leak gate (run with --leak-gate, LSan on): manage three
 * windows from three clean client connections, then tear everything
 * down in order.  oriel_x11_close must free every managed oriel_xwin
 * -- pre-fix, one leaked per still-alive client and LSan aborts at
 * exit.  No XKillClient here: a dead client connection cannot be
 * closed without tripping Xlib's fatal IO handler. */
static int leak_gate(void)
{
    oriel_x11 *x = oriel_x11_open(NULL);
    if (!x || !oriel_x11_redirect_root(x)) return 1;
    oriel_session *s = oriel_session_new(ORIEL_BACKEND_X11);
    if (!s) return 1;
    oriel_x11_attach(x, s);

    Display *cd[3] = { XOpenDisplay(NULL), XOpenDisplay(NULL),
                       XOpenDisplay(NULL) };
    if (!cd[0] || !cd[1] || !cd[2]) return 1;
    int maps = 0;
    for (int i = 0; i < 3; i++)
        (void)make_win(cd[i]);
    /* X is asynchronous: the three MapWindow requests can still be
     * queued server-side when we start polling, and a loaded machine
     * (parallel builds during the e2e) can starve the whole spin
     * before the server schedules them.  A short sleep per pass makes
     * the 200 passes cover real wall-clock time instead of one busy
     * instant. */
    for (int i = 0; i < 200 && maps < 3; i++) {
        oriel_x11_process_events(x);
        usleep(5000);
        /* count managed surfaces after each pass */
        maps = 0;
        for (oriel_surface *it = oriel_session_first_surface(s); it;
             it = oriel_session_next_surface(s, it))
            maps++;
    }
    if (maps != 3) {
        printf("x11reent: leak-gate: only %d/3 windows managed\n", maps);
        return 1;
    }

    oriel_session_destroy(s);
    oriel_x11_close(x);   /* the D6 path under test */
    for (int i = 0; i < 3; i++)
        XCloseDisplay(cd[i]);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--leak-gate") == 0)
        return leak_gate();
    (void)argv;
    oriel_init();
    oriel_x11 *x = oriel_x11_open(NULL);
    if (!x) { printf("x11reent: no display\n"); return 1; }
    if (!oriel_x11_redirect_root(x)) { printf("x11reent: redirect failed\n"); return 1; }

    oriel_session *s = oriel_session_new(ORIEL_BACKEND_X11);
    oriel_x11_attach(x, s);
    oriel_session_set_workspace_count(s, 9);
    g_s = s;
    oriel_session_add_listener(s, on_event, NULL);
    oriel_listener dsink = { .notify = on_destroy };

    /* Three windows, each on its own client connection: XKillClient
     * kills the connection, so a shared one would take all windows. */
    Display *cd1 = XOpenDisplay(NULL);
    Display *cd2 = XOpenDisplay(NULL);
    Display *cd3 = XOpenDisplay(NULL);
    if (!cd1 || !cd2 || !cd3) { printf("x11reent: client display failed\n"); return 1; }

    (void)make_win(cd1);
    if (!pump(x, &n_maps, 1) || !s1) {
        printf("x11reent: first window not managed\n"); return 1;
    }
    oriel_signal_add(oriel_surface_destroy_signal(s1), &dsink);

    (void)make_win(cd2);
    /* the callback kills w1 and shrinks workspaces here */
    if (!pump(x, &n_maps, 2)) {
        printf("x11reent: second window not managed\n"); return 1;
    }
    XCHECK(oriel_session_workspace_count(s) == 5);

    /* Drain the kill: DestroyNotify → unmanage → destroy signal → the
     * battery above, all inside oriel_x11_process_events. */
    if (!pump(x, &n_destroyed, 1))
        printf("x11reent: warning: no destroy seen yet\n");

    (void)make_win(cd3);
    if (!pump(x, &n_maps, 3)) {
        printf("x11reent: third window not managed\n"); return 1;
    }

    /* The session survived destroys from its own callbacks: arrange,
     * iterate, and manage one more window through the same backend. */
    oriel_session_arrange(s);
    size_t n = 0;
    for (oriel_surface *it = oriel_session_first_surface(s); it;
         it = oriel_session_next_surface(s, it))
        n++;
    XCHECK(n == 2);                       /* w2 + w3; w1 is gone */
    XCHECK(oriel_session_find_surface(s, id1) == NULL);
    XCHECK(s2 && s3 && s2 != s3);

    Display *cd4 = XOpenDisplay(NULL);
    if (!cd4) { printf("x11reent: client display failed\n"); return 1; }
    (void)make_win(cd4);
    if (!pump(x, &n_maps, 4)) {
        printf("x11reent: fourth window not managed\n"); return 1;
    }
    oriel_session_arrange(s);
    n = 0;
    for (oriel_surface *it = oriel_session_first_surface(s); it;
         it = oriel_session_next_surface(s, it))
        n++;
    XCHECK(n == 3);
    XCHECK(s4 != NULL && s4 != s1);

    /* ---- audit D1: a client dying mid-drag must not leave the drag
     * holding a freed oriel_xwin.  Pre-fix, drag_release dereferenced
     * the freed pointer (a use-after-free write under ASan). ---- */
    Display *cd5 = XOpenDisplay(NULL);
    if (!cd5) { printf("x11reent: client display failed\n"); return 1; }
    Window w5 = make_win(cd5);
    if (!pump(x, &n_maps, 5)) {
        printf("x11reent: fifth window not managed\n"); return 1;
    }
    XCHECK(oriel_x11_begin_drag(x, w5, false, 100, 100));
    XCHECK(oriel_x11_drag_motion(x, 140, 130));
    /* §3.1: drag state is per-backend.  A second backend on the same
     * display (no redirect) sees no drag of ours and holds its own
     * decoration toggle. */
    {
        oriel_x11 *x3 = oriel_x11_open(NULL);
        XCHECK(x3 != NULL);
        if (x3) {
            XCHECK(oriel_x11_drag_active(x));
            XCHECK(!oriel_x11_drag_active(x3));
            XCHECK(!oriel_x11_begin_drag(x3, w5, false, 1, 1));
            XCHECK(oriel_x11_drag_active(x));
            oriel_x11_decorate_enable(x, true);
            XCHECK(oriel_x11_decorations_on(x));
            XCHECK(!oriel_x11_decorations_on(x3));
            oriel_x11_close(x3);
        }
    }
    /* close the client's connection (default close-down mode destroys
     * all its windows): the drag is still active when this lands */
    XCloseDisplay(cd5);
    {
        int gone = 0;
        for (int i = 0; i < 200; i++) {
            oriel_x11_process_events(x);
            if (!oriel_session_find_surface(s, (oriel_surface_id)w5)) {
                gone = 1;
                break;
            }
            usleep(10000);
        }
        XCHECK(gone);
    }
    /* the drag ended with the window: motion declines, release is a
     * safe no-op (pre-fix: heap-use-after-free) */
    XCHECK(!oriel_x11_drag_motion(x, 200, 200));
    oriel_x11_drag_release(x);

    /* Fixed-limit removal: the key-grab table used to cap at 64
     * entries (grab 65 returned false).  Seventy grabs all succeed. */
    {
        int ok = 0;
        for (uint32_t i = 0; i < 70; i++)
            if (oriel_x11_grab_key(x, i & 7, 0x61 /* 'a' */))
                ok++;
        XCHECK(ok == 70);
        oriel_x11_ungrab_keys(x);   /* also frees the dynamic table */
    }

    /* §3.1: the draw-path SHM segment is per backend.  Two backends
     * draw through their own segments; closing one leaves the other's
     * segment intact (the file-scope static died with the first close
     * and the survivor would re-teardown freed state). */
    {
        oriel_x11 *x2 = oriel_x11_open(NULL);
        XCHECK(x2 != NULL);
        Display *dx = oriel_x11_display(x);
        Display *dx2 = oriel_x11_display(x2);
        Window d1 = XCreateSimpleWindow(dx, DefaultRootWindow(dx),
                                       0, 0, 64, 64, 0, 0, 0);
        Window d2 = XCreateSimpleWindow(dx2, DefaultRootWindow(dx2),
                                       0, 0, 64, 64, 0, 0, 0);
        oriel_pixel_buffer *b = oriel_pixbuf_new(64, 64);
        oriel_clear(b, 0xff445566);
        XCHECK(oriel_x11_draw_buffer(x, d1, NULL, b, 0, 0));
        XCHECK(oriel_x11_draw_buffer(x2, d2, NULL, b, 0, 0));
        oriel_x11_close(x2);   /* frees x2->shm */
        XCHECK(oriel_x11_draw_buffer(x, d1, NULL, b, 0, 0));
        /* a bigger buffer forces the grow path on the survivor */
        oriel_pixel_buffer *b2 = oriel_pixbuf_new(128, 96);
        oriel_clear(b2, 0xff778899);
        XCHECK(oriel_x11_draw_buffer(x, d1, NULL, b2, 0, 0));
        oriel_pixbuf_destroy(b2);
        oriel_pixbuf_destroy(b);
    }


    oriel_listener xdl = { .notify = on_x11_destroyed };
    oriel_signal_add(oriel_x11_destroy_signal(x), &xdl);
    /* session destroy only DETACHES the backend (§2.5): this close is
     * the first one, and it is where the destroy signal fires */
    oriel_session_destroy(s);
    oriel_x11_close(x);
    XCHECK(x11_sig_a == 1);

    /* A REFUSED attach must not leave the backend owned by a session
     * it never joined: attach to a NONE session returns false, the
     * session dies, and the standalone close afterwards must not read
     * the dead session's dispatch context (use-after-free, found with
     * an ASan repro while correcting the close contract). */
    {
        oriel_session *s_ref = oriel_session_new(ORIEL_BACKEND_NONE);
        oriel_x11 *x_ref = oriel_x11_open(NULL);
        XCHECK(s_ref && x_ref);
        XCHECK(!oriel_x11_attach(x_ref, s_ref));   /* refused */
        oriel_session_destroy(s_ref);
        oriel_x11_close(x_ref);   /* must be a clean standalone close */
    }

    /* ---- audit D7: the map handler destroys the whole session ---- */
    {
        oriel_x11 *x2 = oriel_x11_open(NULL);
        if (!x2 || !oriel_x11_redirect_root(x2)) {
            printf("x11reent: second x11 open failed\n");
            return 1;
        }
        oriel_session *s7 = oriel_session_new(ORIEL_BACKEND_X11);
        oriel_x11_attach(x2, s7);
        oriel_session_add_listener(s7, on_event_kill_session, NULL);
        /* the session destroy must fire the backend's destroy signal
         * while the backend is intact (§2.5) */
        oriel_listener x2dl = { .notify = on_x11_destroyed };
        oriel_signal_add(oriel_x11_destroy_signal(x2), &x2dl);
        Display *cd6 = XOpenDisplay(NULL);
        if (!cd6) { printf("x11reent: client display failed\n"); return 1; }
        (void)make_win(cd6);
        /* MapRequest -> manage -> MAP dispatch -> session destroyed ->
         * flush frees the surfaces -> manage continues.  Then the same
         * and later batches carry MapNotify/PropertyNotify for the
         * still-alive window: none of them may touch freed memory. */
        for (int i = 0; i < 20 && !g_s2_destroyed; i++) {
            oriel_x11_process_events(x2);
            usleep(10000);
        }
        XCHECK(g_s2_destroyed);
        oriel_x11_process_events(x2);   /* MapNotify on the orphan xwin */
        oriel_x11_process_events(x2);
        oriel_x11_close(x2);   /* D6: the orphan xwin must be freed too */
        XCHECK(x11_sig_b == 1);
    }
    if (fails) { printf("x11reent: FAIL (%d)\n", fails); return 1; }
    printf("x11reent: PASS (destroy from x11 callbacks survived)\n");
    return 0;
}
