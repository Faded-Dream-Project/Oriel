/* Signals — see include/oriel/signal.h for the contract.
 *
 * The emission walk (docs/API.md §2.3): each emission links a stack
 * sentinel — an oriel_listener with notify == NULL — into the LIVE
 * list, right after the head.  The signal is never emptied, which is
 * what makes nested emission work.  The walker is anchored on the
 * sentinel, a node no listener can unlink or free, so the only listener
 * memory it ever touches is the node at sentinel->next, read fresh
 * before each callback and never dereferenced after the callback
 * returns — removals (self, next, already-run) merely unlink nodes, and
 * the links around the walker repair themselves.  Advancing moves the
 * sentinel past the listener just called (only if that listener
 * survived its own callback).  A nested emission's sentinel is also
 * notify == NULL and is stepped over, never invoked.  Additions
 * prepend behind the head — behind the sentinel — so the walk
 * terminates at the head without seeing them.
 */
#include "oriel/signal.h"

#include "oriel/log.h"

void oriel_signal_init(oriel_signal *sig)
{
    oriel_list_init(&sig->listeners);
}

void oriel_signal_add(oriel_signal *sig, oriel_listener *l)
{
    /* notify == NULL is the emission-walk sentinel marker, so a
     * listener without a callback must never enter a list. */
    if (!sig || !l || !l->notify) {
        oriel_warn("oriel_signal_add: signal or listener is NULL, "
                   "or notify is NULL: ignored");
        return;
    }
    oriel_list_prepend(&sig->listeners, &l->link);
}

void oriel_signal_remove(oriel_signal *sig, oriel_listener *l)
{
    (void)sig;
    oriel_list_unlink(&l->link);  /* leaves it self-linked: idempotent */
}

/* list.h only offers insert at the two ends; the sentinel walk needs
 * mid-list placement. */
static void link_after(oriel_list_link *at, oriel_list_link *n)
{
    n->prev = at;
    n->next = at->next;
    at->next->prev = n;
    at->next = n;
}

void oriel_signal_emit(oriel_signal *sig, void *data)
{
    oriel_signal_emit_stop(sig, data, NULL);
}

void oriel_signal_emit_stop(oriel_signal *sig, void *data, const bool *stop)
{
    oriel_listener sentinel = { .notify = NULL };

    oriel_list_init(&sentinel.link);
    link_after(&sig->listeners, &sentinel.link);

    for (;;) {
        oriel_list_link *nxt = sentinel.link.next;
        oriel_listener *l;

        if (nxt == &sig->listeners)
            break;      /* walked the circle back to the head */

        l = oriel_list_entry(nxt, oriel_listener, link);
        if (l->notify == NULL) {
            /* A nested emission's sentinel: step over it. */
            oriel_list_unlink(&sentinel.link);
            link_after(nxt, &sentinel.link);
            continue;
        }

        l->notify(l, data);

        /* Consumed (if the caller latched a stop flag): end the walk
         * here — later listeners are not called in this emission. */
        if (stop && *stop)
            break;

        /* Move the sentinel past the listener just called — unless it
         * removed itself, in which case the list has already skipped
         * it.  nxt is compared, never dereferenced: the callback may
         * have freed it. */
        if (sentinel.link.next == nxt) {
            oriel_list_unlink(&sentinel.link);
            link_after(nxt, &sentinel.link);
        }
    }

    oriel_list_unlink(&sentinel.link);
}
