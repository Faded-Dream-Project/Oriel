/* Wayland client-side session glue.
 *
 * When Oriel runs as a Wayland *client* (nested compositor, panel, bar,
 * tray tool), this file binds the wire foundation to the session model:
 * it connects, discovers globals, translates wl_output geometry into
 * oriel_output entries and pipes events into the session dispatch.
 *
 * Full compositor-side Wayland (wl_surface trees, xdg-shell as the
 * server, wlr-layer-shell as the server) is staged in Roadmap.md.
 */
#include "wire.h"

#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#include "oriel/log.h"
#include "oriel/util.h"
#include "oriel/session.h"
#include "wm/session_int.h"

/* ---- per-connection state --------------------------------------------------- */

typedef struct wl_client_ctx {
    oriel_session *session;
    oriel_wl_conn *conn;
    uint32_t wl_output_ids[16];    /* registry names of wl_outputs */
    size_t   n_wl_outputs;
} wl_client_ctx;

static void on_global(const oriel_wl_global *g, void *ud)
{
    wl_client_ctx *ctx = ud;
    oriel_debug("wl: global %u: %s v%u", g->id, g->iface, g->version);

    if (strcmp(g->iface, "wl_output") == 0 &&
        ctx->n_wl_outputs < ORIEL_ARRAY_LEN(ctx->wl_output_ids)) {
        ctx->wl_output_ids[ctx->n_wl_outputs++] = g->id;
        /* wl_output geometry arrives on bind; record the name for now and
         * let the output entry appear once geometry lands (v0.2). */
    }
    /* Globals the toolkit cares about later: wl_seat, wl_shm,
     * wl_compositor, xdg_wm_base, zwlr_layer_shell_v1. */
}

static void on_wl_output_event(oriel_wl_conn *c, const oriel_wl_event *ev, void *ud)
{
    wl_client_ctx *ctx = ud;
    ORIEL_UNUSED(c);
    /* wl_output events: 0=geometry 1=mode 2=done 3=scale. */
    if (ev->opcode == 1 && ev->size >= 12) {   /* mode */
        uint32_t flags = ((const uint32_t *)ev->data)[2];
        if (flags & 1) {   /* WL_OUTPUT_MODE_CURRENT */
            int32_t w = (int32_t)((const uint32_t *)ev->data)[0];
            int32_t h = (int32_t)((const uint32_t *)ev->data)[1];
            if (ctx->session) {
                oriel_output_info info;
                memset(&info, 0, sizeof(info));
                snprintf(info.name, sizeof(info.name), "wayland-%zu",
                         ctx->n_wl_outputs);
                info.width = w;
                info.height = h;
                info.primary = ctx->n_wl_outputs == 0;
                info.id = (uint32_t)(ctx->n_wl_outputs + 1);
                oriel_session_add_output(ctx->session, &info);
                ctx->n_wl_outputs++;
                oriel_info("wl: output %zux%u discovered", (size_t)w, h);
            }
        }
    }
}

/* Bind a registry global into a live proxy object with an event handler. */
static bool wl_bind_global(wl_client_ctx *ctx, const oriel_wl_global *g,
                           oriel_wl_event_cb cb)
{
    /* wl_registry.bind: opcode 0, args (name, interface-string, version, new_id). */
    oriel_wl_request *r = oriel_wl_req(ctx->conn, ORIEL_WL_REGISTRY_ID, 0);
    oriel_wl_put_int(r, (int32_t)g->id);
    oriel_wl_put_string(r, g->iface);
    uint32_t id = oriel_wl_new_id(ctx->conn);
    oriel_wl_put_int(r, (int32_t)g->version);   /* use advertised version */
    oriel_wl_put_new_id(r, id);
    oriel_wl_set_event_handler(ctx->conn, id, cb, ctx);
    return oriel_wl_send(r) == 0;
}

/* ---- session integration ------------------------------------------------------ */

void oriel_wl_session_disconnect(oriel_session *s);

static void wl_teardown_hook(oriel_session *s)
{
    oriel_wl_session_disconnect(s);
}

void oriel_wl_session_disconnect(oriel_session *s)
{
    if (!s) return;
    wl_client_ctx *ctx = oriel_session_backend_priv(s);
    if (!ctx) return;
    oriel_wl_disconnect(ctx->conn);
    free(ctx);
    oriel_session_set_backend_priv(s, NULL);
    oriel_session_set_teardown(s, NULL);
}

bool oriel_wl_session_connect(oriel_session *s, const char *socket_name)
{
    if (!s) return false;
    oriel_wl_conn *c = oriel_wl_connect(socket_name);
    if (!c) return false;

    wl_client_ctx *ctx = oriel_xcalloc(1, sizeof(*ctx));
    ctx->session = s;
    ctx->conn = c;
    oriel_wl_set_globals_handler(c, on_global, ctx);

    if (oriel_wl_roundtrip(c) < 0) {
        oriel_error("wl: initial roundtrip failed");
        free(ctx);
        oriel_wl_disconnect(c);
        return false;
    }

    /* Bind every wl_output so their geometry events fill the session. */
    size_t ng = oriel_wl_global_count(c);
    for (size_t i = 0; i < ng; i++) {
        const oriel_wl_global *g = oriel_wl_global_at(c, i);
        if (g && strcmp(g->iface, "wl_output") == 0)
            wl_bind_global(ctx, g, on_wl_output_event);
    }
    oriel_wl_roundtrip(c);

    oriel_session_set_backend_priv(s, ctx);
    oriel_session_set_teardown(s, wl_teardown_hook);
    oriel_info("wl: session connected (%zu globals, %zu outputs)",
               ng, oriel_session_output_count(s));
    return true;
}

