/* Signals and listeners — the callback substrate of the object model.
 *
 * A signal is an intrusive list of listeners: the oriel_listener is
 * embedded in (and owned by) its subscriber, so add and remove are
 * O(1) with no allocation, and one object can listen to many signals
 * at once.
 *
 * Emission carries the wl_signal "emit-mutable" guarantees
 * (docs/API.md §2.3).  During one emission:
 *
 *   - a callback may remove ANY listener — itself, an already-run one,
 *     or the next one scheduled — and may free the removed listener's
 *     memory afterwards;
 *   - a listener added during the emission is NOT called in that
 *     emission; it fires from the next one;
 *   - a nested emission of the same signal calls every listener still
 *     linked when it starts; a signal being emitted is never empty.
 *
 * Contract (as wl_signal): notify must be non-NULL; a listener must
 * not sit in two lists at once; oriel_signal_remove on an added (or
 * already removed) listener is safe — the link is left pointing at
 * itself, so removing twice is a no-op — but removing a never-added,
 * uninitialized listener is undefined, as is freeing a listener without
 * removing it first.
 */
#ifndef ORIEL_SIGNAL_H
#define ORIEL_SIGNAL_H

#include "oriel/list.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct oriel_listener {
    oriel_list_link link;
    void (*notify)(struct oriel_listener *l, void *data);
} oriel_listener;

typedef struct oriel_signal {
    oriel_list listeners;
} oriel_signal;

#define ORIEL_SIGNAL(name) \
    oriel_signal name = { .listeners = ORIEL_LIST_INIT((name).listeners) }

/* signal.c — core operations */
void oriel_signal_init(oriel_signal *sig);
/* Subscribe l to sig.  Prepends: l runs before earlier subscribers.
 * A NULL signal, NULL listener, or listener with notify == NULL is
 * refused with a warning (notify == NULL is the emission sentinel
 * marker and can never enter a list). */
void oriel_signal_add(oriel_signal *sig, oriel_listener *l);
/* Detach l from its signal.  Idempotent. */
void oriel_signal_remove(oriel_signal *sig, oriel_listener *l);
/* Call every subscribed listener, most recently added first, with the
 * emit-mutable guarantees above. */
void oriel_signal_emit(oriel_signal *sig, void *data);
/* Emit with a stop latch: after each listener returns, *stop is
 * checked (stop may be NULL — a plain emit); a true ends the walk, so
 * listeners after it are not called in this emission.  Used for
 * consumable chains: the consuming listener sets the latch through
 * its own state.  All emit-mutable guarantees unchanged. */
void oriel_signal_emit_stop(oriel_signal *sig, void *data, const bool *stop);

#ifdef __cplusplus
}
#endif

#endif
