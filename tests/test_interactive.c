#define _GNU_SOURCE
/* Unit tests: drag engine + workspace/session semantics (NONE backend).
 *
 * The drag engine is pure geometry: deltas in, rectangles out.  The
 * workspace tests run headless (ORIEL_BACKEND_NONE) and verify the
 * visibility model that the X11 backend maps to map/unmap.  The
 * notification-center tests (v0.5) exercise the full session-event
 * path with the real loop timers.
 */
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>

#include "oriel/oriel.h"
#include "wm/session_int.h"   /* in-tree test: backend constructors */

static int failures = 0;
static int checks = 0;

#define CHECK(cond) do { \
    checks++; \
    if (!(cond)) { \
        failures++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

/* ---- drag engine --------------------------------------------------------- */

static void test_drag_move(void)
{
    oriel_drag_state st;
    oriel_rect geom = { 100, 100, 200, 150 };
    oriel_drag_begin(&st, geom, 150, 120, ORIEL_DRAG_MOVE);

    oriel_rect out;
    CHECK(oriel_drag_update(&st, 30, -20, &out));
    CHECK(out.x == 130 && out.y == 80);
    CHECK(out.w == 200 && out.h == 150);   /* move never resizes */

    CHECK(oriel_drag_update(&st, -60, 40, &out));
    CHECK(out.x == 70 && out.y == 120);    /* accumulated deltas */

    oriel_rect fin;
    CHECK(oriel_drag_end(&st, &fin));
    CHECK(fin.x == 70 && fin.y == 120);
}

static void test_drag_resize_br(void)
{
    oriel_drag_state st;
    oriel_rect geom = { 100, 100, 200, 150 };
    /* Grab near the bottom-right corner. */
    oriel_drag_begin(&st, geom, 290, 240, ORIEL_DRAG_RESIZE_AUTO);

    oriel_rect out;
    CHECK(oriel_drag_update(&st, 50, 30, &out));
    CHECK(out.x == 100 && out.y == 100);   /* top-left pinned */
    CHECK(out.w == 250 && out.h == 180);
}

static void test_drag_resize_tl(void)
{
    oriel_drag_state st;
    oriel_rect geom = { 100, 100, 200, 150 };
    /* Grab near the top-left corner. */
    oriel_drag_begin(&st, geom, 110, 110, ORIEL_DRAG_RESIZE_AUTO);

    oriel_rect out;
    CHECK(oriel_drag_update(&st, 40, 25, &out));
    CHECK(out.x == 140 && out.y == 125);   /* origin follows the drag */
    CHECK(out.w == 160 && out.h == 125);

    /* Dragging far past the anchor clamps instead of inverting. */
    oriel_drag_state st2;
    oriel_drag_begin(&st2, geom, 110, 110, ORIEL_DRAG_RESIZE_AUTO);
    oriel_drag_update(&st2, 5000, 5000, &out);
    CHECK(out.w >= 1 && out.h >= 1);
}

static void test_drag_snap(void)
{
    oriel_session *s = oriel_session_new(ORIEL_BACKEND_NONE);
    oriel_output_info oi = { .name = "test",
                            .width = 1024, .height = 768, .id = 1,
                            .primary = true };
    oriel_session_add_output(s, &oi);

    /* Near the output's left edge: snaps to it. */
    oriel_rect r = { -6, 100, 300, 200 };
    oriel_rect snapped = oriel_drag_snap(s, r, 8);
    CHECK(snapped.x == 0);

    /* Nowhere near an edge: unchanged. */
    oriel_rect mid = { 300, 200, 100, 100 };
    oriel_rect keep = oriel_drag_snap(s, mid, 8);
    CHECK(memcmp(&mid, &keep, sizeof(mid)) == 0);

    oriel_session_destroy(s);
}

/* ---- workspace semantics ---------------------------------------------------- */

static void test_workspaces(void)
{
    oriel_session *s = oriel_session_new(ORIEL_BACKEND_NONE);
    oriel_session_set_workspace_count(s, 9);

    oriel_output_info oi = { .name = "t", .width = 800, .height = 600,
                             .id = 1, .primary = true };
    oriel_session_add_output(s, &oi);

    /* Two surfaces. */
    oriel_surface *a = oriel_session_add_surface(s, ORIEL_SURFACE_X11);
    oriel_surface *b = oriel_session_add_surface(s, ORIEL_SURFACE_X11);
    (void)a; (void)b;

    /* Default: workspace 0 visible. */
    CHECK(oriel_output_visible_workspace(oriel_session_first_output(s)) ==
          oriel_session_workspace(s, 0));

    /* Send b to workspace 3 (idx 3). */
    oriel_surface_set_workspace(b, oriel_session_workspace(s, 3));
    CHECK(oriel_surface_workspace(b) == oriel_session_workspace(s, 3));
    CHECK(oriel_surface_workspace(a) == oriel_session_workspace(s, 0));

    /* Workspace membership (oriel_workspace_*_surface used to be
     * declared stubs; roadmap rule: no stubs in public headers). */
    oriel_surface *c = oriel_session_add_surface(s, ORIEL_SURFACE_X11);
    oriel_surface_set_workspace(c, oriel_session_workspace(s, 3));
    oriel_workspace *ws0 = oriel_session_workspace(s, 0);
    oriel_workspace *ws3 = oriel_session_workspace(s, 3);
    CHECK(oriel_workspace_surface_count(ws0) == 1);
    CHECK(oriel_workspace_surface_count(ws3) == 2);
    CHECK(oriel_workspace_first_surface(ws3) == b);
    CHECK(oriel_workspace_next_surface(ws3, b) == c);
    CHECK(oriel_workspace_next_surface(ws3, c) == NULL);
    CHECK(oriel_workspace_first_surface(ws0) == a);
    CHECK(oriel_workspace_next_surface(ws0, a) == NULL);
    /* empty workspace: 0 count, no first surface */
    CHECK(oriel_workspace_surface_count(oriel_session_workspace(s, 8)) == 0);
    CHECK(oriel_workspace_first_surface(oriel_session_workspace(s, 8)) == NULL);

    /* Roadmap Phase 0: workspace index 0 must be addressable.  With
     * workspace 2 VISIBLE (not the default 0), sending to index 0
     * used to redirect to the current one (2); it must land on 0. */
    oriel_output_show_workspace(oriel_session_first_output(s),
                                oriel_session_workspace(s, 2));
    oriel_surface_set_workspace(b, oriel_session_workspace(s, 0));
    CHECK(oriel_surface_workspace(b) == oriel_session_workspace(s, 0));
    oriel_surface_set_workspace(b, oriel_session_workspace(s, 3));
    oriel_output_show_workspace(oriel_session_first_output(s),
                                oriel_session_workspace(s, 0));

    /* Switch the output to workspace 3: commit marks b's map dirty. */
    oriel_output_show_workspace(oriel_session_first_output(s),
                                oriel_session_workspace(s, 3));
    CHECK(oriel_output_visible_workspace(oriel_session_first_output(s)) ==
          oriel_session_workspace(s, 3));

    /* Back to 0. */
    oriel_output_show_workspace(oriel_session_first_output(s),
                                oriel_session_workspace(s, 0));
    CHECK(oriel_output_visible_workspace(oriel_session_first_output(s)) ==
          oriel_session_workspace(s, 0));

    /* The old 'ws=0 means current' contract is gone: index 0 is the
     * first workspace.  Out-of-range indices are rejected outright. */
    oriel_output_show_workspace(oriel_session_first_output(s),
                                oriel_session_workspace(s, 3));
    CHECK(!oriel_surface_set_workspace(a, oriel_session_workspace(s, 99)));
    CHECK(oriel_surface_workspace(a) == oriel_session_workspace(s, 0));   /* rejected, unchanged */
    oriel_surface_set_workspace(a, oriel_session_workspace(s, 3));
    CHECK(oriel_workspace_index(oriel_surface_workspace(a)) == 3);

    oriel_session_destroy(s);
}

/* ---- session arrange + damage ------------------------------------------------ */

/* Phase 1 (API.md §2.1): every public object embeds oriel_object.
 * Type identity, plus the destroy signals on the session-owned helpers
 * (notify center, seat) and the standalone ipc server: each fires
 * once, at destroy, while the object is still intact. */
static int obj_sig_notify, obj_sig_seat, obj_sig_ipc;

static int n_destroyed;

static void on_nc_destroyed2(oriel_listener *l, void *data)
{
    (void)l;
    /* the notification must arrive intact */
    CHECK(oriel_object_type_name(data) != NULL);
    CHECK(strcmp(oriel_object_type_name(data),
                 "oriel_notification") == 0);
    n_destroyed++;
}

static void on_nc_destroyed(oriel_listener *l, void *data)
{
    (void)l;
    obj_sig_notify =
        strcmp(oriel_object_type_name(data), "oriel_notify_center") == 0;
}
static void on_seat_destroyed(oriel_listener *l, void *data)
{
    (void)l;
    obj_sig_seat =
        strcmp(oriel_object_type_name(data), "oriel_seat") == 0;
}
static void on_ipc_destroyed(oriel_listener *l, void *data)
{
    (void)l;
    obj_sig_ipc =
        strcmp(oriel_object_type_name(data), "oriel_ipc_server") == 0;
}

static void test_object_base(void)
{
    oriel_session *s = oriel_session_new(ORIEL_BACKEND_NONE);
    oriel_surface *sf = oriel_session_add_surface(s, ORIEL_SURFACE_X11);
    oriel_output_info oi = { .name = "ob", .width = 640, .height = 480,
                             .id = 7, .primary = true };
    oriel_session_add_output(s, &oi);
    oriel_output *o = oriel_session_first_output(s);
    oriel_workspace *ws = oriel_session_workspace(s, 3);

    CHECK(strcmp(oriel_object_type_name(&s->obj), "oriel_session") == 0);
    CHECK(sf && strcmp(oriel_object_type_name(&sf->obj),
                       "oriel_surface") == 0);
    CHECK(o && strcmp(oriel_object_type_name(&o->obj),
                      "oriel_output") == 0);
    CHECK(ws && strcmp(oriel_object_type_name(&ws->obj),
                      "oriel_workspace") == 0);
    CHECK(oriel_object_type_name(NULL) == NULL);
    CHECK(oriel_notify_destroy_signal(NULL) == NULL);
    CHECK(oriel_seat_destroy_signal(NULL) == NULL);
    CHECK(oriel_ipc_destroy_signal(NULL) == NULL);
    CHECK(oriel_x11_destroy_signal(NULL) == NULL);

    oriel_notify_center *nc = oriel_notify_new(s);
    oriel_listener nl = { .notify = on_nc_destroyed };
    oriel_signal_add(oriel_notify_destroy_signal(nc), &nl);
    oriel_notify_destroy(nc);
    CHECK(obj_sig_notify == 1);
    /* no second destroy here: at depth 0 the first one already freed
     * the center -- touching it again is a use-after-free (§2.5) */

    oriel_seat *seat = oriel_seat_open(s);
    oriel_listener sl = { .notify = on_seat_destroyed };
    oriel_signal_add(oriel_seat_destroy_signal(seat), &sl);
    oriel_seat_close(seat);
    CHECK(obj_sig_seat == 1);

    oriel_ipc_server *srv = oriel_ipc_new(NULL, "objbase");
    CHECK(srv != NULL);
    oriel_listener il = { .notify = on_ipc_destroyed };
    oriel_signal_add(oriel_ipc_destroy_signal(srv), &il);
    oriel_ipc_destroy(srv);
    CHECK(obj_sig_ipc == 1);

    /* §2.1 notification objects: destroy signal on close and on
     * center teardown, exactly once each. */
    oriel_notify_center *nc2 = oriel_notify_new(s);
    CHECK(nc2 != NULL);
    uint32_t id = oriel_notify_submit(nc2, "app", "s1", "b1", "",
                                       ORIEL_NOTIFY_NORMAL, 5000, 0);
    CHECK(id != 0);
    oriel_notification *n1 = (oriel_notification *)oriel_notify_get(nc2, id);
    CHECK(n1 != NULL);
    n_destroyed = 0;
    static oriel_listener nl2;
    nl2.notify = on_nc_destroyed2;
    oriel_signal_add(oriel_notification_destroy_signal(n1), &nl2);
    oriel_notify_close(nc2, id);
    CHECK(n_destroyed == 1);   /* closed: fired once */
    oriel_notify_close(nc2, id);
    CHECK(n_destroyed == 1);   /* double close: no double fire */
    uint32_t id2 = oriel_notify_submit(nc2, "app", "s2", "b2", "",
                                        ORIEL_NOTIFY_NORMAL, 0 /* never */,
                                        0);
    oriel_notification *n2 = (oriel_notification *)oriel_notify_get(nc2, id2);
    CHECK(n2 != NULL);
    n_destroyed = 0;
    oriel_signal_add(oriel_notification_destroy_signal(n2), &nl2);
    oriel_notify_destroy(nc2);   /* center teardown fires it too */
    CHECK(n_destroyed == 1);

    oriel_session_destroy(s);
}

static void test_arrange_and_damage(void)
{
    oriel_session *s = oriel_session_new(ORIEL_BACKEND_NONE);
    oriel_output_info oi = { .name = "t", .width = 800, .height = 600,
                             .id = 1, .primary = true };
    oriel_session_add_output(s, &oi);

    for (int i = 0; i < 3; i++)
        oriel_session_add_surface(s, ORIEL_SURFACE_X11);

    /* Library default arrangement: master-stack over the output. */
    oriel_session_arrange(s);

    oriel_surface *sf = oriel_session_first_surface(s);
    const oriel_surface_info *si = oriel_surface_get_info(sf);
    CHECK(si->w > 0 && si->h > 0);
    CHECK(si->x >= 0 && si->y >= 0);

    /* Damage tracking. */
    oriel_pixel_buffer *buf = oriel_pixbuf_new(100, 100);
    int dx, dy, dw, dh;
    CHECK(oriel_pixbuf_get_damage(buf, &dx, &dy, &dw, &dh));   /* starts full */
    oriel_pixbuf_damage_clear(buf);
    CHECK(!oriel_pixbuf_get_damage(buf, NULL, NULL, NULL, NULL));
    oriel_fill_rect(buf, 0xff0000ff, 10, 20, 30, 40);
    CHECK(oriel_pixbuf_get_damage(buf, &dx, &dy, &dw, &dh));
    CHECK(dx == 10 && dy == 20 && dw == 30 && dh == 40);
    oriel_fill_rect(buf, 0xff0000ff, 60, 70, 30, 40);
    CHECK(oriel_pixbuf_get_damage(buf, &dx, &dy, &dw, &dh));
    /* merged bounding box: (10,20)..(90,100), clipped to 100x100 */
    CHECK(dx == 10 && dy == 20 && dw == 80 && dh == 80);
    oriel_pixbuf_destroy(buf);

    oriel_session_destroy(s);
}

/* ---- output-relative focus --------------------------------------------------- */

static void test_focus_at(void)
{
    oriel_session *s = oriel_session_new(ORIEL_BACKEND_NONE);
    oriel_output_info a = { .name = "left", .x = 0, .y = 0,
                            .width = 500, .height = 500, .id = 1,
                            .primary = true };
    oriel_output_info b = { .name = "right", .x = 500, .y = 0,
                           .width = 500, .height = 500, .id = 2 };
    oriel_session_add_output(s, &a);
    oriel_session_add_output(s, &b);
    /* Right output shows workspace 1. */
    oriel_output *ob = oriel_session_find_output(s, 2);
    oriel_output_show_workspace(ob, oriel_session_workspace(s, 1));

    oriel_surface *w1 = oriel_session_add_surface(s, ORIEL_SURFACE_X11);  /* ws0 */
    oriel_surface *w2 = oriel_session_add_surface(s, ORIEL_SURFACE_X11);
    oriel_surface *w3 = oriel_session_add_surface(s, ORIEL_SURFACE_X11);
    oriel_surface_set_workspace(w2, oriel_session_workspace(s, 1));   /* right output's ws */
    oriel_surface_set_workspace(w3, oriel_session_workspace(s, 1));

    /* focus_at on the left output: only w1 qualifies (ws 0). */
    oriel_surface *f = oriel_session_focus_at(s, 10, 10);
    CHECK(f == w1);
    /* focus_at on the right output: top of focus order among w2, w3. */
    f = oriel_session_focus_at(s, 900, 10);
    CHECK(f == w3 || f == w2);
    CHECK(f != w1);

    /* Cycling on the right output only touches that output's windows. */
    oriel_surface *c = oriel_session_focus_cycle_at(s, 900, 10, +1);
    CHECK(c == w2 || c == w3);
    CHECK(c != w1);
    /* After focusing c, focus_at returns it (tail of focus order). */
    f = oriel_session_focus_at(s, 900, 10);
    CHECK(f == c);

    oriel_session_destroy(s);
}

/* ---- notification center ------------------------------------------------------ */

/* Event recorder for the notify tests: counts ADD/UPDATE/REMOVE and
 * remembers the last notification payload. */
static struct {
    int     add, update, remove;
    uint32_t last_id;
    uint32_t last_reason;
    char    last_summary[64];
} g_notify_rec;

static bool notify_recorder(oriel_session *s, const oriel_event *ev, void *ud)
{
    ORIEL_UNUSED(s); ORIEL_UNUSED(ud);
    switch (ev->type) {
    case ORIEL_EV_NOTIFY_ADD:
    case ORIEL_EV_NOTIFY_UPDATE:
        if (ev->type == ORIEL_EV_NOTIFY_ADD) g_notify_rec.add++;
        else g_notify_rec.update++;
        g_notify_rec.last_id = ev->u.notify.n->id;
        snprintf(g_notify_rec.last_summary,
                 sizeof(g_notify_rec.last_summary), "%s",
                 ev->u.notify.n->summary);
        break;
    case ORIEL_EV_NOTIFY_REMOVE:
        g_notify_rec.remove++;
        g_notify_rec.last_reason = ev->u.notify.reason;
        break;
    default:
        break;
    }
    return false;
}

static void test_notify_center(void)
{
    memset(&g_notify_rec, 0, sizeof(g_notify_rec));
    oriel_session *s = oriel_session_new(ORIEL_BACKEND_NONE);
    oriel_session_add_listener(s, notify_recorder, NULL);

    oriel_notify_center *nc = oriel_notify_new(s);
    CHECK(nc != NULL);
    CHECK(oriel_notify_count(nc) == 0);

    /* Submit: id 1, defaults filled in. */
    uint32_t id = oriel_notify_submit(nc, "app", "hello", "body", "icon",
                                      ORIEL_NOTIFY_NORMAL, -1, 0);
    CHECK(id == 1);
    CHECK(g_notify_rec.add == 1);
    CHECK(g_notify_rec.last_id == 1);
    CHECK(strcmp(g_notify_rec.last_summary, "hello") == 0);
    const oriel_notification *n = oriel_notify_get(nc, 1);
    CHECK(n != NULL);
    CHECK(strcmp(n->app_name, "app") == 0);
    CHECK(strcmp(n->body, "body") == 0);
    CHECK(n->expire_ms == 5000);       /* -1 -> default */
    CHECK(oriel_notify_count(nc) == 1);

    /* Replace: same id re-used, UPDATE (not ADD), content refreshed. */
    uint32_t id2 = oriel_notify_submit(nc, "app", "hello again", NULL, NULL,
                                       ORIEL_NOTIFY_CRITICAL, 0, id);
    CHECK(id2 == id);
    CHECK(g_notify_rec.update == 1 && g_notify_rec.add == 1);
    n = oriel_notify_get(nc, id);
    CHECK(n && strcmp(n->summary, "hello again") == 0);
    CHECK(n->urgency == ORIEL_NOTIFY_CRITICAL);
    CHECK(n->expire_ms == 0);          /* sticky */

    /* Replace a nonexistent id: fresh notification. */
    id2 = oriel_notify_submit(nc, "app", "fresh", NULL, NULL,
                              ORIEL_NOTIFY_LOW, -1, 999);
    CHECK(id2 == 2 && id2 != id);
    CHECK(g_notify_rec.add == 2);
    CHECK(oriel_notify_count(nc) == 2);

    /* Iteration: oldest first, two entries. */
    const oriel_notification *a = oriel_notify_first(nc);
    CHECK(a && a->id == 1);
    const oriel_notification *b = oriel_notify_next(nc, a);
    CHECK(b && b->id == 2);
    CHECK(oriel_notify_next(nc, b) == NULL);

    /* Explicit close: REMOVE with reason 0 (closed). */
    oriel_notify_close(nc, 2);
    CHECK(g_notify_rec.remove == 1);
    CHECK(g_notify_rec.last_reason == 0);
    CHECK(oriel_notify_count(nc) == 1);
    oriel_notify_close(nc, 2);   /* idempotent */
    CHECK(g_notify_rec.remove == 1);
    CHECK(oriel_notify_get(nc, 2) == NULL);

    /* Expiry: submit with 100 ms, pump the loop until the timer scan
     * fires (250 ms period) — REMOVE with reason 1 (expired). */
    oriel_notify_submit(nc, "app", "temp", NULL, NULL,
                        ORIEL_NOTIFY_NORMAL, 100, 0);
    CHECK(oriel_notify_count(nc) == 2);
    struct timespec ts = { .tv_nsec = 400 * 1000 * 1000 };
    nanosleep(&ts, NULL);
    oriel_loop_poll_once(oriel_session_loop(s));
    CHECK(g_notify_rec.remove == 2);
    CHECK(g_notify_rec.last_reason == 1);
    CHECK(oriel_notify_count(nc) == 1);

    /* Sticky never expires. */
    oriel_notify_submit(nc, "app", "stay", NULL, NULL, ORIEL_NOTIFY_NORMAL,
                        0, 0);
    nanosleep(&ts, NULL);
    oriel_loop_poll_once(oriel_session_loop(s));
    CHECK(oriel_notify_count(nc) == 2);   /* stay + hello-again(sticky) */

    /* Bad input: empty summary is rejected. */
    CHECK(oriel_notify_submit(nc, "app", "", NULL, NULL,
                              ORIEL_NOTIFY_NORMAL, -1, 0) == 0);

    /* IPC helper: "notify <summary>" -> "ok <id>". */
    oriel_buffer rbuf;
    oriel_buffer_init(&rbuf);
    CHECK(oriel_notify_ipc("notify from ipc", &rbuf, nc) == 0);
    CHECK(rbuf.len >= 4 && strncmp(rbuf.data, "ok ", 3) == 0);
    oriel_buffer_free(&rbuf);
    CHECK(g_notify_rec.add == 5);   /* hello, fresh, temp, stay + ipc */

    oriel_notify_destroy(nc);
    oriel_session_destroy(s);
}

/* ---- event names (new types are named) ---------------------------------------- */

/* API.md §3.1: loop watch ids are per-loop.  The global counter
 * leaked ids across unrelated loops (a watch added to a second loop
 * started where the first left off). */
#include <poll.h>

static void on_noop_fd(int fd, uint32_t revents, void *ud)
{
    (void)fd; (void)revents; (void)ud;
}

static void test_two_loops(void)
{
    oriel_loop *a = oriel_loop_new();
    oriel_loop *b = oriel_loop_new();
    CHECK(a && b);
    if (!a || !b) return;

    int pfd[2];
    if (pipe(pfd) < 0) { CHECK(false); return; }

    uint32_t a1 = oriel_loop_watch_fd(a, pfd[0], POLLIN, on_noop_fd, NULL);
    uint32_t a2 = oriel_loop_watch_fd(a, pfd[1], POLLIN, on_noop_fd, NULL);
    uint32_t b1 = oriel_loop_watch_fd(b, pfd[0], POLLIN, on_noop_fd, NULL);

    /* each loop counts from 1: b's first id is 1, not a's leftover */
    CHECK(a1 == 1);
    CHECK(a2 == 2);
    CHECK(b1 == 1);

    /* both loops work: write, poll each, both deliver */
    char ch = 'x';
    CHECK(write(pfd[1], &ch, 1) == 1);
    oriel_loop_poll_once(a);
    oriel_loop_poll_once(b);

    oriel_loop_unwatch_fd(a, a1);
    oriel_loop_unwatch_fd(a, a2);
    oriel_loop_unwatch_fd(b, b1);
    close(pfd[0]);
    close(pfd[1]);
    oriel_loop_destroy(a);
    oriel_loop_destroy(b);
}

/* Fixed-limit removal: the IPC server used to cap at 16 clients
 * ("too many clients; rejecting").  Twenty clients connect, every one
 * is served. */
#include "oriel/ipc.h"
#include <sys/socket.h>
#include <sys/un.h>

static int ipc20_handled;
static int on_ipc20_msg(const char *payload, oriel_buffer *resp, void *ud)
{
    (void)payload; (void)ud;
    ipc20_handled++;
    oriel_buffer_append(resp, "ok", 2);
    return 0;
}

static void test_ipc_twenty_clients(void)
{
    oriel_ipc_server *srv = oriel_ipc_new("/tmp/oriel-test-20.sock", "t20");
    CHECK(srv != NULL);
    if (!srv) return;
    oriel_ipc_set_handler(srv, on_ipc20_msg, NULL);
    oriel_session *s = oriel_session_new(ORIEL_BACKEND_NONE);
    oriel_loop *loop = oriel_session_loop(s);
    CHECK(oriel_ipc_attach(srv, loop));

    int fds[20];
    int connected = 0;
    for (int i = 0; i < 20; i++) {
        fds[i] = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
        if (fds[i] < 0) break;
        struct sockaddr_un addr = {0};
        addr.sun_family = AF_UNIX;
        snprintf(addr.sun_path, sizeof(addr.sun_path), "/tmp/oriel-test-20.sock");
        if (connect(fds[i], (struct sockaddr *)&addr, sizeof(addr)) == 0)
            connected++;
        else {
            close(fds[i]);
            fds[i] = -1;
        }
    }
    CHECK(connected == 20);

    for (int i = 0; i < 20; i++) {
        if (fds[i] < 0) continue;
        if (write(fds[i], "ping\n", 5) < 0) { CHECK(false); }
    }
    for (int i = 0; i < 200 && ipc20_handled < 20; i++) {
        oriel_loop_poll_once(loop);
        usleep(10000);
    }
    CHECK(ipc20_handled == 20);

    /* one round trip really is a round trip (the reply may need one
     * more pump to be readable) */
    char buf[64];
    ssize_t n = -1;
    for (int i = 0; i < 100; i++) {
        n = read(fds[0], buf, sizeof(buf) - 1);
        if (n >= 0) break;
        oriel_loop_poll_once(loop);
        usleep(10000);
    }
    if (n > 0) buf[n] = 0;
    /* line framing replies with the payload + '\n' */
    CHECK(n == 3 && memcmp(buf, "ok\n", 3) == 0);

    for (int i = 0; i < 20; i++)
        if (fds[i] >= 0) close(fds[i]);
    oriel_ipc_destroy(srv);
    oriel_session_destroy(s);
    unlink("/tmp/oriel-test-20.sock");
}

/* Fixed-limit removal: the outputs rebuild snapshot (and the visible
 * workspace memory) used to cap at 16 outputs, silently dropping the
 * rest.  The session carries 20. */
static void test_twenty_outputs(void)
{
    oriel_session *s = oriel_session_new(ORIEL_BACKEND_NONE);
    for (int i = 0; i < 20; i++) {
        oriel_output_info oi = {0};
        snprintf(oi.name, sizeof(oi.name), "out%d", i);
        oi.id = (uint32_t)(i + 1);
        oi.width = 640;
        oi.height = 480;
        oi.primary = (i == 0);
        CHECK(oriel_session_add_output(s, &oi));
    }
    CHECK(oriel_session_output_count(s) == 20);
    int n = 0;
    for (oriel_output *o = oriel_session_first_output(s); o;
         o = oriel_session_next_output(s, o))
        n++;
    CHECK(n == 20);
    /* every output addresses its own workspace view */
    oriel_output *last = oriel_session_first_output(s);
    while (last && oriel_session_next_output(s, last))
        last = oriel_session_next_output(s, last);
    CHECK(last && oriel_output_visible_workspace(last) ==
                 oriel_session_workspace(s, 0));
    oriel_session_destroy(s);
}

/* §6: A WORKSPACE IS VISIBLE ON AT MOST ONE OUTPUT.  Showing it on B
 * hides it on A (A falls back to its default view), and an unassigned
 * member surface's output FOLLOWS the workspace's screen. */
static int m_out_ws_ev, m_surf_output_ev;
static bool m_on_event(oriel_session *s, const oriel_event *ev, void *ud)
{
    (void)s; (void)ud;
    if (ev->type == ORIEL_EV_OUTPUT_WORKSPACE) m_out_ws_ev++;
    if (ev->type == ORIEL_EV_SURFACE_OUTPUT) m_surf_output_ev++;
    return false;
}

static void test_membership_invariant(void)
{
    oriel_session *s = oriel_session_new(ORIEL_BACKEND_NONE);
    oriel_output_info oia = { .name = "A", .id = 1, .width = 100,
                              .height = 100, .primary = true };
    oriel_output_info oib = { .name = "B", .id = 2, .width = 100,
                              .height = 100, .x = 100 };
    oriel_output *A = oriel_session_add_output(s, &oia);
    oriel_output *B = oriel_session_add_output(s, &oib);
    CHECK(A && B);
    oriel_session_add_listener(s, m_on_event, NULL);
    oriel_workspace *ws3 = oriel_session_workspace(s, 3);
    CHECK(ws3 != NULL);

    /* invisible until shown */
    CHECK(oriel_workspace_visible_on(ws3) == NULL);
    CHECK(oriel_output_show_workspace(A, ws3));
    CHECK(oriel_workspace_visible_on(ws3) == A);
    CHECK(oriel_output_visible_workspace(A) == ws3);
    CHECK(!oriel_output_show_workspace(NULL, ws3));   /* NULL output */
    CHECK(!oriel_output_show_workspace(A, NULL));      /* NULL ws */

    /* THE INVARIANT: stealing to B hides it on A */
    CHECK(oriel_output_show_workspace(B, ws3));
    CHECK(oriel_workspace_visible_on(ws3) == B);
    CHECK(oriel_workspace_index(oriel_output_visible_workspace(A)) == 0);
    CHECK(oriel_workspace_visible_on(ws3) != A);

    /* an unassigned member follows its workspace's screen */
    oriel_surface *sf = oriel_session_add_surface(s, ORIEL_SURFACE_X11);
    CHECK(oriel_surface_set_workspace(sf, ws3));
    CHECK(oriel_output_id(oriel_surface_output(sf)) == 2);   /* B */
    CHECK(oriel_output_show_workspace(A, ws3));             /* steal back */
    CHECK(oriel_output_id(oriel_surface_output(sf)) == 1);  /* A */

    /* the events fired along the way */
    CHECK(m_out_ws_ev == 5);   /* A(3); B(3)+A(0); A(3)+B(0) */
    CHECK(m_surf_output_ev >= 1);    /* the member followed */
    oriel_session_destroy(s);
}

/* §1.4 + §1.5 (error returns): the arrange tile tables used to be
 * [64] stack arrays -- the 65th tiled window was silently skipped --
 * and arrange/set_geometry were void.  65 surfaces must all get a
 * tile, the error returns must say so, and caller-sized pixbuf
 * allocations must be checked, not abort. */
/* §7: custom layouts register per session (no global registry),
 * duplicates are rejected, built-ins still resolve. */
static size_t unit_arrange(oriel_layout_surf *s, size_t n,
                           const oriel_layout_params *p, oriel_rect a,
                           oriel_tile *t, size_t mt)
{
    (void)s; (void)p; (void)a;
    if (!t || mt < n) return n;
    return n;
}
static const oriel_layout_impl unit_layout = { .name = "unit-test",
                                               .arrange = unit_arrange };

/* §6.1: chrome rules -- reserved edges shrink the arrange area, and
 * sticky windows leave workspace scoping (workspace NULL, visible on
 * every workspace of the output, never tiled as members). */
static void test_chrome_rules(void)
{
    oriel_session *s = oriel_session_new(ORIEL_BACKEND_NONE);
    oriel_output_info oi = { .name = "c", .id = 1, .width = 800,
                             .height = 600, .primary = true };
    oriel_output *o = oriel_session_add_output(s, &oi);
    CHECK(o != NULL);

    /* no reservation yet: tiles fill the output */
    oriel_surface *a = oriel_session_add_surface(s, ORIEL_SURFACE_X11);
    CHECK(oriel_session_arrange(s));
    const oriel_surface_info *ia = oriel_surface_get_info(a);
    CHECK(ia && ia->y == 0 && ia->h == 600);

    /* a 30px top panel edge: tiles start below it */
    CHECK(oriel_output_set_reserved(o, 30, 0, 0, 0));
    ia = oriel_surface_get_info(a);
    CHECK(ia && ia->y == 30 && ia->h == 570);
    oriel_output_reserved r = oriel_output_get_reserved(o);
    CHECK(r.top == 30 && r.bottom == 0 && r.left == 0 && r.right == 0);
    CHECK(!oriel_output_set_reserved(NULL, 1, 1, 1, 1));

    /* sticky: no workspace membership, visible across workspaces */
    oriel_surface *b = oriel_session_add_surface(s, ORIEL_SURFACE_X11);
    CHECK(oriel_surface_set_sticky(b, ORIEL_REQUEST_ON));
    CHECK(oriel_surface_workspace(b) == NULL);   /* §6.1: NULL */
    CHECK(oriel_surface_get_info(b) && oriel_surface_get_info(b)->sticky);
    oriel_output_show_workspace(o, oriel_session_workspace(s, 1));
    CHECK(oriel_surface_get_info(b) != NULL);   /* still alive */
    /* sticky is NOT a workspace member: arrange must skip it even
     * when its (former) workspace is visible */
    oriel_output_show_workspace(o, oriel_session_workspace(s, 0));
    CHECK(oriel_session_arrange(s));
    ia = oriel_surface_get_info(a);
    CHECK(ia && ia->h == 570);   /* a alone tiles the reserved area */

    /* unstick: back to workspace 0 membership */
    CHECK(oriel_surface_set_sticky(b, ORIEL_REQUEST_OFF));
    CHECK(oriel_surface_workspace(b) == oriel_session_workspace(s, 0));
    oriel_session_destroy(s);
}

static void test_layout_registration(void)
{
    oriel_session *s = oriel_session_new(ORIEL_BACKEND_NONE);
    CHECK(s != NULL);
    CHECK(oriel_session_register_layout(s, &unit_layout));
    CHECK(!oriel_session_register_layout(s, &unit_layout));  /* dup */
    CHECK(oriel_session_layout(s, "unit-test") == &unit_layout);
    CHECK(oriel_session_layout(s, "deck") == NULL);   /* NOT global */
    oriel_session *s2 = oriel_session_new(ORIEL_BACKEND_NONE);
    CHECK(s2 != NULL);
    CHECK(oriel_session_layout(s2, "unit-test") == NULL);   /* per session */
    CHECK(oriel_session_layout(s, "master-stack") != NULL);
    CHECK(oriel_session_layout(s, "bogus") == NULL);
    CHECK(!oriel_session_register_layout(NULL, &unit_layout));
    oriel_session_destroy(s2);
    oriel_session_destroy(s);
}

/* Fixed-limit removal: the old cands[64] stack array silently hid
 * the 65th+ focusable surface from Alt-Tab cycling.  70 windows:
 * forward from the tail wraps to the FIRST, backward lands on the
 * one before the tail -- both below would have been outside the
 * old 64-cap's reach. */
static void test_focus_cycle_no_cap(void)
{
    oriel_session *s = oriel_session_new(ORIEL_BACKEND_NONE);
    oriel_output_info oi = { .name = "fc", .width = 800, .height = 600,
                            .id = 1, .primary = true };
    CHECK(oriel_session_add_output(s, &oi));

    oriel_surface *w[70] = {0};
    for (int i = 0; i < 70; i++)
        w[i] = oriel_session_add_surface(s, ORIEL_SURFACE_X11);
    CHECK(oriel_session_arrange(s));

    /* focus_at first to bring the tail of focus order into being */
    oriel_surface *f = oriel_session_focus_at(s, 10, 10);
    CHECK(f != NULL);

    /* Backward from the initial tail (w[69]): w[68 -- past the old
     * 64-cap, which hid everything after the 64th focusable window.
     * Focusing then re-tails w[68], so the NEXT backward takes the
     * element before it, w[69] (the same oscillation the old array
     * code had: focus order moves on focus, by design).  Forward
     * from a tail wraps to the head of the list, w[0]. */
    oriel_surface *c = oriel_session_focus_cycle_at(s, 10, 10, -1);
    CHECK(c == w[68]);
    c = oriel_session_focus_cycle_at(s, 10, 10, -1);
    CHECK(c == w[69]);
    c = oriel_session_focus_cycle_at(s, 10, 10, +1);
    CHECK(c == w[0]);

    oriel_session_destroy(s);
}

static void test_error_returns(void)
{
    oriel_session *s = oriel_session_new(ORIEL_BACKEND_NONE);
    oriel_output_info oi = { .name = "er", .width = 800, .height = 600,
                             .id = 1, .primary = true };
    CHECK(oriel_session_add_output(s, &oi));

    CHECK(oriel_session_arrange(s));   /* empty session is fine */

    oriel_surface *last = NULL;
    for (int i = 0; i < 65; i++)
        last = oriel_session_add_surface(s, ORIEL_SURFACE_X11);
    CHECK(last != NULL);
    CHECK(oriel_session_arrange(s));
    /* the 65th window used to be skipped: it must have a real tile */
    const oriel_surface_info *si = oriel_surface_get_info(last);
    CHECK(si && si->w > 0 && si->h > 0);

    /* set_geometry reports: live surface yes, junk no */
    CHECK(oriel_surface_set_geometry(s, last, 1, 2, 30, 40));
    CHECK(!oriel_surface_set_geometry(NULL, last, 0, 0, 1, 1));
    CHECK(!oriel_surface_set_geometry(s, NULL, 0, 0, 1, 1));

    /* the layout engine's own tables: 65 BSP windows all get tiles
     * (the leaves table used to be a [64] stack array) */
    {
        oriel_layout_surf ls[65] = {0};
        oriel_tile lt[65];
        for (int i = 0; i < 65; i++) {
            ls[i].id = (uint32_t)i + 1;
            ls[i].cur.w = 100;
            ls[i].cur.h = 100;
        }
        oriel_layout_params lp = { .kind = ORIEL_LAYOUT_BSP,
                                   .mfact = 0.55f, .nmaster = 1 };
        oriel_rect area = { 0, 0, 800, 600 };
        size_t placed = oriel_layout_arrange(ls, 65, &lp, area, lt);
        CHECK(placed == 65);
        int tiled = 0;
        for (size_t i = 0; i < placed; i++)
            if (lt[i].tiled && lt[i].rect.w > 0 && lt[i].rect.h > 0)
                tiled++;
        CHECK(tiled == 65);
    }

    /* caller-sized allocations are checked, never abort */
    CHECK(oriel_pixbuf_new(0, 5) == NULL);
    CHECK(oriel_pixbuf_new(5, -3) == NULL);
    CHECK(oriel_pixbuf_new(1 << 28, 1 << 28) == NULL);   /* 2^60 bytes */
    oriel_pixel_buffer *pb = oriel_pixbuf_new(4, 4);
    CHECK(pb != NULL);
    oriel_pixbuf_destroy(pb);

    oriel_session_destroy(s);
}

static void test_event_names(void)
{
    /* Pure header/impl introspection, no backend needed. */
    CHECK(strcmp(oriel_event_type_name(ORIEL_EV_NOTIFY_ADD), "notify-add") == 0);
    CHECK(strcmp(oriel_event_type_name(ORIEL_EV_NOTIFY_UPDATE), "notify-update") == 0);
    CHECK(strcmp(oriel_event_type_name(ORIEL_EV_NOTIFY_REMOVE), "notify-remove") == 0);
    CHECK(strcmp(oriel_event_type_name(ORIEL_EV_DND_ENTER), "dnd-enter") == 0);
    CHECK(strcmp(oriel_event_type_name(ORIEL_EV_DND_POSITION), "dnd-position") == 0);
    CHECK(strcmp(oriel_event_type_name(ORIEL_EV_DND_LEAVE), "dnd-leave") == 0);
    CHECK(strcmp(oriel_event_type_name(ORIEL_EV_DND_DROP), "dnd-drop") == 0);
    CHECK(strcmp(oriel_event_type_name(ORIEL_EV_DND_DATA), "dnd-data") == 0);
    CHECK(strcmp(oriel_event_type_name(ORIEL_EV_DND_STATUS), "dnd-status") == 0);
    CHECK(strcmp(oriel_event_type_name(ORIEL_EV_DND_FINISHED), "dnd-finished") == 0);
}

/* ---- embedded font (v0.5) ---------------------------------------------------- */

static void test_font(void)
{
    /* Metrics: 6 px advance per glyph, 7 px tall. */
    CHECK(oriel_text_width("") == 0);
    CHECK(oriel_text_width("A") == 6);
    CHECK(oriel_text_width("Hello") == 30);
    CHECK(oriel_text_width_scaled("Hi", 2) == 24);
    CHECK(oriel_text_height() == 7);

    /* Render 'I' and probe pixels: the glyph has lit pixels inside its
     * cell, the 1-px gap column right of it and the row below the 7-px
     * cell stay background. */
    oriel_pixel_buffer *pb = oriel_pixbuf_new(32, 16);
    oriel_clear(pb, 0);
    oriel_color fg = 0x00FFFFFF;
    oriel_draw_text(pb, fg, 2, 2, "I");
    int lit = 0;
    for (int y = 2; y < 9; y++)
        for (int x = 2; x < 7; x++)
            if (((uint32_t *)pb->pixels)[y * 32 + x] != 0)
                lit++;
    CHECK(lit > 0);
    bool gap_clean = true;
    for (int y = 2; y < 9; y++)
        if (((uint32_t *)pb->pixels)[y * 32 + 7] != 0)
            gap_clean = false;
    CHECK(gap_clean);
    /* Pen advance: successive draws compose a line. */
    int cur = oriel_draw_text(pb, fg, 2, 2, "A");
    CHECK(cur == 2 + 6);
    cur = oriel_draw_text(pb, fg, cur, 2, "B");
    CHECK(cur == 2 + 12);
    oriel_pixbuf_destroy(pb);

    /* Scale 2: each font pixel is a 2x2 block whose origin is at an
     * even (x,y) — so every lit pixel at an even origin has its three
     * block partners lit, and no pixel exists beyond origin*2+1. */
    oriel_pixel_buffer *pb2 = oriel_pixbuf_new(32, 32);
    oriel_clear(pb2, 0);
    oriel_draw_text_scaled(pb2, 0x00FFFFFF, 0, 0, "T", 2);
    bool blocks = true;
    for (int y = 0; y < 16; y++)
        for (int x = 0; x < 16; x++)
            if (((uint32_t *)pb2->pixels)[y * 32 + x] != 0) {
                if (x % 2 == 0 && y % 2 == 0) {   /* block origin */
                    if (x + 1 < 16 &&
                        ((uint32_t *)pb2->pixels)[y * 32 + x + 1] == 0)
                        blocks = false;
                    if (y + 1 < 16 &&
                        ((uint32_t *)pb2->pixels)[(y + 1) * 32 + x] == 0)
                        blocks = false;
                    if (x + 1 < 16 && y + 1 < 16 &&
                        ((uint32_t *)pb2->pixels)[(y + 1) * 32 + x + 1] == 0)
                        blocks = false;
                } else if (x % 2 == 1 || y % 2 == 1) {
                    /* Non-origin lit pixel: it must belong to a block
                     * whose origin (x&~1, y&~1) is lit. */
                    if (((uint32_t *)pb2->pixels)[(y & ~1) * 32 + (x & ~1)] == 0)
                        blocks = false;
                }
            }
    CHECK(blocks);
    oriel_pixbuf_destroy(pb2);
}

/* ---- gamma temperature ramps (v0.5) ------------------------------------------ */

static void test_gamma_ramps(void)
{
    uint16_t r[256], g[256], b[256];

    /* Neutral 6500K: linear identity, full scale (i*257 == i/255*65535). */
    oriel_gamma_temperature(r, g, b, 256, 6500, 1.0f);
    CHECK(r[0] == 0 && g[0] == 0 && b[0] == 0);
    CHECK(r[255] == 65535 && g[255] == 65535 && b[255] == 65535);
    bool lin = true;
    for (int i = 0; i < 256; i++)
        if (r[i] != (uint16_t)(i * 257) || g[i] != (uint16_t)(i * 257) ||
            b[i] != (uint16_t)(i * 257))
            { lin = false; break; }
    CHECK(lin);

    /* Warm 3000K: blue channel noticeably below neutral at the top. */
    oriel_gamma_temperature(r, g, b, 256, 3000, 1.0f);
    CHECK(r[255] == 65535);
    CHECK(b[255] < 60000);

    /* Monotonicity: every channel rises. */
    bool mono = true;
    for (int i = 1; i < 256; i++)
        if (r[i] < r[i - 1] || g[i] < g[i - 1] || b[i] < b[i - 1])
            { mono = false; break; }
    CHECK(mono);

    /* Brightness 0.5 halves the top (within rounding). */
    oriel_gamma_temperature(r, g, b, 256, 6500, 0.5f);
    CHECK(g[255] >= 32700 && g[255] <= 32800);
}

/* ---- seat degradation (v0.5) -------------------------------------------------- */

static void test_seat_none(void)
{
    /* No XDG_SESSION_ID, no controlling VT in a test process: the seat
     * must open in NONE mode and never block or crash. */
    unsetenv("XDG_SESSION_ID");
    oriel_session *s = oriel_session_new(ORIEL_BACKEND_NONE);
    oriel_seat *seat = oriel_seat_open(s);
    CHECK(seat != NULL);
    CHECK(oriel_seat_get_mode(seat) == ORIEL_SEAT_NONE);
    CHECK(strcmp(oriel_seat_mode_name(seat), "none") == 0);
    CHECK(oriel_seat_vt(seat) == -1);
    CHECK(oriel_seat_fd(seat) == -1);
    /* All operations are safe no-ops. */
    CHECK(oriel_seat_switch_vt(seat, 2) == false);
    oriel_seat_ack_vt_switch(seat, true);
    oriel_seat_poll(seat);
    oriel_seat_close(seat);
    oriel_session_destroy(s);
}

/* Roadmap Phase 0: 'VT switching cannot hang when the app ignores
 * it'.  With the fake VT console (tests/fakevt's ioctl interposer),
 * a switch raises the kernel-style release request; the DE in the
 * child NEVER answers it (no oriel_seat_ack_vt_switch call).  The
 * seat's auto-ack must complete the switch anyway -- observed as
 * reldisp:1 in the probe log -- and the child must terminate (the
 * alarm watchdog proves it never blocked). */
static void test_vt_no_hang(void)
{
    char log[96];
    snprintf(log, sizeof(log), "/tmp/oriel-vt-nohang-%ld", (long)getpid());
    unlink(log);

    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        setenv("LD_PRELOAD", "tests/fakevt/fake_vt.so", 1);
        setenv("ORIEL_VT_PROBE_LOG", log, 1);
        unsetenv("XDG_SESSION_ID");
        unsetenv("ORIEL_SEAT_NO_VT");
        char self[512];
        ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
        if (n <= 0)
            _exit(126);
        self[n] = '\0';
        char *av[] = { self, "--vt-nohang-child", NULL };
        execv(self, av);
        _exit(127);
    }
    int st = 0;
    bool done = false;
    for (int i = 0; i < 600; i++) {
        if (waitpid(pid, &st, WNOHANG) == pid) { done = true; break; }
        usleep(10000);
    }
    if (!done) {
        kill(pid, SIGKILL);
        waitpid(pid, &st, 0);
        CHECK(false);   /* HUNG: the switch never completed */
        unlink(log);
        return;
    }
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);

    char buf[512] = { 0 };
    FILE *f = fopen(log, "r");
    if (f) {
        size_t rd = fread(buf, 1, sizeof(buf) - 1, f);
        buf[rd] = '\0';
        fclose(f);
    }
    CHECK(strstr(buf, "activate:2") != NULL);   /* the switch request */
    CHECK(strstr(buf, "reldisp:1") != NULL);    /* auto-ack answered it */
    unlink(log);
}

/* audit C2: the VT auto-ack must fire from the LOOP.  The original
 * auto-ack lived in oriel_seat_poll -- which no production DE ever
 * calls; a loop-driven DE ignoring VT events wedged the console
 * forever.  The child never calls oriel_seat_poll and never answers. */
static void test_vt_loop_no_hang(void)
{
    char log[96];
    snprintf(log, sizeof(log), "/tmp/oriel-vt-loop-nohang-%ld",
             (long)getpid());
    unlink(log);

    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        setenv("LD_PRELOAD", "tests/fakevt/fake_vt.so", 1);
        setenv("ORIEL_VT_PROBE_LOG", log, 1);
        unsetenv("XDG_SESSION_ID");
        unsetenv("ORIEL_SEAT_NO_VT");
        char self[512];
        ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
        if (n <= 0)
            _exit(126);
        self[n] = '\0';
        char *av[] = { self, "--vt-loop-nohang-child", NULL };
        execv(self, av);
        _exit(127);
    }
    int st = 0;
    bool done = false;
    for (int i = 0; i < 900; i++) {
        if (waitpid(pid, &st, WNOHANG) == pid) { done = true; break; }
        usleep(10000);
    }
    if (!done) {
        kill(pid, SIGKILL);
        waitpid(pid, &st, 0);
        CHECK(false);   /* HUNG: the switch never completed */
        unlink(log);
        return;
    }
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);

    char buf[512] = { 0 };
    FILE *f = fopen(log, "r");
    if (f) {
        size_t rd = fread(buf, 1, sizeof(buf) - 1, f);
        buf[rd] = '\0';
        fclose(f);
    }
    CHECK(strstr(buf, "activate:2") != NULL);   /* the switch request */
    CHECK(strstr(buf, "reldisp:1") != NULL);    /* the loop auto-acked */
    unlink(log);
}

/* Roadmap Phase 0: removing an output moves its surfaces to a
 * remaining output.  The old remove_output just unlinked the output:
 * its surfaces resolved to nothing -- invisible forever and never
 * tiled again. */
static void test_output_removal_moves_surfaces(void)
{
    oriel_session *s = oriel_session_new(ORIEL_BACKEND_NONE);
    oriel_session_set_workspace_count(s, 9);

    oriel_output_info a = { .name = "A", .x = 0, .y = 0,
                            .width = 100, .height = 100, .id = 1,
                            .primary = true };
    oriel_output_info b = { .name = "B", .x = 100, .y = 0,
                            .width = 100, .height = 100, .id = 2 };
    oriel_session_add_output(s, &a);
    oriel_session_add_output(s, &b);

    oriel_surface *w1 = oriel_session_add_surface(s, ORIEL_SURFACE_X11);
    oriel_surface_set_geometry(s, w1, 110, 10, 50, 50);
    oriel_session_commit(s);
    oriel_session_arrange(s);            /* auto-assigns w1 to B */
    CHECK(oriel_output_id(oriel_surface_output(w1)) == 2);

    oriel_surface *w2 = oriel_session_add_surface(s, ORIEL_SURFACE_X11);
    oriel_surface_set_geometry(s, w2, 10, 10, 50, 50);
    oriel_session_commit(s);
    oriel_surface_set_output(w2, oriel_session_find_output(s, 2));  /* explicitly on B */

    /* Remove B: both surfaces move to the remaining output A. */
    oriel_output *ob = oriel_session_find_output(s, 2);
    CHECK(ob != NULL);
    oriel_session_remove_output(s, ob);
    CHECK(oriel_output_id(oriel_surface_output(w1)) == 1);
    CHECK(oriel_output_id(oriel_surface_output(w2)) == 1);
    CHECK(w1->visible);                  /* commit applied the move */

    /* And A tiles them. */
    oriel_session_arrange(s);
    const oriel_surface_info *i1 = oriel_surface_get_info(w1);
    const oriel_surface_info *i2 = oriel_surface_get_info(w2);
    CHECK(i1->x >= 0 && i1->x + i1->w <= 100);
    CHECK(i2->x >= 0 && i2->x + i2->w <= 100);

    /* Removing the LAST output drops the assignment instead of
     * wedging the surface. */
    oriel_output *oa = oriel_session_find_output(s, 1);
    oriel_session_remove_output(s, oa);
    CHECK(oriel_surface_output(w1) == NULL);

    oriel_session_destroy(s);
}

/* Roadmap Phase 0: 'unit tests never take over a real VT'.  On a real
 * console (or as root, where /dev/tty0 always opens) oriel_seat_open's
 * direct-VT path installs VT_PROCESS and steals VT switching from the
 * surrounding session.  ORIEL_SEAT_NO_VT is the opt-out; this test
 * proves the seat never even ATTEMPTS to open /dev/tty[0] with it set
 * (an open() interposer records attempts), and that without it the
 * attempt does happen -- so the probe is really observing the path. */
static void run_vt_guard_child(int guarded)
{
    char log[96];
    snprintf(log, sizeof(log), "/tmp/oriel-vt-probe-%ld-%d",
             (long)getpid(), guarded);
    unlink(log);

    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        if (guarded)
            setenv("ORIEL_SEAT_NO_VT", "1", 1);
        else
            unsetenv("ORIEL_SEAT_NO_VT");
        setenv("LD_PRELOAD", "tests/fakevt/fake_vt.so", 1);
        setenv("ORIEL_VT_PROBE_LOG", log, 1);
        unsetenv("XDG_SESSION_ID");
        char self[512];
        ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
        if (n <= 0)
            _exit(126);
        self[n] = '\0';
        char *av[] = { self, "--vt-guard-child", NULL };
        execv(self, av);
        _exit(127);
    }
    int st = 0;
    bool done = false;
    for (int i = 0; i < 500; i++) {
        if (waitpid(pid, &st, WNOHANG) == pid) { done = true; break; }
        usleep(10000);
    }
    if (!done) {
        kill(pid, SIGKILL);
        waitpid(pid, &st, 0);
        CHECK(false);
        unlink(log);
        return;
    }
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);

    /* read the probe log */
    char buf[512] = { 0 };
    FILE *f = fopen(log, "r");
    if (f) {
        size_t rd = fread(buf, 1, sizeof(buf) - 1, f);
        buf[rd] = '\0';
        fclose(f);
    }
    if (guarded) {
        /* THE rule: no /dev/tty attempt (the "loaded" constructor
         * line proves the interposer was active, so this is not a
         * vacuous pass). */
        CHECK(strstr(buf, "loaded") != NULL);
        CHECK(strstr(buf, "open:/dev/tty") == NULL);
    } else {
        /* control arm: without the guard the seat really tries */
        CHECK(strstr(buf, "open:/dev/tty") != NULL);
    }
    unlink(log);
}

static void test_seat_vt_guard(void)
{
    if (access("tests/fakevt/fake_vt.so", F_OK) != 0)
        return;   /* fixture not built (make check builds it) */
    run_vt_guard_child(1);   /* guarded: no tty open attempt */
    run_vt_guard_child(0);   /* control: the attempt happens */
}

/* Roadmap Phase 0 ('sd_bus_call_method declared without ret_error'):
 * prove the logind bridge calls the REAL systemd ABI.  A fake
 * libsystemd.so.0 with the true signatures is dlopen'd via
 * LD_LIBRARY_PATH; since dlopen caches the search path at startup,
 * the probe re-execs itself with the environment prepared.  The fake
 * writes the argument layout it saw into a verdict file: the pre-fix
 * declaration shifts 'reply'/'types' one slot early, so 'types'
 * arrives NULL and the seat must fall back to VT/NONE instead of
 * taking control through a misaligned call. */
static void test_seat_logind_abi(void)
{
    const char *dir = "tests/fakesys";
    if (access("tests/fakesys/libsystemd.so.0", F_OK) != 0)
        dir = "fakesys";   /* run from inside tests/ */
    if (access("fakesys/libsystemd.so.0", F_OK) != 0 && strcmp(dir, "fakesys") == 0)
        return;   /* fixture not built; make check builds it */

    char verdict[96];
    snprintf(verdict, sizeof(verdict),
             "/tmp/oriel-fake-systemd-%ld", (long)getpid());
    unlink(verdict);

    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        setenv("LD_LIBRARY_PATH", dir, 1);
        setenv("XDG_SESSION_ID", "c1", 1);
        setenv("ORIEL_FAKE_SYSTEMD_VERDICT", verdict, 1);
        char self[512];
        ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
        if (n <= 0)
            _exit(126);
        self[n] = '\0';
        char *av[] = { self, "--seat-abi-child", NULL };
        execv(self, av);
        _exit(127);
    }
    int st = 0;
    for (int i = 0; i < 500; i++) {   /* bounded wait, ~5 s */
        if (waitpid(pid, &st, WNOHANG) == pid)
            goto reaped;
        usleep(10000);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &st, 0);
    CHECK(false);   /* child never finished */
    return;
reaped:
    CHECK(WIFEXITED(st));
    /* With the real ABI the fake grants TakeControl -> LOGIND mode. */
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);

    FILE *f = fopen(verdict, "r");
    CHECK(f != NULL);
    char buf[256] = { 0 };
    if (f) {
        size_t rd = fread(buf, 1, sizeof(buf) - 1, f);
        buf[rd] = '\0';
        fclose(f);
    }
    CHECK(strstr(buf, "types=b") != NULL);
    CHECK(strstr(buf, "member=TakeControl") != NULL);
    CHECK(strstr(buf, "ret_error=") != NULL);
    unlink(verdict);
}

static void test_gradient_and_damage(void)
{
    oriel_pixel_buffer *b = oriel_pixbuf_new(64, 64);

    /* Descending gradient: red channel 200 -> 100 over 3 rows. */
    oriel_fill_rect_gradient_v(b, 0x0000c8, 0x000064, 0, 0, 8, 3);
#define PX(BUF, X, Y) (*(uint32_t *)((BUF)->pixels + \
                    (size_t)(Y) * (BUF)->stride + (size_t)(X) * 4))
    uint32_t r0 = PX(b, 0, 0) & 0xff;
    uint32_t r1 = PX(b, 0, 1) & 0xff;
    uint32_t r2 = PX(b, 0, 2) & 0xff;
    CHECK(r0 == 200);    /* top */
    CHECK(r2 == 100);    /* bottom */
    CHECK(r1 == 150);    /* midpoint (old code: underflow garbage) */

    /* Ascending still works. */
    oriel_fill_rect_gradient_v(b, 0x000000, 0x0000ff, 0, 0, 8, 2);
    CHECK((PX(b, 0, 0) & 0xff) == 0);
    CHECK((PX(b, 0, 1) & 0xff) == 255);

    /* Every draw op records damage. */
    int dx_, dy_, dw_, dh_;
    oriel_pixbuf_damage_clear(b);
    oriel_draw_hline(b, 0xffffffff, 4, 9, 5);
    CHECK(oriel_pixbuf_get_damage(b, &dx_, &dy_, &dw_, &dh_) == true);
    CHECK(dx_ == 4 && dy_ == 5 && dw_ == 6 && dh_ == 1);

    oriel_pixbuf_damage_clear(b);
    oriel_draw_vline(b, 0xffffffff, 7, 2, 6);
    CHECK(oriel_pixbuf_get_damage(b, &dx_, &dy_, &dw_, &dh_) == true);
    CHECK(dx_ == 7 && dy_ == 2 && dw_ == 1 && dh_ == 5);

    oriel_pixbuf_damage_clear(b);
    oriel_fill_rect_gradient_v(b, 0x0000ff, 0xff0000, 10, 11, 5, 4);
    CHECK(oriel_pixbuf_get_damage(b, &dx_, &dy_, &dw_, &dh_) == true);
    CHECK(dx_ == 10 && dy_ == 11 && dw_ == 5 && dh_ == 4);

    oriel_pixel_buffer *sb = oriel_pixbuf_new(4, 4);
    oriel_pixbuf_damage_clear(b);
    oriel_blit(b, sb, 20, 21);
    CHECK(oriel_pixbuf_get_damage(b, &dx_, &dy_, &dw_, &dh_) == true);
    CHECK(dx_ == 20 && dy_ == 21 && dw_ == 4 && dh_ == 4);

    oriel_pixbuf_damage_clear(b);
    oriel_blit_scaled(b, sb, 30, 31, 8, 6);
    CHECK(oriel_pixbuf_get_damage(b, &dx_, &dy_, &dw_, &dh_) == true);
    CHECK(dx_ == 30 && dy_ == 31 && dw_ == 8 && dh_ == 6);

    oriel_pixbuf_destroy(sb);
    oriel_pixbuf_destroy(b);
}

/* Roadmap Phase 0: 'assign surfaces to outputs; fix multi-monitor
 * tiling'.  With two outputs showing the same workspace, the old
 * arrange tiled EVERY surface on EACH output -- the last output's
 * geometry won, so all windows ended up on one monitor.  Surfaces now
 * resolve to one output (auto by position, sticky; explicit via
 * oriel_surface_set_output) and each output tiles only its own. */
static void test_multi_output(void)
{
    oriel_session *s = oriel_session_new(ORIEL_BACKEND_NONE);
    oriel_session_set_workspace_count(s, 9);

    oriel_output_info a = { .name = "A", .x = 0, .y = 0,
                            .width = 100, .height = 100, .id = 1,
                            .primary = true };
    oriel_output_info b = { .name = "B", .x = 100, .y = 0,
                            .width = 100, .height = 100, .id = 2 };
    oriel_session_add_output(s, &a);
    oriel_session_add_output(s, &b);

    oriel_surface *wa = oriel_session_add_surface(s, ORIEL_SURFACE_X11);
    oriel_surface *wb = oriel_session_add_surface(s, ORIEL_SURFACE_X11);
    oriel_surface_set_geometry(s, wa, 10, 10, 50, 50);
    oriel_surface_set_geometry(s, wb, 110, 10, 50, 50);
    oriel_session_commit(s);

    /* Auto-assignment by position. */
    CHECK(oriel_output_id(oriel_surface_output(wa)) == 1);
    CHECK(oriel_output_id(oriel_surface_output(wb)) == 2);

    /* Each output tiles only its own surfaces. */
    oriel_session_arrange(s);
    const oriel_surface_info *ia = oriel_surface_get_info(wa);
    const oriel_surface_info *ib = oriel_surface_get_info(wb);
    CHECK(ia->x >= 0 && ia->x + ia->w <= 100);
    CHECK(ia->y >= 0 && ia->y + ia->h <= 100);
    CHECK(ib->x >= 100 && ib->x + ib->w <= 200);
    CHECK(ib->y >= 0 && ib->y + ib->h <= 100);

    /* Explicit membership: pin wb to output A; it tiles on A. */
    oriel_surface_set_output(wb, oriel_session_find_output(s, 1));
    CHECK(oriel_output_id(oriel_surface_output(wb)) == 1);
    oriel_session_arrange(s);
    ib = oriel_surface_get_info(wb);
    CHECK(ib->x >= 0 && ib->x + ib->w <= 100);

    /* Visibility follows the OWNING output: wb (on A, ws 0) is hidden
     * when A shows ws 3 even though B still shows ws 0. */
    oriel_output_show_workspace(oriel_session_find_output(s, 1),
                                oriel_session_workspace(s, 3));
    oriel_session_commit(s);
    CHECK(wb->visible == false);
    CHECK(wa->visible == false);
    oriel_output_show_workspace(oriel_session_find_output(s, 1),
                                oriel_session_workspace(s, 0));
    oriel_session_commit(s);
    CHECK(wa->visible == true);

    /* A surface whose position matches no output falls back to the
     * primary output. */
    oriel_surface *wc = oriel_session_add_surface(s, ORIEL_SURFACE_X11);
    oriel_surface_set_geometry(s, wc, 999, 999, 40, 40);
    oriel_session_commit(s);
    CHECK(oriel_output_id(oriel_surface_output(wc)) == 1);

    oriel_session_destroy(s);
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--vt-nohang-child") == 0) {
        /* Under the fake VT console: open a session+seat (VT mode via
         * the interposed /dev/tty + VT_GETSTATE), switch to VT 2 --
         * the fake console raises the release request -- and poll.  A
         * DE that NEVER calls oriel_seat_ack_vt_switch must not wedge
         * the switch: the seat's auto-ack answers it.  The exit code
         * carries the verdict; the parent also checks the log. */
        unsetenv("ORIEL_SEAT_NO_VT");
        alarm(15);
        oriel_session *s = oriel_session_new(ORIEL_BACKEND_NONE);
        oriel_seat *seat = oriel_seat_open(s);
        int rc = 0;
        if (!seat)
            _exit(3);
        if (!oriel_seat_switch_vt(seat, 2))
            rc = 4;
        /* poll: reads the release request, auto-acks it.  The verdict
         * is read from the log BEFORE close -- oriel_seat_close also
         * answers pending releases, so the exit code must be decided
         * while the seat is still open. */
        oriel_seat_poll(seat);
        const char *lg = getenv("ORIEL_VT_PROBE_LOG");
        char buf[512] = { 0 };
        if (lg) {
            FILE *f = fopen(lg, "r");
            if (f) {
                size_t rd = fread(buf, 1, sizeof(buf) - 1, f);
                buf[rd] = '\0';
                fclose(f);
            }
        }
        if (!strstr(buf, "reldisp:1"))
            rc = 5;   /* the DE ignored the release AND the seat did not
                         auto-ack: a real kernel would wedge here */
        oriel_seat_close(seat);
        oriel_session_destroy(s);
        _exit(rc);
    }
    if (argc == 2 && strcmp(argv[1], "--vt-loop-nohang-child") == 0) {
        /* Under the fake VT console: a LOOP-DRIVEN DE that never calls
         * oriel_seat_poll and never answers the release request.  The
         * auto-ack must fire from the loop (the signalfd handler runs
         * there), or the switch wedges -- production DEs never call
         * oriel_seat_poll (audit C2). */
        unsetenv("ORIEL_SEAT_NO_VT");
        alarm(15);
        oriel_session *s = oriel_session_new(ORIEL_BACKEND_NONE);
        oriel_seat *seat = oriel_seat_open(s);
        int rc = 0;
        if (!seat)
            _exit(3);
        if (!oriel_seat_switch_vt(seat, 2))
            rc = 4;
        /* drive the LOOP only: the release request arrives on the
         * signalfd watch, the auto-ack timer must answer it. */
        oriel_loop *loop = oriel_session_loop(s);
        for (int i = 0; i < 700; i++) {
            oriel_loop_poll_once(loop);
            usleep(2000);
        }
        const char *lg = getenv("ORIEL_VT_PROBE_LOG");
        char buf[512] = { 0 };
        if (lg) {
            FILE *f = fopen(lg, "r");
            if (f) {
                size_t rd = fread(buf, 1, sizeof(buf) - 1, f);
                buf[rd] = '\0';
                fclose(f);
            }
        }
        if (!strstr(buf, "reldisp:1"))
            rc = 5;   /* the release was never answered: WEDGED */
        oriel_seat_close(seat);
        oriel_session_destroy(s);
        _exit(rc);
    }
    if (argc == 2 && strcmp(argv[1], "--vt-guard-child") == 0) {
        /* Seat open under the open() interposer.  The parent set (or
         * unset) ORIEL_SEAT_NO_VT before the exec; the mode is NONE
         * here either way (no tty in a container) -- the probe log is
         * what distinguishes the arms. */
        oriel_session *s = oriel_session_new(ORIEL_BACKEND_NONE);
        oriel_seat *seat = oriel_seat_open(s);
        int rc = seat ? 0 : 1;
        oriel_seat_close(seat);
        oriel_session_destroy(s);
        _exit(rc);
    }
    if (argc == 2 && strcmp(argv[1], "--seat-abi-child") == 0) {
        /* Re-exec'd probe: XDG_SESSION_ID + LD_LIBRARY_PATH are set;
         * the seat must open through the fake logind (real ABI). */
        oriel_session *s = oriel_session_new(ORIEL_BACKEND_NONE);
        oriel_seat *seat = oriel_seat_open(s);
        int rc = (seat && oriel_seat_get_mode(seat) == ORIEL_SEAT_LOGIND)
                     ? 0 : 1;
        oriel_seat_close(seat);
        oriel_session_destroy(s);
        _exit(rc);
    }
    /* Unit tests never take a real VT (the re-exec'd probe children
     * manage their own env before exec). */
    setenv("ORIEL_SEAT_NO_VT", "1", 1);
    oriel_init();
    test_focus_at();
    test_drag_move();
    test_drag_resize_br();
    test_drag_resize_tl();
    test_drag_snap();
    test_workspaces();
    test_object_base();
    test_two_loops();
    test_ipc_twenty_clients();
    test_twenty_outputs();
    test_error_returns();
    test_focus_cycle_no_cap();
    test_layout_registration();
    test_chrome_rules();
    test_membership_invariant();
    test_arrange_and_damage();
    test_notify_center();
    test_event_names();
    test_font();
    test_gamma_ramps();
    test_multi_output();
    test_output_removal_moves_surfaces();
    test_gradient_and_damage();
    test_seat_none();
    test_seat_logind_abi();
    test_seat_vt_guard();
    test_vt_no_hang();
    test_vt_loop_no_hang();
    oriel_fini();
    printf("test_interactive: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
