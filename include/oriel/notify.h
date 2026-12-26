/* Oriel notification center — backend-neutral desktop notifications.
 *
 * A DE needs notifications even before it has a DBus daemon (and X11
 * desktops historically run without one).  Oriel's center is a pure
 * session-level service: the DE (or any client) submits notifications
 * through this API or the IPC helper, the center stores them, runs
 * expiry timers on the session loop, and dispatches
 * ORIEL_EV_NOTIFY_ADD / _UPDATE / _REMOVE so the DE can draw toasts.
 * X11 DBus org.freedesktop.Notifications bridging is deliberately NOT
 * here (that is DE policy + a DBus dependency Oriel refuses at build
 * time); the center is the machinery underneath.
 *
 * Public API shape mirrors the freedesktop spec vocabulary (replaces_id,
 * expire_ms, urgency) so a DBus bridge is a thin adapter, not a redesign.
 */
#ifndef ORIEL_NOTIFY_H
#define ORIEL_NOTIFY_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#include "oriel/session.h"
#include "oriel/object.h"
#include "oriel/buffer.h"

#ifdef __cplusplus
extern "C" {
#endif

/* One notification, center-owned.  Only the center mutates it; events
 * carry a const pointer valid for the duration of the dispatch. */
typedef struct oriel_notification {
    oriel_object        obj;        /* §2.1 destroy signal base */
    uint32_t            id;         /* center-assigned, starts at 1 */
    char               *app_name;   /* "" when unknown (never NULL) */
    char               *summary;    /* one line (never NULL)        */
    char               *body;       /* "" when absent (never NULL)  */
    char               *icon_key;   /* icon name or "" (never NULL) */
    oriel_notify_urgency urgency;
    int32_t             expire_ms;  /* -1 = DE default, 0 = never expires */
    int64_t             created_ms; /* oriel_now_ms() at submit     */
    oriel_list_link     link;       /* internal list link (never touch)  */
} oriel_notification;

typedef struct oriel_notify_center oriel_notify_center;

/* Create a center bound to the session's loop (timers for expiry).
 * The session is used only for event dispatch; NULL is legal (a pure
 * store, useful for tests).  At most one center per session. */
oriel_notify_center *oriel_notify_new(oriel_session *s);
/* Destroy the center; every active notification's destroy signal fires first (§2.1). */
void oriel_notify_destroy(oriel_notify_center *nc);
oriel_signal *oriel_notify_destroy_signal(oriel_notify_center *nc);

/* Submit a notification.  replaces_id != 0 replaces that notification
 * (freedesktop semantics: same id re-used, NOTIFY_UPDATE event) — a
 * miss falls back to a fresh notification.  expire_ms < 0 uses the
 * center default (5000 ms), 0 = sticky.  Returns the notification id
 * (0 on bad input). */
uint32_t oriel_notify_submit(oriel_notify_center *nc,
                             const char *app_name, const char *summary,
                             const char *body, const char *icon_key,
                             oriel_notify_urgency urgency,
                             int32_t expire_ms, uint32_t replaces_id);

/* Look up by id (NULL when absent). */
/* §2.1: fired when this notification is closed, expires, or the
 * center is destroyed -- while the object is still intact. */
oriel_signal *oriel_notification_destroy_signal(oriel_notification *n);

const oriel_notification *oriel_notify_get(const oriel_notify_center *nc,
                                           uint32_t id);

/* Close a notification (NOTIFY_REMOVE, reason 0 = closed).  Idempotent. */
void oriel_notify_close(oriel_notify_center *nc, uint32_t id);

/* Iteration in submit order (oldest first). */
size_t oriel_notify_count(const oriel_notify_center *nc);
const oriel_notification *oriel_notify_first(const oriel_notify_center *nc);
const oriel_notification *oriel_notify_next(const oriel_notify_center *nc,
                                            const oriel_notification *n);

/* ---- IPC helper ------------------------------------------------------------
 *
 * Wires the line protocol used by orion and documented in ipc.h:
 *   notify <summary>            -> new notification, default 5 s expiry
 *   notify <summary> | <body>   -> with body
 * Any "notify" prefixed request line is parsed by oriel_notify_ipc() so
 * DEs get the vocabulary for free.  Returns 0 and appends "ok <id>\n".
 */
int oriel_notify_ipc(const char *request, oriel_buffer *resp, void *nc);

#ifdef __cplusplus
}
#endif

#endif
