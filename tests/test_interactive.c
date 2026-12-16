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
    CHECK(oriel_output_visible_workspace(oriel_session_first_output(s)) == 0);

    /* Send b to workspace 3 (idx 3). */
    oriel_surface_send_to_workspace(s, b, 3);
    CHECK(oriel_surface_workspace(b) == 3);
    CHECK(oriel_surface_workspace(a) == 0);

    /* Switch the output to workspace 3: commit marks b's map dirty. */
    oriel_output_show_workspace(s, oriel_session_first_output(s), 3);
    CHECK(oriel_output_visible_workspace(oriel_session_first_output(s)) == 3);

    /* Back to 0. */
    oriel_output_show_workspace(s, oriel_session_first_output(s), 0);
    CHECK(oriel_output_visible_workspace(oriel_session_first_output(s)) == 0);

    /* Send with ws=0 resolves to the CURRENT workspace (3). */
    oriel_output_show_workspace(s, oriel_session_first_output(s), 3);
    oriel_surface_send_to_workspace(s, a, 0);
    CHECK(oriel_surface_workspace(a) == 3);

    oriel_session_destroy(s);
}

/* ---- session arrange + damage ------------------------------------------------ */

static void test_arrange_and_damage(void)
{
    oriel_session *s = oriel_session_new(ORIEL_BACKEND_NONE);
    oriel_output_info oi = { .name = "t", .width = 800, .height = 600,
                             .id = 1, .primary = true };
    oriel_session_add_output(s, &oi);

    for (int i = 0; i < 3; i++)
        oriel_session_add_surface(s, ORIEL_SURFACE_X11);

    /* Library default arrangement: master-stack over the output. */
    oriel_arrange_session(s);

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
    oriel_output_show_workspace(s, ob, 1);

    oriel_surface *w1 = oriel_session_add_surface(s, ORIEL_SURFACE_X11);  /* ws0 */
    oriel_surface *w2 = oriel_session_add_surface(s, ORIEL_SURFACE_X11);
    oriel_surface *w3 = oriel_session_add_surface(s, ORIEL_SURFACE_X11);
    oriel_surface_send_to_workspace(s, w2, 1);   /* right output's ws */
    oriel_surface_send_to_workspace(s, w3, 1);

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
    oriel_session_add_handler(s, notify_recorder, NULL);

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

int main(void)
{
    oriel_init();
    test_focus_at();
    test_drag_move();
    test_drag_resize_br();
    test_drag_resize_tl();
    test_drag_snap();
    test_workspaces();
    test_arrange_and_damage();
    test_notify_center();
    test_event_names();
    oriel_fini();
    printf("test_interactive: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
