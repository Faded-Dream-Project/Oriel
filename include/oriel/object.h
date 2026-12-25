/* Oriel — the one base every public library object embeds.
 *
 * docs/API.md §2.1: every long-lived library object (session, output,
 * surface, workspace, backend, seat, compositor, compositor-client,
 * tray, dnd context, clipboard manager, notification center, ipc
 * server, toplevel, popup, layer surface, gpu, font) starts with an
 * oriel_object.  It carries the object's identity, its owning dispatch
 * context (§2.4), the destroy signal (fires while the object is
 * intact) and the tombstone that marks a destroyed-but-not-yet-freed
 * object.  The type is embedded as the FIRST member, so a pointer to
 * the embedding object converts to oriel_object* losslessly.
 *
 * Ownership and lifetimes are the table in docs/API.md §2.5.  The
 * typed destructor of every object is the public destroy path; it
 * emits this signal, performs the type-specific teardown, unlinks the
 * object from every list and parent, and frees it — deferred to the
 * owner's graveyard when called from inside a callback (§2.4).
 */
#ifndef ORIEL_OBJECT_H
#define ORIEL_OBJECT_H

#include "oriel/signal.h"

#ifdef __cplusplus
extern "C" {
#endif

struct oriel_dispatch_ctx;   /* private (§2.4): depth + graveyard */

typedef struct oriel_object_type oriel_object_type;
typedef struct oriel_object oriel_object;

/* Identity of an embedding object: a name (logging, tests) and the
 * final free.  Static, one per object type. */
struct oriel_object_type {
    const char *name;
    void (*free_)(void *object);   /* frees the embedding object    */
};

struct oriel_object {
    const oriel_object_type   *type;
    struct oriel_dispatch_ctx *owner;   /* NULL: standalone, §2.4    */
    oriel_signal                destroy;
    bool                        tombstoned;
};

/* The type name of any object through its embedded base ("oriel_workspace"
 * style); NULL for a bad argument. */
const char *oriel_object_type_name(const oriel_object *o);

#ifdef __cplusplus
}
#endif
#endif /* ORIEL_OBJECT_H */
