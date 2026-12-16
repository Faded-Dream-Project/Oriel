/* Wayland session glue — connects a session to a compositor through the
 * libwayland-based client layer and fills the session's output list from
 * wl_output mode events.  Nested compositor / panel / bar roles (v0.3)
 * build on this foundation.
 */
#include "wl_int.h"

#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <poll.h>

#include "oriel/log.h"
#include "oriel/util.h"
#include "oriel/session.h"
#include "oriel/loop.h"
#include "wm/session_int.h"

typedef struct wl_client_ctx {
    oriel_session *session;
    oriel_wl_conn *conn;
    uint32_t loop_watch;      /* fd watch on the wl socket */
    size_t   n_outputs;
} wl_client_ctx;

/* wl_output current mode -> oriel_output. */
static void on_output_mode(oriel_wl_conn *c, void *wl_output,
                           int32_t width, int32_t height, int32_t refresh,
                           void *ud)
{
    wl_client_ctx *ctx = ud;
    oriel_wl__conn_set_session(ctx->conn, ctx->session);
    ORIEL_UNUSED(c);
    ORIEL_UNUSED(refresh);
    if (!ctx->session) {
        ORIEL_UNUSED(wl_output);
        return;
    }

    oriel_output_info info;
    memset(&info, 0, sizeof(info));
    snprintf(info.name, sizeof(info.name), "wayland-%zu", ctx->n_outputs);
    info.width = width;
    info.height = height;
    info.primary = ctx->n_outputs == 0;
    info.id = (uint32_t)(ctx->n_outputs + 1);
    oriel_session_add_output(ctx->session, &info);
    ctx->n_outputs++;

    oriel_event ev = {
        .type = ORIEL_EV_OUTPUT_ADD,
        .output = info.id,
    };
    oriel_session_dispatch(ctx->session, &ev);
    oriel_info("wl: output %zux%d+%d discovered", (size_t)width, height, refresh);
}

/* Loop callback: the compositor socket is readable. */
static void wl_fd_ready(int fd, uint32_t revents, void *ud)
{
    wl_client_ctx *ctx = ud;
    ORIEL_UNUSED(fd);
    if (revents & (POLLHUP | POLLERR)) {
        oriel_error("wl: compositor connection lost");
        oriel_session_stop(ctx->session);
        return;
    }
    oriel_wl_dispatch(ctx->conn);
}

static void wl_teardown_hook(oriel_session *s);

bool oriel_wl_session_connect(oriel_session *s, const char *socket_name)
{
    if (!s) return false;
    oriel_wl_conn *c = oriel_wl_connect(socket_name);
    if (!c) return false;

    wl_client_ctx *ctx = oriel_xcalloc(1, sizeof(*ctx));
    ctx->session = s;
    ctx->conn = c;

    oriel_wl_set_globals_handler(c, NULL, NULL);
    oriel_wl__conn_set_mode_handler(c, on_output_mode, ctx);

    /* Initial roundtrip: enumerate globals. */
    if (oriel_wl_roundtrip(c) < 0) {
        oriel_error("wl: initial roundtrip failed");
        free(ctx);
        oriel_wl_disconnect(c);
        return false;
    }

    /* Bind outputs and pick up their current modes. */
    oriel_wl__bind_outputs(c);
    oriel_wl_roundtrip(c);

    /* Watch the connection on the session loop. */
    ctx->loop_watch = oriel_loop_watch_fd(oriel_session_loop(s),
                                          oriel_wl_fd(c), POLLIN,
                                          wl_fd_ready, ctx);

    oriel_session_set_backend_priv(s, ctx);
    oriel_session_set_teardown(s, wl_teardown_hook);
    oriel_info("wl: session connected (%zu globals, %zu outputs)",
               oriel_wl_global_count(c), oriel_session_output_count(s));
    return true;
}

static void wl_teardown_hook(oriel_session *s)
{
    oriel_wl_session_disconnect(s);
}

void oriel_wl_session_disconnect(oriel_session *s)
{
    if (!s) return;
    wl_client_ctx *ctx = oriel_session_backend_priv(s);
    if (!ctx) return;
    if (ctx->loop_watch)
        oriel_loop_unwatch_fd(oriel_session_loop(s), ctx->loop_watch);
    oriel_wl_disconnect(ctx->conn);
    free(ctx);
    oriel_session_set_backend_priv(s, NULL);
    oriel_session_set_teardown(s, NULL);
}
