/* Unit tests: list, buffer, map, config, log, loop (timers, idles, signals). */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <poll.h>
#include <time.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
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

/* ---- list ------------------------------------------------------------------ */

typedef struct num {
    oriel_list_link link;
    int v;
} num;

static void test_list(void)
{
    ORIEL_LIST(l);
    CHECK(oriel_list_empty(&l));

    num a = { .v = 1 }, b = { .v = 2 }, c = { .v = 3 };
    oriel_list_append(&l, &a.link);
    oriel_list_prepend(&l, &b.link);
    oriel_list_append(&l, &c.link);
    /* order: b(2), a(1), c(3) */
    CHECK(oriel_list_len(&l) == 3);
    CHECK(oriel_list_entry(l.next, num, link)->v == 2);
    CHECK(oriel_list_entry(l.next->next, num, link)->v == 1);
    CHECK(oriel_list_entry(l.prev, num, link)->v == 3);

    oriel_list_unlink(&a.link);
    CHECK(oriel_list_len(&l) == 2);
    CHECK(oriel_list_entry(l.next, num, link)->v == 2);

    oriel_list_move(&l, &a.link);
    CHECK(oriel_list_len(&l) == 3);
    CHECK(oriel_list_entry(l.prev, num, link)->v == 1);

    oriel_list_link *p;
    int count = 0;
    oriel_list_foreach(&l, p) {
        count++;
    }
    CHECK(count == 3);

    /* safe iteration with removal */
    oriel_list_link *q, *tmp;
    count = 0;
    oriel_list_foreach_safe(&l, q, tmp) {
        oriel_list_unlink(q);
        count++;
    }
    CHECK(count == 3);
    CHECK(oriel_list_empty(&l));
}

/* ---- buffer ---------------------------------------------------------------- */

static void test_buffer(void)
{
    oriel_buffer b;
    oriel_buffer_init(&b);
    CHECK(oriel_buffer_puts(&b, "hello"));
    CHECK(oriel_buffer_puts(&b, " "));
    CHECK(oriel_buffer_puts(&b, "world"));
    CHECK(b.len == 11);
    CHECK(strcmp(b.data, "hello world") == 0);
    CHECK(oriel_buffer_printf(&b, " %d!", 42));
    CHECK(strcmp(b.data, "hello world 42!") == 0);
    oriel_buffer_reset(&b);
    CHECK(b.len == 0);
    CHECK(b.cap > 0);   /* allocation kept */
    oriel_buffer_printf(&b, "%0300d", 1);   /* force a grow beyond stack */
    CHECK(b.len == 300);
    oriel_buffer_free(&b);
    CHECK(b.data == NULL);
}

/* ---- map ------------------------------------------------------------------- */

static void test_map(void)
{
    oriel_map *m = oriel_map_new(ORIEL_MAP_U64);
    int v1 = 1, v2 = 2;
    oriel_map_set_u64(m, 100, &v1);
    oriel_map_set_u64(m, 200, &v2);
    CHECK(oriel_map_get_u64(m, 100) == &v1);
    CHECK(oriel_map_get_u64(m, 200) == &v2);
    CHECK(oriel_map_get_u64(m, 999) == NULL);
    CHECK(oriel_map_len(m) == 2);

    /* replace */
    oriel_map_set_u64(m, 100, &v2);
    CHECK(oriel_map_get_u64(m, 100) == &v2);
    CHECK(oriel_map_len(m) == 2);

    /* delete + tombstone probing */
    CHECK(oriel_map_del_u64(m, 100) == &v2);
    CHECK(oriel_map_get_u64(m, 100) == NULL);
    CHECK(oriel_map_get_u64(m, 200) == &v2);
    CHECK(oriel_map_len(m) == 1);

    /* grow with many keys: 200 survives the delete of 100, and key 200 is
     * re-inserted as part of the loop (replace).  Live total: 1000. */
    for (uint64_t i = 0; i < 1000; i++) {
        char v[8];
        snprintf(v, sizeof(v), "%llu", (unsigned long long)i);
        oriel_map_set_u64(m, i, oriel_xstrdup(v));
    }
    CHECK(oriel_map_len(m) == 1000);
    CHECK(strcmp(oriel_map_get_u64(m, 500), "500") == 0);
    CHECK(strcmp(oriel_map_get_u64(m, 200), "200") == 0);   /* replaced value */
    size_t pos = 0;
    uint64_t key;
    void *val;
    int seen = 0;
    while ((val = oriel_map_next(m, &pos, &key, NULL)) != NULL) {
        seen++;
        free(val);   /* the values are ours: oriel_map_free frees the
                        map only, so free them here -- otherwise the
                        forked children below inherit 1000 orphan
                        blocks and the nightly valgrind (rightly)
                        reports definite leaks. */
    }
    CHECK(seen == 1000);
    oriel_map_free(m);

    /* string maps */
    oriel_map *ms = oriel_map_new(ORIEL_MAP_STR);
    oriel_map_set_str(ms, "alpha", &v1);
    oriel_map_set_str(ms, "beta", &v2);
    CHECK(oriel_map_get_str(ms, "alpha") == &v1);
    CHECK(oriel_map_get_str(ms, "beta") == &v2);
    CHECK(oriel_map_get_str(ms, "gamma") == NULL);
    oriel_map_del_str(ms, "alpha");
    CHECK(oriel_map_get_str(ms, "alpha") == NULL);
    CHECK(oriel_map_get_str(ms, "beta") == &v2);
    oriel_map_free(ms);
}

/* Roadmap Phase 0 ("tombstones fill the table"): the probe loops in
 * set/get/del must always terminate.  A 16-slot table is driven to 100%
 * used slots (9 live + 7 tombstones) while the live count stays below the
 * growth threshold, then set/get/del run — with the old load check
 * (live entries only) every slot is "used" and the probes spin forever.
 * Forked with an alarm watchdog so a regression hangs the child, not the
 * suite. */
static void test_map_tombstone_fill(void)
{
    pid_t pid = fork();
    if (pid == 0) {
        alarm(10);   /* hard stop: an infinite probe loop never returns */
        oriel_map *m = oriel_map_new(ORIEL_MAP_U64);
        for (uint64_t i = 0; i < 9; i++)
            oriel_map_set_u64(m, i, (void *)(uintptr_t)(i + 1));
        /* slots 9..15: insert then delete -> tombstone; live count stays 9,
         * below the 11-entry growth trigger, so no rehash ever clears them */
        for (uint64_t i = 9; i < 16; i++) {
            oriel_map_set_u64(m, i, (void *)(uintptr_t)(i + 1));
            oriel_map_del_u64(m, i);
        }
        CHECK(oriel_map_len(m) == 9);
        /* 16/16 slots used: each of these must return */
        oriel_map_set_u64(m, 100, (void *)1);
        CHECK(oriel_map_get_u64(m, 100) == (void *)1);
        CHECK(oriel_map_get_u64(m, 0) == (void *)1);
        CHECK(oriel_map_del_u64(m, 100) == (void *)1);
        /* the survivors must still be reachable through the tombstones */
        CHECK(oriel_map_len(m) == 9);
        for (uint64_t i = 0; i < 9; i++)
            CHECK(oriel_map_get_u64(m, i) == (void *)(uintptr_t)(i + 1));
        oriel_map_free(m);
        _exit(failures ? 1 : 0);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

/* ---- config ---------------------------------------------------------------- */

static void test_config(void)
{
    const char *path = "/tmp/oriel_test_cfg.conf";
    FILE *f = fopen(path, "w");
    fprintf(f, "# comment\n");
    fprintf(f, "[colors]\n");
    fprintf(f, "background = #1a1a2e\n");
    fprintf(f, "foreground = #e0e0e0  ; trailing comment\n");
    fprintf(f, "\n");
    fprintf(f, "[wm]\n");
    fprintf(f, "gaps = 4\n");
    fprintf(f, "smart_gaps = true\n");
    fprintf(f, "mfact = 0.62\n");
    fprintf(f, "Mod4+Return = exec alacritty\n");
    fprintf(f, "Mod4+q = close\n");
    fclose(f);

    oriel_config *c = oriel_config_new();
    CHECK(oriel_config_load_file(c, path));
    CHECK(oriel_config_get_color(c, "colors.background", 0) == 0x1a1a2e);
    CHECK(oriel_config_get_color(c, "colors.foreground", 0) == 0xe0e0e0);
    CHECK(oriel_config_get_int(c, "wm.gaps", -1) == 4);
    CHECK(oriel_config_get_bool(c, "wm.smart_gaps", false) == true);
    CHECK(oriel_config_get_float(c, "wm.mfact", 0.5f) > 0.619f &&
          oriel_config_get_float(c, "wm.mfact", 0.5f) < 0.621f);
    CHECK(strcmp(oriel_config_get_or(c, "wm.nope", "default"), "default") == 0);

    /* bindings */
    size_t pos = 0;
    oriel_binding bnd;
    CHECK(oriel_config_next_binding(c, &pos, &bnd));
    CHECK(strcmp(bnd.combo, "Mod4+Return") == 0);
    CHECK(strcmp(bnd.action, "exec alacritty") == 0);
    CHECK(oriel_config_next_binding(c, &pos, &bnd));
    CHECK(strcmp(bnd.combo, "Mod4+q") == 0);

    /* mod names */
    CHECK(oriel_mod_mask_from_name("Super") == ORIEL_MOD_LOGO);
    CHECK(oriel_mod_mask_from_name("ctrl") == ORIEL_MOD_CTRL);
    CHECK(oriel_mod_mask_from_name("Alt") == ORIEL_MOD_ALT);

    oriel_config_destroy(c);
    unlink(path);
}

/* ---- log (custom sink capture) --------------------------------------------- */

static char log_sink_buf[256];
static void log_sink(oriel_log_level lvl, const char *msg, void *ud)
{
    (void)lvl;
    (void)ud;
    snprintf(log_sink_buf, sizeof(log_sink_buf), "%s", msg);
}

static void test_log(void)
{
    oriel_log_sink_t old;
    void *old_ud;
    oriel_log_set_sink(log_sink, NULL, &old, &old_ud);
    oriel_info("hello %d", 42);
    CHECK(strcmp(log_sink_buf, "hello 42") == 0);
    oriel_log_set_level(ORIEL_LOG_ERROR);
    oriel_info("this must not appear");
    CHECK(strcmp(log_sink_buf, "hello 42") == 0);   /* unchanged: filtered */
    oriel_log_set_level(ORIEL_LOG_INFO);
    oriel_log_set_sink(old, old_ud, NULL, NULL);
}

/* ---- loop (timers + idles, non-blocking) ------------------------------------ */

static int timer_fires = 0;
static int idle_fires = 0;
static int fd_fires = 0;

static void on_timer(void *ud)
{
    (void)ud;
    timer_fires++;
}

static void on_idle(void *ud)
{
    (void)ud;
    idle_fires++;
}

static oriel_loop *g_idle_stop_loop;

static void stop_after_idles_cb(void *ud)
{
    int *runs = ud;
    (*runs)++;
    /* Stop on the FIRST run: the guarantee under test is that the idle
     * runs at all before the loop blocks -- a loop with only idles and
     * no fd activity used to hang in poll() without ever running it. */
    oriel_loop_stop(g_idle_stop_loop);
}

static void on_fd(int fd, uint32_t revents, void *ud)
{
    (void)fd;
    (void)revents;
    (void)ud;
    fd_fires++;
}

static void test_loop(void)
{
    oriel_loop *l = oriel_loop_new();

    /* pipe: write becomes readable on the watched end */
    int pfd[2];
    CHECK(pipe(pfd) == 0);

    oriel_loop_watch_fd(l, pfd[0], POLLIN, on_fd, NULL);
    oriel_loop_add_timer(l, 0, on_timer, NULL);   /* fires immediately */
    oriel_loop_add_idle(l, on_idle, NULL);

    CHECK(write(pfd[1], "x", 1) == 1);
    struct timespec ts = { .tv_sec = 0, .tv_nsec = 50 * 1000 * 1000 };
    nanosleep(&ts, NULL);   /* let the timerfd expire */
    oriel_loop_poll_once(l);
    CHECK(timer_fires == 1);
    CHECK(fd_fires == 1);
    /* idles only run from run(); poll_once skips them. */
    CHECK(idle_fires == 0);

    close(pfd[0]);
    close(pfd[1]);
    oriel_loop_destroy(l);
}

/* ---- session (headless) ------------------------------------------------------ */

static void test_session(void)
{
    oriel_session *s = oriel_session_new(ORIEL_BACKEND_NONE);
    CHECK(s);
    CHECK(oriel_session_backend(s) == ORIEL_BACKEND_NONE);

    oriel_output_info oi = { 0 };
    strcpy(oi.name, "test");
    oi.width = 800;
    oi.height = 600;
    oi.primary = true;
    oi.id = 42;

    /* use internal API through the session: add an output */
    oriel_output *o = oriel_session_find_output(s, 42);
    CHECK(o == NULL);

    CHECK(oriel_session_workspace_count(s) == 9);
    oriel_workspace *ws = oriel_session_workspace(s, 3);
    CHECK(ws);
    CHECK(oriel_workspace_state(ws)->layout == ORIEL_LAYOUT_MASTER_STACK);

    oriel_session_destroy(s);
}

/* ---- IPC (v0.5: line + binary framings on one server) ------------------------ */

static int ipc_test_handler(const char *req, oriel_buffer *resp, void *ud)
{
    (void)ud;
    /* 'slow' delays the reply so the SIGPIPE test below can disconnect
     * its client before the server writes. */
    if (strncmp(req, "slow", 4) == 0)
        usleep(300000);
    /* Echo with a marker; multi-line reply to prove framing. */
    oriel_buffer_printf(resp, "echo:%s\nline2\n", req);
    return strcmp(req, "fail") == 0 ? 7 : 0;
}

static void test_ipc(void)
{
    /* The IPC server serves from a loop; the client calls block.  Both
     * in one thread would deadlock, so the server runs in a forked
     * child — also the shape of every real deployment (WM process,
     * tool process). */
    char path[64];
    snprintf(path, sizeof(path), "/tmp/oriel-ipc-test-%ld.sock",
             (long)getpid());
    unlink(path);

    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        /* Child: the server, until killed. */
        oriel_loop *loop = oriel_loop_new();
        oriel_ipc_server *srv = oriel_ipc_new(path, "test");
        if (!srv)
            _exit(1);
        oriel_ipc_set_handler(srv, ipc_test_handler, NULL);
        if (!oriel_ipc_attach(srv, loop))
            _exit(1);
        oriel_loop_run(loop);
        oriel_ipc_destroy(srv);
        oriel_loop_destroy(loop);
        _exit(0);
    }

    /* Wait for the socket to appear (server boot). */
    bool up = false;
    for (int i = 0; i < 100 && !up; i++) {
        usleep(50000);
        up = access(path, F_OK) == 0;
    }
    CHECK(up);
    if (!up) {
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        return;
    }

    /* Line framing (v0.1): reply up to the newline boundary. */
    oriel_buffer r1;
    oriel_buffer_init(&r1);
    CHECK(oriel_ipc_call(path, "hello", &r1) == 0);
    CHECK(r1.len > 0 && strncmp(r1.data, "echo:hello", 10) == 0);
    oriel_buffer_free(&r1);

    /* Binary framing (v0.5): the SAME server, framed request/reply. */
    oriel_buffer r2;
    oriel_buffer_init(&r2);
    CHECK(oriel_ipc_call_v2(path, "hello", &r2) == 0);
    /* The v2 reply carries the full multi-line payload. */
    CHECK(r2.len == strlen("echo:hello\nline2\n"));
    CHECK(strncmp(r2.data, "echo:hello\nline2\n", r2.len) == 0);
    oriel_buffer_free(&r2);

    /* Error replies: rc != 0 appends "err N" after the handler's own
     * output (the v0.1 convention, kept in v2 — the reply is whatever
     * the handler wrote, plus the status line). */
    oriel_buffer r3;
    oriel_buffer_init(&r3);
    CHECK(oriel_ipc_call_v2(path, "fail", &r3) == 0);
    CHECK(r3.len == strlen("echo:fail\nline2\nerr 7"));
    CHECK(r3.data && strncmp(r3.data, "echo:fail\nline2\nerr 7", r3.len) == 0);
    oriel_buffer_free(&r3);

    /* A payload with spaces and '|' survives both framings. */
    oriel_buffer r4;
    oriel_buffer_init(&r4);
    CHECK(oriel_ipc_call_v2(path, "notify a | b", &r4) == 0);
    CHECK(r4.len == strlen("echo:notify a | b\nline2\n"));
    oriel_buffer_free(&r4);

    /* Roadmap Phase 0: a client that disconnects before reading its
     * reply must not kill the server with SIGPIPE (the write to the
     * closed socket used to be a bare write() -- default SIGPIPE
     * disposition terminated the whole WM).  Reply delayed via the
     * 'slow' handler so the close is guaranteed to land first. */
    {
        int cfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        CHECK(cfd >= 0);
        struct sockaddr_un sa;
        memset(&sa, 0, sizeof(sa));
        sa.sun_family = AF_UNIX;
        strcpy(sa.sun_path, path);
        CHECK(connect(cfd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
        CHECK(write(cfd, "slow\n", 5) == 5);
        /* Let the server read the request and enter the handler's
         * sleep FIRST: the close must land while the reply is still
         * pending, so the reply write meets a dead peer.  (Closing
         * before the read would only queue POLLIN|POLLHUP together --
         * the request would be read after the close, same EPIPE, but
         * this ordering is the one a real 'fire and exit' client hits.) */
        usleep(100000);
        close(cfd);
        usleep(600000);   /* server tried to write to the dead peer */
        CHECK(kill(pid, 0) == 0);   /* server must still be alive */
        oriel_buffer r4b;
        oriel_buffer_init(&r4b);
        CHECK(oriel_ipc_call(path, "hello", &r4b) == 0);
        CHECK(r4b.len > 0 && strncmp(r4b.data, "echo:hello", 10) == 0);
        oriel_buffer_free(&r4b);
    }

    /* A dead server reports failure instead of hanging. */
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    unlink(path);
    oriel_buffer r5;
    oriel_buffer_init(&r5);
    CHECK(oriel_ipc_call_v2(path, "hello", &r5) != 0);
    oriel_buffer_free(&r5);
}

/* Roadmap Phase 0: 'deleting or adding watches and timers during
 * dispatch is safe'.  A callback that adds a watch used to extend the
 * in-flight dispatch walk past its pollfd snapshot: the new entry was
 * walked against an unwritten (or stale) pollfd slot -- with exactly 8
 * poll entries the read runs off the allocation, which the ASan build
 * of this suite catches.  Semantically, a watch added during dispatch
 * must not fire in THAT pass: its fd was never polled. */
static int mut_added_fires = 0;
static oriel_loop *g_mut_loop;
static uint32_t g_mut_ids[8];
static int g_mut_f_fd = -1;
static int mut_timer_fires = 0;
static int mut_fd_fires = 0;
static bool mut_mutated;

static void mut_added_cb(int fd, uint32_t revents, void *ud)
{
    (void)fd; (void)revents; (void)ud;
    mut_added_fires++;
}

static void mut_timer_cb(void *ud)
{
    (void)ud;
    mut_timer_fires++;
}

static void mut_on_fd(int fd, uint32_t revents, void *ud)
{
    (void)fd; (void)revents;
    mut_fd_fires++;
    if ((int)(intptr_t)ud == 0 && !mut_mutated && g_mut_loop &&
        g_mut_f_fd >= 0) {
        mut_mutated = true;
        /* THE MUTATION: unwatch another watch (dead-flag path), add a
         * fresh watch on pipe F (NO data -- must not fire this pass)
         * and a timer (fires later, never in this pass).  The pipes
         * keep their data and re-fire every pass, so this must run
         * once only or the counts double. */
        oriel_loop_unwatch_fd(g_mut_loop, g_mut_ids[1]);
        oriel_loop_watch_fd(g_mut_loop, g_mut_f_fd, POLLIN,
                            mut_added_cb, NULL);
        oriel_loop_add_timer(g_mut_loop, 60, mut_timer_cb, NULL);
    }
}

static void test_dispatch_mutation(void)
{
    oriel_loop *l = oriel_loop_new();
    g_mut_loop = l;
    mut_fd_fires = 0;
    mut_added_fires = 0;
    mut_timer_fires = 0;
    mut_mutated = false;

    /* Eight watched pipes with data -- the poll set is exactly full
     * (capacity 8), so the pre-fix walk of a 9th, added-in-dispatch
     * entry read pollfds[8] out of bounds. */
    int pf[8][2];
    for (int i = 0; i < 8; i++) {
        CHECK(pipe(pf[i]) == 0);
        CHECK(write(pf[i][1], "x", 1) == 1);
    }
    for (int i = 0; i < 8; i++)
        g_mut_ids[i] = oriel_loop_watch_fd(l, pf[i][0], POLLIN,
                                           mut_on_fd, (void *)(intptr_t)i);

    /* A pre-expired timer joins the same pass: its pollfd sits AFTER
     * the fd slots, which is what drags the pre-fix walk past the fd
     * snapshot (it then dispatches the never-polled F watch against
     * the timer's slot and indexes the timer walk out of bounds --
     * the ASan build catches the latter). */
    oriel_loop_add_timer(l, 0, mut_timer_cb, NULL);
    struct timespec ts = { .tv_sec = 0, .tv_nsec = 20 * 1000 * 1000 };
    nanosleep(&ts, NULL);

    /* Pipe F: no data; its watch is added DURING dispatch. */
    int ffd[2];
    CHECK(pipe(ffd) == 0);
    g_mut_f_fd = ffd[0];

    oriel_loop_poll_once(l);
    /* 7 of the 8 fire (watch 1 was unwatched during the pass, its event
     * is consumed-but-skipped), watch 0 mutated the tables; the
     * pre-expired timer fired too. */
    CHECK(mut_fd_fires == 7);
    CHECK(mut_timer_fires == 1);
    /* THE CHECK: F holds no data and was never polled -- it must NOT
     * have fired during the mutation pass. */
    CHECK(mut_added_fires == 0);
    /* The timer added during dispatch fires on ITS schedule. */
    ts.tv_nsec = 80 * 1000 * 1000;
    nanosleep(&ts, NULL);
    oriel_loop_poll_once(l);
    CHECK(mut_timer_fires == 2);

    /* F fires only when it actually becomes readable. */
    CHECK(write(ffd[1], "y", 1) == 1);
    oriel_loop_poll_once(l);
    CHECK(mut_added_fires == 1);

    for (int i = 0; i < 8; i++) {
        close(pf[i][0]);
        close(pf[i][1]);
    }
    close(ffd[0]);
    close(ffd[1]);
    g_mut_loop = NULL;
    g_mut_f_fd = -1;
    oriel_loop_destroy(l);
}

/* Roadmap Phase 0 (reopened): a timer deleted DURING a dispatch pass
 * still owns its pollfd slot, and the old idx-- compensation shifted
 * every later timer onto the wrong entry.  An fd callback deleting an
 * EXPIRED earlier timer made a later 300 ms timer fire immediately --
 * the deleted timer's readiness was misattributed to it. */
static int tdel_early_fires = 0;
static int tdel_short_fires = 0;
static uint32_t tdel_short_id;
static oriel_loop *g_tdel_loop;

static void tdel_early_cb(void *ud)
{
    (void)ud;
    tdel_early_fires++;
}

static void tdel_short_cb(void *ud)
{
    (void)ud;
    tdel_short_fires++;
}

static void tdel_on_fd(int fd, uint32_t revents, void *ud)
{
    (void)fd; (void)revents; (void)ud;
    /* Delete the SHORT (already-expired) timer during the pass. */
    oriel_loop_del_timer(g_tdel_loop, tdel_short_id);
}

static void test_timer_delete_alignment(void)
{
    oriel_loop *l = oriel_loop_new();
    g_tdel_loop = l;
    tdel_early_fires = 0;
    tdel_short_fires = 0;

    int pfd[2];
    CHECK(pipe(pfd) == 0);
    oriel_loop_watch_fd(l, pfd[0], POLLIN, tdel_on_fd, NULL);

    /* T_short: expires almost immediately; T_early: 300 ms. */
    tdel_short_id = oriel_loop_add_timer(l, 1, tdel_short_cb, NULL);
    uint32_t early_id = oriel_loop_add_timer(l, 300, tdel_early_cb, NULL);
    CHECK(tdel_short_id != 0 && early_id != 0);

    /* Let T_short expire, then wake the pipe: the pass fires the fd
     * callback (deleting T_short) and walks the timers. */
    CHECK(write(pfd[1], "x", 1) == 1);
    struct timespec ts = { .tv_sec = 0, .tv_nsec = 60 * 1000 * 1000 };
    nanosleep(&ts, NULL);
    oriel_loop_poll_once(l);

    /* T_short was deleted before its callback could run. */
    CHECK(tdel_short_fires == 0);
    /* THE BUG: T_early (300 ms) must NOT have fired in that pass. */
    CHECK(tdel_early_fires == 0);

    /* It fires on its own schedule. */
    ts.tv_sec = 0;
    ts.tv_nsec = 360 * 1000 * 1000;
    nanosleep(&ts, NULL);
    oriel_loop_poll_once(l);
    CHECK(tdel_early_fires == 1);

    close(pfd[0]);
    close(pfd[1]);
    g_tdel_loop = NULL;
    oriel_loop_destroy(l);
}

/* Roadmap Phase 0: 'idle callbacks run before the loop sleeps'.  Idles
 * used to run only after a dispatched pass, so a loop with idles
 * registered and NO fd activity blocked in poll() forever and never
 * ran a single idle.  The forked child registers only idles (no fds);
 * the idle stops the loop on its first run. */
static void test_idle_before_sleep(void)
{
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        alarm(10);
        oriel_loop *l = oriel_loop_new();
        int runs = 0;
        g_idle_stop_loop = l;
        oriel_loop_add_idle(l, stop_after_idles_cb, &runs);
        oriel_loop_run(l);
        oriel_loop_destroy(l);
        _exit(runs >= 1 ? 0 : 1);
    }
    int st = 0;
    for (int i = 0; i < 800; i++) {   /* bounded wait */
        if (waitpid(pid, &st, WNOHANG) == pid) goto reaped;
        usleep(5000);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &st, 0);
    CHECK(false);   /* never finished: idles starved behind poll() */
    return;
reaped:
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

/* ---- signal (the docs/API.md §2.3 guarantees) ------------------------------ */

#define SIGLOG_CAP 24
static char g_siglog[SIGLOG_CAP][12];
static int  g_nsig;

static void sig_reset(void)
{
    g_nsig = 0;
}

static void sig_log(const char *tag)
{
    if (g_nsig < SIGLOG_CAP) {
        snprintf(g_siglog[g_nsig], sizeof g_siglog[0], "%s", tag);
        g_nsig++;
    }
}

typedef struct sig_l {              /* plain logger */
    oriel_listener l;
    const char *tag;
} sig_l;

static void on_log(oriel_listener *l, void *data)
{
    (void)data;
    sig_log(oriel_list_entry(l, sig_l, l)->tag);
}

/* Removes itself; data = the signal. */
static void on_remove_self(oriel_listener *l, void *data)
{
    sig_log(oriel_list_entry(l, sig_l, l)->tag);
    oriel_signal_remove(data, l);
}

typedef struct sig_rm {            /* removes and frees another listener */
    oriel_listener l;
    const char *tag;
    sig_l *victim;
} sig_rm;

static void on_remove_next_free(oriel_listener *l, void *data)
{
    sig_rm *s = oriel_list_entry(l, sig_rm, l);
    sig_log(s->tag);
    if (s->victim) {          /* may run again: kill the victim once */
        oriel_signal_remove(data, &s->victim->l);
        free(s->victim);
        s->victim = NULL;
    }
}

typedef struct sig_add {           /* subscribes another mid-emission */
    oriel_listener l;
    const char *tag;
    sig_l *fresh;
} sig_add;

static void on_add_during(oriel_listener *l, void *data)
{
    sig_log(oriel_list_entry(l, sig_add, l)->tag);
    oriel_signal_add(data, &oriel_list_entry(l, sig_add, l)->fresh->l);
}

typedef struct sig_nest {          /* re-emits the same signal once */
    oriel_listener l;
    const char *tag;
    oriel_signal *sig;
    int *depth;
} sig_nest;

static void on_nest_emit(oriel_listener *l, void *data)
{
    sig_nest *s = oriel_list_entry(l, sig_nest, l);
    sig_log(s->tag);
    if (*s->depth < 1) {
        (*s->depth)++;
        oriel_signal_emit(s->sig, data);
    }
    /* Nothing below: the nested emission may free s. */
}

/* Sets the bool* passed as emit data — for the emit_stop tests. */
static void on_set_stop(oriel_listener *l, void *data)
{
    (void)l;
    sig_log("stop");
    *(bool *)data = true;
}

typedef struct sig_kill {          /* frees the outer walk's listener */
    oriel_listener l;
    const char *tag;
    sig_nest *victim;
} sig_kill;

static void on_kill_current(oriel_listener *l, void *data)
{
    sig_kill *s = oriel_list_entry(l, sig_kill, l);
    sig_log(s->tag);
    if (s->victim) {          /* the outer walk runs us again later */
        oriel_signal_remove(data, &s->victim->l);
        free(s->victim);
        s->victim = NULL;
    }
}

static void test_signal(void)
{
    /* Empty signal (static initializer): emission is a no-op. */
    sig_reset();
    ORIEL_SIGNAL(sig0);
    oriel_signal_emit(&sig0, &sig0);
    CHECK(g_nsig == 0);

    /* Emission order is most-recently-added first; remove is idempotent. */
    oriel_signal sig;
    oriel_signal_init(&sig);
    sig_l a = { .l.notify = on_log, .tag = "a" };
    sig_l b = { .l.notify = on_log, .tag = "b" };
    sig_l c = { .l.notify = on_log, .tag = "c" };
    oriel_signal_add(&sig, &a.l);
    oriel_signal_add(&sig, &b.l);
    oriel_signal_add(&sig, &c.l);
    oriel_signal_emit(&sig, &sig);
    CHECK(g_nsig == 3);
    CHECK(strcmp(g_siglog[0], "c") == 0 && strcmp(g_siglog[1], "b") == 0 &&
          strcmp(g_siglog[2], "a") == 0);

    sig_reset();
    oriel_signal_remove(&sig, &b.l);
    oriel_signal_remove(&sig, &b.l);      /* removing twice is a no-op */
    oriel_signal_emit(&sig, &sig);
    CHECK(g_nsig == 2);
    CHECK(strcmp(g_siglog[0], "c") == 0 && strcmp(g_siglog[1], "a") == 0);

    /* A listener with notify == NULL is refused by add (it is the
     * emission sentinel marker) and never enters the list. */
    sig_reset();
    sig_l dead = { .tag = "dead" };
    oriel_signal_add(&sig, &dead.l);
    oriel_signal_emit(&sig, &sig);
    CHECK(g_nsig == 2);
    CHECK(strcmp(g_siglog[0], "c") == 0 && strcmp(g_siglog[1], "a") == 0);

    /* A callback removing itself. */
    sig_reset();
    oriel_signal sigs;
    oriel_signal_init(&sigs);
    sig_l s1 = { .l.notify = on_log, .tag = "s1" };
    sig_l s2 = { .l.notify = on_remove_self, .tag = "s2" };
    sig_l s3 = { .l.notify = on_log, .tag = "s3" };
    oriel_signal_add(&sigs, &s1.l);
    oriel_signal_add(&sigs, &s2.l);
    oriel_signal_add(&sigs, &s3.l);
    oriel_signal_emit(&sigs, &sigs);      /* s2 removes itself */
    CHECK(g_nsig == 3);
    CHECK(strcmp(g_siglog[0], "s3") == 0 && strcmp(g_siglog[1], "s2") == 0 &&
          strcmp(g_siglog[2], "s1") == 0);
    sig_reset();
    oriel_signal_emit(&sigs, &sigs);
    CHECK(g_nsig == 2);                   /* s2 stays gone */
    CHECK(strcmp(g_siglog[0], "s3") == 0 && strcmp(g_siglog[1], "s1") == 0);

    /* A callback removing AND FREEING the next listener (heap, so ASan
     * watches every dereference of it). */
    sig_reset();
    oriel_signal sign;
    oriel_signal_init(&sign);
    sig_l *doomed = malloc(sizeof *doomed);
    CHECK(doomed != NULL);
    doomed->l.notify = on_log;
    doomed->tag = "doomed";
    sig_l n1 = { .l.notify = on_log, .tag = "n1" }, n3 = { .l.notify = on_log, .tag = "n3" };
    sig_rm n2 = { .l.notify = on_remove_next_free, .tag = "n2", .victim = doomed };
    oriel_signal_add(&sign, &n1.l);
    oriel_signal_add(&sign, &doomed->l);
    oriel_signal_add(&sign, &n2.l);
    oriel_signal_add(&sign, &n3.l);
    oriel_signal_emit(&sign, &sign);      /* order: n3, n2, doomed, n1 */
    CHECK(g_nsig == 3);                   /* doomed never called */
    CHECK(strcmp(g_siglog[0], "n3") == 0 && strcmp(g_siglog[1], "n2") == 0 &&
          strcmp(g_siglog[2], "n1") == 0);
    sig_reset();
    oriel_signal_emit(&sign, &sign);
    CHECK(g_nsig == 3);
    CHECK(strcmp(g_siglog[0], "n3") == 0 && strcmp(g_siglog[1], "n2") == 0 &&
          strcmp(g_siglog[2], "n1") == 0);

    /* Adding during an emission: not called in it, called in the next. */
    sig_reset();
    oriel_signal siga;
    oriel_signal_init(&siga);
    sig_l fresh = { .l.notify = on_log, .tag = "fresh" };
    sig_add ad = { .l.notify = on_add_during, .tag = "add", .fresh = &fresh };
    sig_l a1 = { .l.notify = on_log, .tag = "a1" };
    oriel_signal_add(&siga, &a1.l);
    oriel_signal_add(&siga, &ad.l);
    oriel_signal_emit(&siga, &siga);      /* order: ad, a1; ad adds fresh */
    CHECK(g_nsig == 2);
    CHECK(strcmp(g_siglog[0], "add") == 0 && strcmp(g_siglog[1], "a1") == 0);
    sig_reset();
    oriel_signal_emit(&siga, &siga);
    CHECK(g_nsig == 3);                   /* fresh first: newest */
    CHECK(strcmp(g_siglog[0], "fresh") == 0 &&
          strcmp(g_siglog[1], "add") == 0 && strcmp(g_siglog[2], "a1") == 0);

    /* Nested emission of the same signal: every still-linked listener
     * runs again (the walk never empties the signal). */
    sig_reset();
    oriel_signal sigq;
    oriel_signal_init(&sigq);
    int depth = 0;
    sig_nest outer = { .l.notify = on_nest_emit, .tag = "outer", .sig = &sigq, .depth = &depth };
    sig_l inner = { .l.notify = on_log, .tag = "inner" };
    oriel_signal_add(&sigq, &inner.l);
    oriel_signal_add(&sigq, &outer.l);    /* order: outer, inner */
    oriel_signal_emit(&sigq, &sigq);
    /* outer emits -> nested calls outer+inner -> outer walk resumes with
     * inner. */
    CHECK(g_nsig == 4);
    CHECK(strcmp(g_siglog[0], "outer") == 0 &&
          strcmp(g_siglog[1], "outer") == 0 &&
          strcmp(g_siglog[2], "inner") == 0 &&
          strcmp(g_siglog[3], "inner") == 0);

    /* Nested emission that frees the outer walk's currently-running
     * listener (heap): the outer walk must not dereference it. */
    sig_reset();
    oriel_signal sigk;
    oriel_signal_init(&sigk);
    int kdepth = 0;
    sig_nest *cur = malloc(sizeof *cur);
    CHECK(cur != NULL);
    cur->l.notify = on_nest_emit;
    cur->tag = "cur";
    cur->sig = &sigk;
    cur->depth = &kdepth;
    sig_kill killer = { .l.notify = on_kill_current, .tag = "killer", .victim = cur };
    oriel_signal_add(&sigk, &killer.l);
    oriel_signal_add(&sigk, &cur->l);     /* walk order: cur, then killer */
    oriel_signal_emit(&sigk, &sigk);
    /* cur emits -> nested: cur, killer (frees cur) -> outer walk: killer. */
    CHECK(g_nsig == 4);
    CHECK(strcmp(g_siglog[0], "cur") == 0 && strcmp(g_siglog[1], "cur") == 0 &&
          strcmp(g_siglog[2], "killer") == 0 &&
          strcmp(g_siglog[3], "killer") == 0);
    sig_reset();
    oriel_signal_emit(&sigk, &sigk);
    CHECK(g_nsig == 1);
    CHECK(strcmp(g_siglog[0], "killer") == 0);

    /* emit_stop: a latched true ends the walk; later listeners are not
     * called in this emission. */
    oriel_signal sigst;
    oriel_signal_init(&sigst);
    bool stop = false;
    sig_l st1 = { .l.notify = on_log, .tag = "st1" };
    sig_l st2 = { .l.notify = on_set_stop, .tag = "st2" };
    sig_l st3 = { .l.notify = on_log, .tag = "st3" };
    oriel_signal_add(&sigst, &st1.l);
    oriel_signal_add(&sigst, &st2.l);
    oriel_signal_add(&sigst, &st3.l);
    sig_reset();
    oriel_signal_emit_stop(&sigst, &stop, &stop);
    CHECK(g_nsig == 2);                /* walk order st3, stop(per); st1 skipped */
    CHECK(strcmp(g_siglog[0], "st3") == 0 && strcmp(g_siglog[1], "stop") == 0);
    CHECK(stop == true);

    /* A plain emit runs everything regardless of the latch value. */
    sig_reset();
    stop = false;
    oriel_signal_emit(&sigst, &stop);
    CHECK(g_nsig == 3);
    CHECK(strcmp(g_siglog[0], "st3") == 0 && strcmp(g_siglog[1], "stop") == 0 &&
          strcmp(g_siglog[2], "st1") == 0);
}

/* ---- session event listeners (§2.2: no cap, removable, consumable) --------- */

static char evlog[8][16];
static int  nevlog;

static void ev_reset(void)
{
    nevlog = 0;
}

static void ev_log(const char *tag)
{
    if (nevlog < 8) {
        snprintf(evlog[nevlog], sizeof evlog[0], "%s", tag);
        nevlog++;
    }
}

/* Never consumes. */
static bool ev_recorder(oriel_session *s, const oriel_event *ev, void *ud)
{
    (void)s; (void)ev;
    ev_log(ud);
    return false;
}

/* Consumes. */
static bool ev_consumer(oriel_session *s, const oriel_event *ev, void *ud)
{
    (void)s; (void)ev;
    ev_log(ud);
    return true;
}

static oriel_listener *g_self_remove_l;
static oriel_session  *g_self_remove_s;

/* Removes itself mid-dispatch; later listeners must still run. */
static bool ev_self_remover(oriel_session *s, const oriel_event *ev, void *ud)
{
    (void)s; (void)ev;
    ev_log(ud);
    oriel_session_remove_listener(g_self_remove_s, g_self_remove_l);
    return false;
}

static oriel_listener *g_added_mid_l;
static char            g_added_mid_tag[16];   /* non-const: becomes ud */

/* Subscribes another listener during the dispatch: it must NOT be
 * called in this emission, and must be from the next one. */
static bool ev_adder(oriel_session *s, const oriel_event *ev, void *ud)
{
    (void)ev;
    ev_log(ud);
    g_added_mid_l = oriel_session_add_listener(s, ev_recorder,
                                               g_added_mid_tag);
    return false;
}

static void test_session_listeners(void)
{
    oriel_event ev = { .type = ORIEL_EV_KEY };

    /* No fixed cap: 40 listeners, all called, newest first. */
    oriel_session *s = oriel_session_new(ORIEL_BACKEND_NONE);
    CHECK(s);
    oriel_listener *ls[40];
    char tags[40][16];
    ev_reset();
    for (int i = 0; i < 40; i++) {
        snprintf(tags[i], sizeof tags[0], "L%d", i);
        ls[i] = oriel_session_add_listener(s, ev_recorder, tags[i]);
        CHECK(ls[i]);
    }
    oriel_session_dispatch(s, &ev);
    CHECK(nevlog == 8);      /* log cap: first eight of the walk */
    CHECK(strcmp(evlog[0], "L39") == 0 && strcmp(evlog[7], "L32") == 0);
    for (int i = 0; i < 40; i++)
        oriel_session_remove_listener(s, ls[i]);
    oriel_session_destroy(s);

    /* Consume: the first true stops the chain, this emission only. */
    s = oriel_session_new(ORIEL_BACKEND_NONE);
    CHECK(s);
    oriel_session_add_listener(s, ev_recorder, "A");
    oriel_listener *mid = oriel_session_add_listener(s, ev_consumer, "B");
    oriel_session_add_listener(s, ev_recorder, "C");
    ev_reset();
    oriel_session_dispatch(s, &ev);   /* order C, B(consumes) — A skipped */
    CHECK(nevlog == 2);
    CHECK(strcmp(evlog[0], "C") == 0 && strcmp(evlog[1], "B") == 0);
    oriel_session_remove_listener(s, mid);
    ev_reset();
    oriel_session_dispatch(s, &ev);   /* C, A — the consumer is gone */
    CHECK(nevlog == 2);
    CHECK(strcmp(evlog[0], "C") == 0 && strcmp(evlog[1], "A") == 0);
    oriel_session_destroy(s);

    /* Self-removal mid-dispatch: later listeners still run this
     * emission; the next one skips it. */
    s = oriel_session_new(ORIEL_BACKEND_NONE);
    CHECK(s);
    g_self_remove_s = s;
    oriel_session_add_listener(s, ev_recorder, "late");
    g_self_remove_l = oriel_session_add_listener(s, ev_self_remover, "self");
    ev_reset();
    oriel_session_dispatch(s, &ev);   /* order self(removes), late */
    CHECK(nevlog == 2);
    CHECK(strcmp(evlog[0], "self") == 0 && strcmp(evlog[1], "late") == 0);
    ev_reset();
    oriel_session_dispatch(s, &ev);
    CHECK(nevlog == 1);
    CHECK(strcmp(evlog[0], "late") == 0);
    oriel_session_destroy(s);

    /* Adding a listener mid-dispatch: not called in this emission. */
    s = oriel_session_new(ORIEL_BACKEND_NONE);
    CHECK(s);
    snprintf(g_added_mid_tag, sizeof g_added_mid_tag, "fresh");
    oriel_session_add_listener(s, ev_recorder, "old");
    oriel_session_add_listener(s, ev_adder, "adder");
    ev_reset();
    oriel_session_dispatch(s, &ev);   /* order adder(adds), old */
    CHECK(nevlog == 2);
    CHECK(strcmp(evlog[0], "adder") == 0 && strcmp(evlog[1], "old") == 0);
    ev_reset();
    oriel_session_dispatch(s, &ev);   /* fresh, adder, old */
    CHECK(nevlog == 3);
    CHECK(strcmp(evlog[0], "fresh") == 0 && strcmp(evlog[1], "adder") == 0 &&
          strcmp(evlog[2], "old") == 0);
    oriel_session_remove_listener(s, g_added_mid_l);
    oriel_session_destroy(s);

    /* NULL guards. */
    CHECK(oriel_session_add_listener(NULL, ev_recorder, NULL) == NULL);
    CHECK(oriel_session_add_listener(NULL, NULL, NULL) == NULL);
    oriel_session_remove_listener(NULL, NULL);
}

/* ---- destroy signals (§2.3/§2.5) -------------------------------------------- */

static int g_dsig_n;

static void dsig_inc(oriel_listener *l, void *data)
{
    (void)l; (void)data;
    g_dsig_n++;
}

static void test_destroy_signals(void)
{
    oriel_listener sink = { .notify = dsig_inc };

    /* NULL guards */
    CHECK(oriel_session_destroy_signal(NULL) == NULL);
    CHECK(oriel_surface_destroy_signal(NULL) == NULL);
    CHECK(oriel_output_destroy_signal(NULL) == NULL);
    CHECK(oriel_workspace_destroy_signal(NULL) == NULL);
    CHECK(oriel_output_destroy(NULL, NULL) == false);

    /* Surface: kill fires the destroy signal exactly once. */
    oriel_session *s = oriel_session_new(ORIEL_BACKEND_NONE);
    CHECK(s);
    oriel_surface *sf = oriel_session_add_surface(s, ORIEL_SURFACE_X11);
    CHECK(sf);
    oriel_surface_id sf_id = oriel_surface_get_id(sf);
    g_dsig_n = 0;
    oriel_signal_add(oriel_surface_destroy_signal(sf), &sink);
    oriel_surface_kill(s, sf);   /* no backend: destroys the object */
    CHECK(g_dsig_n == 1);
    CHECK(oriel_session_surface_count(s) == 0);
    CHECK(oriel_session_find_surface(s, sf_id) == NULL);
    oriel_session_destroy(s);

    /* Output: public destructor fires once; second call is a no-op. */
    s = oriel_session_new(ORIEL_BACKEND_NONE);
    oriel_output_info oi = { .id = 7, .width = 100, .height = 50 };
    oriel_output *o = oriel_session_add_output(s, &oi);
    CHECK(o);
    g_dsig_n = 0;
    oriel_signal_add(oriel_output_destroy_signal(o), &sink);
    CHECK(oriel_output_destroy(s, o) == true);
    CHECK(g_dsig_n == 1);
    CHECK(oriel_session_output_count(s) == 0);
    /* o is freed: a second call would be a use-after-free; the destroy
     * signal is the DE's notice to drop its pointer. */
    oriel_session_destroy(s);

    /* Workspaces: shrink fires the dropped ones' signals, kept
     * pointers stay valid; growth keeps them too (§6). */
    s = oriel_session_new(ORIEL_BACKEND_NONE);
    oriel_workspace *ws3 = oriel_session_workspace(s, 3);
    oriel_workspace *ws7 = oriel_session_workspace(s, 7);
    CHECK(ws3 && ws7);
    g_dsig_n = 0;
    oriel_signal_add(oriel_workspace_destroy_signal(ws7), &sink);
    CHECK(oriel_session_set_workspace_count(s, 5) == true);
    CHECK(g_dsig_n == 1);               /* ws 5..8 dropped; ws7 fired */
    CHECK(oriel_session_workspace_count(s) == 5);
    CHECK(oriel_session_workspace(s, 3) == ws3);   /* stable */
    CHECK(oriel_session_workspace(s, 7) == NULL);
    CHECK(oriel_workspace_state(ws3)->layout == ORIEL_LAYOUT_MASTER_STACK);
    CHECK(oriel_session_set_workspace_count(s, 9) == true);
    CHECK(oriel_session_workspace(s, 3) == ws3);   /* stable across growth */
    CHECK(oriel_session_workspace(s, 7) != NULL);  /* a NEW workspace */
    CHECK(oriel_session_set_workspace_count(s, 0) == false);  /* bad args */
    CHECK(oriel_session_set_workspace_count(s, -2) == false);
    oriel_session_destroy(s);

    /* Session teardown: its own signal fires, and every child's. */
    s = oriel_session_new(ORIEL_BACKEND_NONE);
    sf = oriel_session_add_surface(s, ORIEL_SURFACE_X11);
    oriel_output *o2 = oriel_session_add_output(s, &oi);
    oriel_workspace *ws1 = oriel_session_workspace(s, 1);
    int n_child = 0;
    oriel_listener sink_s = { .notify = dsig_inc };
    oriel_listener sink_sf = { .notify = dsig_inc };
    oriel_listener sink_o = { .notify = dsig_inc };
    oriel_listener sink_ws = { .notify = dsig_inc };
    g_dsig_n = 0;
    oriel_signal_add(oriel_session_destroy_signal(s), &sink_s);
    oriel_signal_add(oriel_surface_destroy_signal(sf), &sink_sf);
    oriel_signal_add(oriel_output_destroy_signal(o2), &sink_o);
    oriel_signal_add(oriel_workspace_destroy_signal(ws1), &sink_ws);
    oriel_session_destroy(s);
    n_child = g_dsig_n;
    CHECK(n_child == 4);   /* session + surface + output + workspace */
}

/* ---- §2.4 re-entrancy: destroys from inside callbacks ------------------------
 *
 * Driven by hand-rolled oriel_session_dispatch on headless sessions,
 * no oriel_loop.  Every case frees for real at the dispatch bracket;
 * under ASan/UBSan any touch of a freed object aborts the suite.
 *
 * Note: the no-backend kill path nested-dispatches an
 * ORIEL_EV_SURFACE_DESTROY event (today's kill semantics), so a
 * session listener sees both that and the outer event — the witness
 * counts below account for it. */

static oriel_session *re_s;
static oriel_surface *re_emit_sf;    /* the event's own surface      */
static oriel_surface *re_other_sf;   /* the bystander to destroy     */
static oriel_output  *re_out;
static bool re_kill_emitter, re_kill_other, re_destroy_output, re_destroy_session;
static bool re_destroyer_ran;
static int  re_after_calls;          /* witnesses after the destroyer */
static int  re_sig_surface, re_sig_other, re_sig_output, re_sig_session;

static void re_on_surface_sig(oriel_listener *l, void *data)
{
    (void)l;
    oriel_surface *sf = data;
    if (sf == re_emit_sf)  re_sig_surface++;
    if (sf == re_other_sf) re_sig_other++;
}

static void re_on_output_sig(oriel_listener *l, void *data)
{
    (void)l; (void)data;
    re_sig_output++;
}

static void re_on_session_sig(oriel_listener *l, void *data)
{
    (void)l; (void)data;
    re_sig_session++;
}

/* The destroyer: reacts to the MAP event naming re_emit_sf. */
static bool re_handler(oriel_session *s, const oriel_event *ev, void *ud)
{
    (void)ud;
    if (ev->type != ORIEL_EV_SURFACE_MAP) return false;
    if (!re_emit_sf || oriel_session_find_surface(s, ev->surface) != re_emit_sf)
        return false;
    if (re_kill_emitter)
        oriel_surface_kill(s, re_emit_sf);
    if (re_kill_other && re_other_sf)
        oriel_surface_kill(s, re_other_sf);
    if (re_destroy_output && re_out)
        oriel_output_destroy(s, re_out);
    if (re_destroy_session)
        oriel_session_destroy(s);
    re_destroyer_ran = true;
    return false;    /* the chain must continue: witnesses run next */
}

/* The witness: must still be called after any destroy above. */
static bool re_witness(oriel_session *s, const oriel_event *ev, void *ud)
{
    (void)s; (void)ev; (void)ud;
    re_after_calls++;
    return false;
}

static oriel_session *re_setup(oriel_listener *sig_sf, oriel_listener *sig_other)
{
    oriel_session *s = oriel_session_new(ORIEL_BACKEND_NONE);
    re_s = s;
    re_emit_sf = NULL; re_other_sf = NULL; re_out = NULL;
    re_kill_emitter = re_kill_other = re_destroy_output = re_destroy_session = false;
    re_destroyer_ran = false;
    re_after_calls = 0;
    re_sig_surface = re_sig_other = re_sig_output = re_sig_session = 0;
    /* witness first (runs after the destroyer), then the destroyer on
     * top (newest first). */
    oriel_session_add_listener(s, re_witness, NULL);
    oriel_session_add_listener(s, re_handler, NULL);
    re_emit_sf = oriel_session_add_surface(s, ORIEL_SURFACE_X11);
    re_other_sf = oriel_session_add_surface(s, ORIEL_SURFACE_X11);
    if (sig_sf)
        oriel_signal_add(oriel_surface_destroy_signal(re_emit_sf), sig_sf);
    if (sig_other)
        oriel_signal_add(oriel_surface_destroy_signal(re_other_sf), sig_other);
    return s;
}

static oriel_session *re_kill_again_s;
static oriel_surface *re_kill_again_sf;

/* Destroy-listener that kills its own (already tombstoned) surface
 * again — the §2.4 no-op — and removes itself. */
static void re_on_destroy_rekill(oriel_listener *l, void *data)
{
    (void)l;
    oriel_surface *sf = data;
    re_sig_surface++;
    oriel_signal_remove(oriel_surface_destroy_signal(sf), l);
    oriel_surface_kill(re_kill_again_s, re_kill_again_sf);   /* no-op */
}

static oriel_listener re_kill_again_l = { .notify = re_on_destroy_rekill };

static void test_reentrancy(void)
{
    oriel_listener sink_emit = { .notify = re_on_surface_sig };
    oriel_listener sink_other = { .notify = re_on_surface_sig };
    oriel_listener sink_out = { .notify = re_on_output_sig };
    oriel_listener sink_sess = { .notify = re_on_session_sig };
    oriel_event ev = { .type = ORIEL_EV_SURFACE_MAP };

    /* 1. Destroy the emitting surface inside its own handler.  The
     * kill nested-dispatches SURFACE_DESTROY, so the witness sees two
     * events; the other surface survives. */
    oriel_session *s = re_setup(&sink_emit, NULL);
    oriel_surface_id id = oriel_surface_get_id(re_emit_sf);
    ev.surface = id;
    re_kill_emitter = true;
    oriel_session_dispatch(s, &ev);
    CHECK(re_destroyer_ran);
    CHECK(re_after_calls == 2);         /* witness: nested + outer event */
    CHECK(re_sig_surface == 1);
    CHECK(oriel_session_surface_count(s) == 1);
    CHECK(oriel_session_find_surface(s, id) == NULL);
    /* the session survived and stays usable.  Re-arm the globals for
     * the fresh surface: the emitter is freed, and its address may
     * already be recycled (glibc; ASan quarantines it), so comparing
     * against the stale pointer would be meaningless. */
    re_kill_emitter = false;
    re_emit_sf = NULL;
    oriel_surface *fresh = oriel_session_add_surface(s, ORIEL_SURFACE_X11);
    CHECK(fresh);
    ev.surface = oriel_surface_get_id(fresh);
    oriel_session_dispatch(s, &ev);    /* no kill: plain pass */
    CHECK(re_after_calls == 3);
    oriel_session_destroy(s);

    /* 2. Destroy a different surface inside a callback. */
    s = re_setup(&sink_emit, &sink_other);
    re_kill_other = true;
    ev.surface = oriel_surface_get_id(re_emit_sf);
    oriel_session_dispatch(s, &ev);
    CHECK(re_destroyer_ran && re_after_calls == 2);
    CHECK(re_sig_other == 1);
    CHECK(re_sig_surface == 0);        /* the emitter survived */
    CHECK(oriel_session_surface_count(s) == 1);
    oriel_session_destroy(s);

    /* 3. Destroy an output inside a callback; assigned surfaces are
     * re-homed to the remaining output.  (No nested event dispatch on
     * this path: the witness sees only the outer event.) */
    s = re_setup(NULL, NULL);
    oriel_output_info oia = { .id = 10, .width = 100, .height = 100, .primary = true };
    oriel_output_info oib = { .id = 11, .width = 100, .height = 100 };
    oriel_output *oa = oriel_session_add_output(s, &oia);
    oriel_output *ob = oriel_session_add_output(s, &oib);
    CHECK(oa && ob);
    oriel_signal_add(oriel_output_destroy_signal(oa), &sink_out);
    /* set_output emits ORIEL_EV_SURFACE_OUTPUT (new §6 event): the
     * sink's after-count includes it -- expected +1 below. */
    oriel_surface_set_output(re_emit_sf, oa);
    CHECK(oriel_output_id(oriel_surface_output(re_emit_sf)) == 10);
    re_out = oa;
    re_destroy_output = true;
    ev.surface = oriel_surface_get_id(re_emit_sf);
    oriel_session_dispatch(s, &ev);
    CHECK(re_destroyer_ran && re_after_calls == 2);   /* set_output's
                                     SURFACE_OUTPUT + this event */
    CHECK(re_sig_output == 1);
    CHECK(oriel_session_output_count(s) == 1);
    CHECK(oriel_output_id(oriel_surface_output(re_emit_sf)) == 11);   /* re-homed */
    oriel_session_destroy(s);

    /* 4. Destroy the SESSION inside a callback: the remaining listeners
     * still run, every destroy signal fires, and after the dispatch
     * returns everything is freed (ASan verifies; s is untouchable). */
    s = re_setup(&sink_emit, &sink_other);
    oriel_output_info oic = { .id = 12, .width = 100, .height = 100 };
    oriel_output *oc = oriel_session_add_output(s, &oic);
    CHECK(oc);
    oriel_signal_add(oriel_output_destroy_signal(oc), &sink_out);
    oriel_signal_add(oriel_session_destroy_signal(s), &sink_sess);
    oriel_listener sink_ws = { .notify = re_on_output_sig };
    oriel_signal_add(oriel_workspace_destroy_signal(oriel_session_workspace(s, 0)),
                     &sink_ws);
    re_destroy_session = true;
    ev.surface = oriel_surface_get_id(re_emit_sf);
    oriel_session_dispatch(s, &ev);
    CHECK(re_destroyer_ran);
    CHECK(re_after_calls == 1);        /* witnesses ran on the way out */
    CHECK(re_sig_session == 1);
    CHECK(re_sig_surface + re_sig_other == 2);   /* both surfaces */
    CHECK(re_sig_output == 2);                   /* output + workspace */
    /* s is freed here; only the static counters remain. */

    /* 5. Kill the surface from inside its own destroy listener: the
     * tombstone makes the reentrant kill a no-op, and the listener
     * removes itself mid-emission. */
    s = re_setup(NULL, NULL);
    oriel_surface *sf = re_emit_sf;
    re_kill_again_s = s;
    re_kill_again_sf = sf;
    id = oriel_surface_get_id(sf);
    oriel_signal_add(oriel_surface_destroy_signal(sf), &re_kill_again_l);
    oriel_surface_kill(s, sf);        /* the listener re-kills: no-op */
    CHECK(re_sig_surface == 1);       /* fired once */
    CHECK(oriel_session_surface_count(s) == 1);   /* the other survives */
    CHECK(oriel_session_find_surface(s, id) == NULL);
    oriel_session_destroy(s);

    /* 6. A handler destroying one surface, plain code destroying the
     * other afterwards: both queue and free correctly. */
    s = re_setup(&sink_emit, &sink_other);
    oriel_surface *a = re_emit_sf;
    re_kill_other = true;
    ev.surface = oriel_surface_get_id(a);
    oriel_session_dispatch(s, &ev);   /* handler kills the other */
    CHECK(re_sig_other == 1 && re_sig_surface == 0);
    oriel_surface_kill(s, a);
    CHECK(re_sig_surface == 1);
    CHECK(oriel_session_surface_count(s) == 0);
    oriel_session_destroy(s);
}

/* ---- tombstone battery: every public fn on a just-destroyed object ------------
 *
 * Inside a hand-rolled dispatch callback, destroy the object, then call
 * every public function taking it: mutators must no-op (focus_surface
 * used to RELINK the queued surface — the UAF this guards), getters
 * must return the NULL-argument value.  After the dispatch returns
 * (the graveyard flush freed everything), arrange and iterate: ASan
 * aborts on any touch of freed memory. */

static oriel_surface   *t2_victim, *t2_bystander;
static oriel_output   *t2_out;
static oriel_workspace *t2_ws_dead;
static oriel_surface_id t2_victim_id;
static int  t2_phase;      /* 0 surface, 1 output, 2 workspace        */
static bool t2_ran;

static bool t2_handler(oriel_session *s, const oriel_event *ev, void *ud)
{
    (void)ud;
    if (ev->type != ORIEL_EV_KEY) return false;
    t2_ran = true;

    if (t2_phase == 0) {
        oriel_surface *v = t2_victim;
        oriel_surface_kill(s, v);            /* tombstoned + queued */
        /* mutators: all no-ops */
        oriel_session_focus_surface(s, v);   /* the relink UAF, if unguarded */
        CHECK(!oriel_surface_set_output(v, NULL));   /* tombstoned: no-op */
        oriel_surface_set_geometry(s, v, 1, 2, 3, 4);
        CHECK(!oriel_surface_set_workspace(v, oriel_session_workspace(s, 1)));
        oriel_surface_close(s, v);
        oriel_surface_kill(s, v);
        /* getters: NULL-argument values */
        CHECK(oriel_surface_get_info(v) == NULL);
        CHECK(oriel_surface_get_id(v) == 0);
        CHECK(oriel_surface_output(v) == NULL);
        CHECK(oriel_surface_workspace(v) == NULL);
        CHECK(oriel_session_next_surface(s, v) == NULL);
        CHECK(oriel_session_find_surface(s, t2_victim_id) == NULL);
        CHECK(oriel_workspace_next_surface(oriel_session_workspace(s, 0), v) == NULL);
        /* the one documented exception: reachable for self-removal */
        CHECK(oriel_surface_destroy_signal(v) != NULL);
        CHECK(oriel_session_surface_count(s) == 1);
    } else if (t2_phase == 1) {
        oriel_output *o = t2_out;
        oriel_output_destroy(s, o);          /* tombstoned + queued */
        CHECK(oriel_output_get_info(o) == NULL);
        CHECK(oriel_output_id(o) == 0);
        CHECK(oriel_output_visible_workspace(o) == NULL);
        CHECK(!oriel_output_show_workspace(o, oriel_session_workspace(s, 2)));   /* no-op */
        CHECK(oriel_session_next_output(s, o) == NULL);
        CHECK(oriel_session_find_output(s, 50) == NULL);
        CHECK(oriel_output_destroy(s, o) == true);  /* second: no-op */
        CHECK(oriel_output_destroy_signal(o) != NULL);
        CHECK(oriel_session_output_count(s) == 0);
    } else if (t2_phase == 2) {
        oriel_workspace *ws = t2_ws_dead;    /* ws 7 of 9 */
        CHECK(oriel_session_set_workspace_count(s, 5) == true);
        CHECK(oriel_workspace_state(ws) == NULL);
        CHECK(oriel_session_workspace(s, 7) == NULL);
        CHECK(oriel_workspace_surface_count(ws) == 0);
        CHECK(oriel_workspace_first_surface(ws) == NULL);
        CHECK(oriel_workspace_next_surface(ws, NULL) == NULL);
        CHECK(oriel_workspace_destroy_signal(ws) != NULL);
        CHECK(oriel_session_workspace_count(s) == 5);
    }
    return false;
}

static void test_tombstone_battery(void)
{
    oriel_event ev = { .type = ORIEL_EV_KEY };
    oriel_session *s = oriel_session_new(ORIEL_BACKEND_NONE);
    CHECK(s);
    oriel_session_add_listener(s, t2_handler, NULL);
    oriel_output_info oi = { .id = 50, .width = 800, .height = 600,
                             .primary = true };
    t2_out = oriel_session_add_output(s, &oi);
    CHECK(t2_out);
    t2_victim = oriel_session_add_surface(s, ORIEL_SURFACE_X11);
    t2_bystander = oriel_session_add_surface(s, ORIEL_SURFACE_X11);
    CHECK(t2_victim && t2_bystander);
    t2_victim_id = oriel_surface_get_id(t2_victim);
    t2_ws_dead = oriel_session_workspace(s, 7);
    CHECK(t2_ws_dead);

    /* Phase 0: surface functions inside the callback... */
    t2_phase = 0; t2_ran = false;
    oriel_session_dispatch(s, &ev);
    CHECK(t2_ran);
    /* ...and arrange + iterate AFTER the flush freed the victim. */
    oriel_session_arrange(s);
    oriel_surface *it;
    size_t n = 0;
    for (it = oriel_session_first_surface(s); it;
         it = oriel_session_next_surface(s, it))
        n++;
    CHECK(n == 1);
    CHECK(oriel_session_find_surface(
              s, oriel_surface_get_id(t2_bystander)) == t2_bystander);
    CHECK(oriel_session_focus_at(s, 10, 10) != NULL);

    /* Phase 1: output functions. */
    t2_phase = 1; t2_ran = false;
    oriel_session_dispatch(s, &ev);
    CHECK(t2_ran);
    oriel_session_arrange(s);
    n = 0;
    for (oriel_output *o = oriel_session_first_output(s); o;
         o = oriel_session_next_output(s, o))
        n++;
    CHECK(n == 0);
    CHECK(oriel_session_primary_output(s) == NULL);

    /* Phase 2: workspace functions (shrink kills ws 5..8). */
    t2_phase = 2; t2_ran = false;
    oriel_session_dispatch(s, &ev);
    CHECK(t2_ran);
    oriel_session_arrange(s);
    for (int i = 0; i < 5; i++)
        CHECK(oriel_workspace_state(oriel_session_workspace(s, i)) != NULL);
    CHECK(oriel_session_workspace(s, 5) == NULL);

    oriel_session_destroy(s);
}

/* ---- audit regressions (docs/AUDIT.md, Phase 0/1 re-verification) --------- */

/* A1: oriel_loop_destroy must unblock the signals its watches blocked.
 * The old restore was guarded by sigismember(&set, 0) -- signal 0 is
 * invalid, the call returns -1, the guard never fired, and every
 * watched signal stayed blocked after the loop was gone. */
static void audit_sig_cb(int signo, void *ud)
{
    (void)signo;
    (void)ud;
}

static void test_destroy_unblocks_signals(void)
{
    sigset_t cur;
    oriel_loop *l = oriel_loop_new();
    CHECK(l);
    CHECK(oriel_loop_watch_signal(l, SIGUSR1, audit_sig_cb, NULL));
    oriel_loop_destroy(l);
    sigprocmask(SIG_UNBLOCK, NULL, &cur);   /* read the current mask */
    CHECK(!sigismember(&cur, SIGUSR1));
}

/* A2: an idle that adds another idle -- the chain must finish before
 * the loop sleeps.  A 150 ms watchdog timer fails the test if it did
 * not (pre-fix: step 2 never runs, the loop blocks in poll()). */
static int idle_chain_done;

static void idle_chain_step2(void *ud)
{
    idle_chain_done = 1;
    oriel_loop_stop((oriel_loop *)ud);
}

static void idle_chain_step1(void *ud)
{
    oriel_loop_add_idle((oriel_loop *)ud, idle_chain_step2, ud);
}

static void idle_chain_watchdog(void *ud)
{
    CHECK(idle_chain_done);   /* chain starved: step 2 never ran */
    oriel_loop_stop((oriel_loop *)ud);
}

static void test_idle_chain_before_sleep(void)
{
    idle_chain_done = 0;
    oriel_loop *l = oriel_loop_new();
    CHECK(l);
    CHECK(oriel_loop_add_idle(l, idle_chain_step1, l));
    CHECK(oriel_loop_add_timer(l, 150, idle_chain_watchdog, l));
    oriel_loop_run(l);
    CHECK(idle_chain_done);
    oriel_loop_destroy(l);
}

/* A4: oriel_loop_poll_once from inside a callback must be refused -- a
 * nested pass rebuilds the poll snapshot the outer dispatch is
 * walking and re-dispatches live sources. */
static int poll_once_reentered;

static void reent_pipe_cb(int fd, uint32_t revents, void *ud)
{
    (void)fd;
    (void)revents;
    oriel_loop *l = ud;
    poll_once_reentered++;
    if (poll_once_reentered > 1)
        return;                    /* nested call reached us: failure */
    oriel_loop_poll_once(l);       /* must be a no-op here */
}

static void test_nested_poll_once_refused(void)
{
    oriel_loop *l = oriel_loop_new();
    CHECK(l);
    int pfd[2];
    CHECK(pipe(pfd) == 0);
    char c = 'x';
    CHECK(write(pfd[1], &c, 1) == 1);
    CHECK(oriel_loop_watch_fd(l, pfd[0], POLLIN, reent_pipe_cb, l));
    poll_once_reentered = 0;
    oriel_loop_poll_once(l);
    CHECK(poll_once_reentered == 1);
    close(pfd[0]);
    close(pfd[1]);
    oriel_loop_destroy(l);
}

/* A6: an out-of-range signo must be rejected up front, not accepted as
 * a watch that can never fire (sigaddset silently ignores it and the
 * empty mask is a valid signalfd mask). */
static void test_watch_signal_validation(void)
{
    oriel_loop *l = oriel_loop_new();
    CHECK(l);
    CHECK(!oriel_loop_watch_signal(l, 0, audit_sig_cb, NULL));
    CHECK(!oriel_loop_watch_signal(l, -5, audit_sig_cb, NULL));
    CHECK(!oriel_loop_watch_signal(l, 999999, audit_sig_cb, NULL));
    CHECK(!oriel_loop_watch_signal(l, SIGKILL, audit_sig_cb, NULL));
    CHECK(oriel_loop_watch_signal(l, SIGUSR2, audit_sig_cb, NULL));
    oriel_loop_destroy(l);
}

/* ---- audit regressions, batch 2: ipc / config (docs/AUDIT.md) -------------- */

/* B4: a server that dies mid-reply must surface as an error, not
 * success with a truncated payload.  A forked child plays the broken
 * server; the parent waits until the socket ACCEPTS a connection so
 * the client's call really talks to it (a dead socket would give a
 * vacuous ECONNREFUSED = -1). */
static bool wait_socket_accepts(const char *path)
{
    for (int i = 0; i < 100; i++) {
        int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd >= 0) {
            struct sockaddr_un a = { .sun_family = AF_UNIX };
            snprintf(a.sun_path, sizeof(a.sun_path), "%s", path);
            if (connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0) {
                close(fd);
                return true;
            }
            close(fd);
        }
        usleep(50000);
    }
    return false;
}

static pid_t fake_server_reply_then_die(const char *path, const char *bytes,
                                       size_t len)
{
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        /* child: the broken server */
        alarm(10);
        signal(SIGPIPE, SIG_IGN);
        int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        struct sockaddr_un a = { .sun_family = AF_UNIX };
        snprintf(a.sun_path, sizeof(a.sun_path), "%s", path);
        unlink(path);
        if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0) _exit(3);
        if (listen(fd, 4) < 0) _exit(3);
        /* Accept until a connection actually speaks: the parent's
         * liveness probe connects and closes silently and must not
         * consume the one conversation we serve. */
        for (;;) {
            int c = accept(fd, NULL, NULL);
            if (c < 0) _exit(3);
            char req[512];
            ssize_t n = read(c, req, sizeof(req));
            if (n <= 0) {
                close(c);   /* the probe: ignore it */
                continue;
            }
            /* the request is consumed, so the client's send cannot get
             * a spurious ECONNRESET (that path already returns -1) */
            if (len)
                (void)!write(c, bytes, len);
            usleep(50000);   /* let the client block in read() */
            close(c);
            close(fd);
            _exit(0);
        }
    }
    CHECK(wait_socket_accepts(path));
    return pid;
}

static void test_ipc_truncated_replies(void)
{
    char path[96];
    snprintf(path, sizeof(path), "/tmp/oriel-audit-ipc-%ld.sock",
             (long)getpid());
    oriel_buffer b;
    int st = 0;

    /* line mode: server closes with no reply at all */
    pid_t pid = fake_server_reply_then_die(path, NULL, 0);
    oriel_buffer_init(&b);
    CHECK(oriel_ipc_call(path, "ping", &b) == -1);
    oriel_buffer_free(&b);
    waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);

    /* v2: full 8-byte header claiming a 100-byte payload, then 10
     * bytes and EOF -- the client must not report success */
    unsigned char hdr[18];
    memcpy(hdr, "ORI1", 4);
    hdr[4] = 100; hdr[5] = 0; hdr[6] = 0; hdr[7] = 0;
    memset(hdr + 8, 'x', 10);
    pid = fake_server_reply_then_die(path, (const char *)hdr, sizeof(hdr));
    oriel_buffer_init(&b);
    CHECK(oriel_ipc_call_v2(path, "ping", &b) == -1);
    oriel_buffer_free(&b);
    waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

/* B7: a second server on an existing path must not silently steal the
 * first one's socket.  The first server runs as a live, serving child
 * (new + handler + attach + loop) so the probe faces a real peer. */
static int steal_ping(const char *request, oriel_buffer *resp, void *ud)
{
    (void)request;
    (void)ud;
    oriel_buffer_puts(resp, "pong");
    return 0;
}

static void test_ipc_no_socket_steal(void)
{
    char path[96];
    snprintf(path, sizeof(path), "/tmp/oriel-audit-steal-%ld.sock",
             (long)getpid());
    unlink(path);

    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        alarm(15);                       /* child: never hang the suite */
        oriel_ipc_server *srv = oriel_ipc_new(path, "audit-a");
        if (!srv) _exit(3);
        oriel_ipc_set_handler(srv, steal_ping, NULL);
        oriel_loop *l = oriel_loop_new();
        if (!l || !oriel_ipc_attach(srv, l)) _exit(3);
        oriel_loop_run(l);
        oriel_loop_destroy(l);
        oriel_ipc_destroy(srv);
        _exit(0);
    }
    /* wait for the socket to appear */
    for (int i = 0; i < 100; i++) {
        struct stat st;
        if (stat(path, &st) == 0 && S_ISSOCK(st.st_mode)) break;
        usleep(50000);
    }
    oriel_buffer b;
    oriel_buffer_init(&b);
    CHECK(oriel_ipc_call(path, "ping", &b) == 0);   /* the peer is live */
    oriel_buffer_free(&b);

    oriel_ipc_server *b_srv = oriel_ipc_new(path, "audit-b");
    if (b_srv) {
        CHECK(b_srv == NULL);   /* the bug: B stole A's socket */
        oriel_ipc_destroy(b_srv);
    } else {
        oriel_buffer b2;
        oriel_buffer_init(&b2);
        CHECK(oriel_ipc_call(path, "ping", &b2) == 0);  /* A still owns it */
        oriel_buffer_free(&b2);
    }
    kill(pid, SIGTERM);
    int st = 0;
    waitpid(pid, &st, 0);

    /* the dead server's socket must not block the next one */
    oriel_ipc_server *c = oriel_ipc_new(path, "audit-c");
    CHECK(c);
    oriel_ipc_destroy(c);
}

/* B5: two configs iterated interleaved must not corrupt each other's
 * bindings (oriel_binding used to be one shared static). */
static void test_config_two_instances(void)
{
    char p1f[64], p2f[64];
    snprintf(p1f, sizeof(p1f), "/tmp/oriel-audit-c1-%ld", (long)getpid());
    snprintf(p2f, sizeof(p2f), "/tmp/oriel-audit-c2-%ld", (long)getpid());
    FILE *f = fopen(p1f, "w");
    CHECK(f);
    if (f) { fputs("bind Mod4+1 = ws1\nbind Mod4+2 = ws2\n", f); fclose(f); }
    f = fopen(p2f, "w");
    CHECK(f);
    if (f) { fputs("bind Mod4+a = exec a\nbind Mod4+b = exec b\n", f); fclose(f); }

    oriel_config *c1 = oriel_config_new();
    oriel_config *c2 = oriel_config_new();
    CHECK(c1 && c2);
    CHECK(oriel_config_load_file(c1, p1f));
    CHECK(oriel_config_load_file(c2, p2f));
    size_t p1 = 0, p2 = 0;
    oriel_binding b1, b2;
    CHECK(oriel_config_next_binding(c1, &p1, &b1));
    CHECK(oriel_config_next_binding(c2, &p2, &b2));
    CHECK(strcmp(b1.action, "ws1") == 0);    /* c2's iteration must not
                                                overwrite c1's binding */
    CHECK(strcmp(b2.action, "exec a") == 0);
    CHECK(oriel_config_next_binding(c1, &p1, &b1));
    CHECK(oriel_config_next_binding(c2, &p2, &b2));
    CHECK(strcmp(b1.action, "ws2") == 0);
    CHECK(strcmp(b2.action, "exec b") == 0);
    CHECK(!oriel_config_next_binding(c1, &p1, &b1));
    CHECK(!oriel_config_next_binding(c2, &p2, &b2));
    oriel_config_destroy(c1);
    oriel_config_destroy(c2);
    unlink(p1f);
    unlink(p2f);
}

int main(void)
{
    oriel_init();
    test_list();
    test_signal();
    test_buffer();
    test_map();
    test_map_tombstone_fill();
    test_dispatch_mutation();
    test_timer_delete_alignment();
    test_idle_before_sleep();
    test_config();
    test_log();
    test_loop();
    test_session();
    test_session_listeners();
    test_destroy_signals();
    test_reentrancy();
    test_tombstone_battery();
    test_destroy_unblocks_signals();
    test_idle_chain_before_sleep();
    test_nested_poll_once_refused();
    test_watch_signal_validation();
    test_ipc_truncated_replies();
    test_ipc_no_socket_steal();
    test_config_two_instances();
    test_ipc();
    oriel_fini();
    printf("test_core: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
