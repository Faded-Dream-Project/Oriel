/* Notification center — see include/oriel/notify.h.
 *
 * Storage is an intrusive list on the session loop: submit appends,
 * expiry is one repeating timer that scans for expired entries (a heap
 * would be over-engineering for the ~dozens of live notifications a DE
 * shows).  Everything is O(n) in notification count, n is small.
 */
#include "oriel/notify.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#include "oriel/log.h"
#include "oriel/util.h"
#include "oriel/event.h"
#include "oriel/buffer.h"
#include "oriel/loop.h"
#include "oriel/list.h"

/* Expiry scan period: fine enough for second-granularity expiries while
 * staying off the hot path (250 wakeups/second would be silly). */
#define NC_SCAN_MS  250
/* Default expiry when the submitter passes -1 (freedesktop default). */
#define NC_DEFAULT_EXPIRE_MS 5000

#include "wm/session_priv.h"   /* oriel_object base + §2.4 ctx */

struct oriel_notify_center {
    oriel_object   obj;      /* base: destroy + tombstone          */
    oriel_grave    grave;
    oriel_session *session;   /* dispatch target (may be NULL)     */
    oriel_list     active;    /* oriel_notification.link, oldest first */
    size_t         count;
    uint32_t       next_id;   /* ids start at 1; 0 is the error value */
    uint32_t       scan_timer;/* loop timer id (0 = no loop)         */
};

/* ---- internals -------------------------------------------------------------- */

static void nc_dispatch(oriel_notify_center *nc, oriel_event_type t,
                        const oriel_notification *n, uint32_t reason)
{
    if (!nc->session)
        return;
    oriel_event ev = {
        .type = t,
        .u.notify = { .n = n, .reason = reason },
    };
    oriel_session_dispatch(nc->session, &ev);
}

/* The repeating expiry scan: close everything past its deadline. */
static void nc_scan(void *ud)
{
    oriel_notify_center *nc = ud;
    int64_t now = oriel_now_ms();
    oriel_list_link *p, *tmp;
    oriel_list_foreach_safe(&nc->active, p, tmp) {
        oriel_notification *n =
            oriel_list_entry(p, oriel_notification, link);
        if (n->expire_ms > 0 && now - n->created_ms >= n->expire_ms) {
            oriel_list_unlink(&n->link);
            nc->count--;
            nc_dispatch(nc, ORIEL_EV_NOTIFY_REMOVE, n, 1 /* expired */);
            if (!n->obj.tombstoned) {
                n->obj.tombstoned = true;
                oriel_signal_emit(&n->obj.destroy, n);
            }
            free(n->app_name);
            free(n->summary);
            free(n->body);
            free(n->icon_key);
            free(n);
        }
    }
}

static char *nc_strdup_or_empty(const char *s)
{
    return oriel_xstrdup(s ? s : "");
}

/* ---- public API -------------------------------------------------------------- */

static void notify_obj_free(void *p) { free(p); }
static const oriel_object_type notify_type =
    { "oriel_notify_center", notify_obj_free };

static const oriel_object_type notification_type = {
    .name = "oriel_notification",
    .free_ = NULL,   /* freed inline with its strings */
};

oriel_notify_center *oriel_notify_new(oriel_session *s)
{
    oriel_notify_center *nc = oriel_xcalloc(1, sizeof(*nc));
    oriel_object_init(&nc->obj, &notify_type, s ? &s->ctx : NULL);
    nc->session = s;
    nc->next_id = 1;
    oriel_list_init(&nc->active);
    if (s) {
        oriel_loop *loop = oriel_session_loop(s);
        if (loop)
            nc->scan_timer = oriel_loop_add_interval(
                loop, NC_SCAN_MS, NC_SCAN_MS, nc_scan, nc);
    }
    return nc;
}

oriel_signal *oriel_notification_destroy_signal(oriel_notification *n)
{
    return n ? &n->obj.destroy : NULL;
}

oriel_signal *oriel_notify_destroy_signal(oriel_notify_center *nc)
{
    return nc ? &nc->obj.destroy : NULL;
}

void oriel_notify_destroy(oriel_notify_center *nc)
{
    if (!nc)
        return;
    if (nc->obj.tombstoned)
        return;
    oriel_object_begin_destroy(&nc->obj);
    if (nc->scan_timer && nc->session) {
        oriel_loop *loop = oriel_session_loop(nc->session);
        if (loop)
            oriel_loop_del_timer(loop, nc->scan_timer);
    }
    oriel_list_link *p, *tmp;
    oriel_list_foreach_safe(&nc->active, p, tmp) {
        oriel_notification *n =
            oriel_list_entry(p, oriel_notification, link);
        oriel_list_unlink(&n->link);
        if (!n->obj.tombstoned) {
            n->obj.tombstoned = true;
            oriel_signal_emit(&n->obj.destroy, n);
        }
        free(n->app_name);
        free(n->summary);
        free(n->body);
        free(n->icon_key);
        free(n);
    }
    oriel_object_release(&nc->obj, &nc->grave);
}

uint32_t oriel_notify_submit(oriel_notify_center *nc,
                             const char *app_name, const char *summary,
                             const char *body, const char *icon_key,
                             oriel_notify_urgency urgency,
                             int32_t expire_ms, uint32_t replaces_id)
{
    if (!nc || !summary || !*summary)
        return 0;

    /* Replacement: keep the id, refresh the content and the clock (the
     * freedesktop semantic — "update in place, reuse the id"). */
    oriel_notification *n = NULL;
    if (replaces_id) {
        oriel_list_link *p;
        oriel_list_foreach(&nc->active, p) {
            oriel_notification *cur =
                oriel_list_entry(p, oriel_notification, link);
            if (cur->id == replaces_id) {
                n = cur;
                break;
            }
        }
    }
    if (n) {
        free(n->app_name);
        free(n->summary);
        free(n->body);
        free(n->icon_key);
        n->app_name  = nc_strdup_or_empty(app_name);
        n->summary   = oriel_xstrdup(summary);
        n->body      = nc_strdup_or_empty(body);
        n->icon_key  = nc_strdup_or_empty(icon_key);
        n->urgency   = urgency;
        n->expire_ms = expire_ms < 0 ? NC_DEFAULT_EXPIRE_MS : expire_ms;
        n->created_ms = oriel_now_ms();
        nc_dispatch(nc, ORIEL_EV_NOTIFY_UPDATE, n, 0);
        return n->id;
    }

    n = oriel_xcalloc(1, sizeof(*n));
    oriel_object_init(&n->obj, &notification_type, NULL);
    n->id         = nc->next_id++;
    n->app_name   = nc_strdup_or_empty(app_name);
    n->summary    = oriel_xstrdup(summary);
    n->body       = nc_strdup_or_empty(body);
    n->icon_key   = nc_strdup_or_empty(icon_key);
    n->urgency    = urgency;
    n->expire_ms  = expire_ms < 0 ? NC_DEFAULT_EXPIRE_MS : expire_ms;
    n->created_ms = oriel_now_ms();
    oriel_list_append(&nc->active, &n->link);
    nc->count++;
    nc_dispatch(nc, ORIEL_EV_NOTIFY_ADD, n, 0);
    oriel_debug("notify: id %u '%s' (expire %d ms)",
                n->id, n->summary, n->expire_ms);
    return n->id;
}

const oriel_notification *oriel_notify_get(const oriel_notify_center *nc,
                                           uint32_t id)
{
    if (!nc)
        return NULL;
    oriel_list_link *p;
    oriel_list_foreach(&nc->active, p) {
        const oriel_notification *n =
            oriel_list_entry(p, const oriel_notification, link);
        if (n->id == id)
            return n;
    }
    return NULL;
}

void oriel_notify_close(oriel_notify_center *nc, uint32_t id)
{
    if (!nc)
        return;
    oriel_list_link *p;
    oriel_list_foreach(&nc->active, p) {
        oriel_notification *n =
            oriel_list_entry(p, oriel_notification, link);
        if (n->id == id) {
            oriel_list_unlink(&n->link);
            nc->count--;
            nc_dispatch(nc, ORIEL_EV_NOTIFY_REMOVE, n, 0 /* closed */);
            if (!n->obj.tombstoned) {
                n->obj.tombstoned = true;
                oriel_signal_emit(&n->obj.destroy, n);
            }
            free(n->app_name);
            free(n->summary);
            free(n->body);
            free(n->icon_key);
            free(n);
            return;
        }
    }
}

size_t oriel_notify_count(const oriel_notify_center *nc)
{
    return nc ? nc->count : 0;
}

const oriel_notification *oriel_notify_first(const oriel_notify_center *nc)
{
    if (!nc || oriel_list_empty(&nc->active))
        return NULL;
    return oriel_list_entry(nc->active.next, oriel_notification, link);
}

const oriel_notification *oriel_notify_next(const oriel_notify_center *nc,
                                            const oriel_notification *n)
{
    if (!nc || !n || n->link.next == &nc->active)
        return NULL;
    return oriel_list_entry(n->link.next, oriel_notification, link);
}

/* ---- IPC helper --------------------------------------------------------------- */

/* "notify <summary>" or "notify <summary> | <body>"; urgency via a
 * leading "!" (critical) — small, scriptable, documented in ipc.h. */
int oriel_notify_ipc(const char *request, oriel_buffer *resp, void *nc_)
{
    oriel_notify_center *nc = nc_;
    if (!nc || strncmp(request, "notify ", 7) != 0) {
        oriel_buffer_puts(resp, "err notify-usage\n");
        return 1;
    }
    const char *arg = request + 7;
    oriel_notify_urgency urg = ORIEL_NOTIFY_NORMAL;
    if (*arg == '!') {          /* "!summary" = critical */
        urg = ORIEL_NOTIFY_CRITICAL;
        arg++;
    }
    const char *sep = strstr(arg, " | ");
    if (sep) {
        char *summary = oriel_xstrndup(arg, (size_t)(sep - arg));
        uint32_t id = oriel_notify_submit(nc, "ipc", summary, sep + 3,
                                          "", urg, -1, 0);
        free(summary);
        oriel_buffer_printf(resp, "ok %u\n", id);
        return 0;
    }
    uint32_t id = oriel_notify_submit(nc, "ipc", arg, "", "", urg, -1, 0);
    oriel_buffer_printf(resp, "ok %u\n", id);
    return 0;
}
