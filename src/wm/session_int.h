/* Oriel internal: session hooks used by backends.  NOT part of the public
 * API — installed headers never reference this file. */
#ifndef ORIEL_SESSION_INT_H
#define ORIEL_SESSION_INT_H

#include "oriel/session.h"
#include "session_priv.h"

/* Backend-facing construction: backends create/remove graph nodes. */
oriel_surface *oriel_session_add_surface(oriel_session *s, oriel_surface_kind kind);
/* Re-key a surface onto the backend's id space (X11: window XID). */
void oriel_session_set_surface_id(oriel_session *s, oriel_surface *sf,
                                  oriel_surface_id id);
void  oriel_session_remove_surface(oriel_session *s, oriel_surface *sf);
oriel_output  *oriel_session_add_output(oriel_session *s, const oriel_output_info *info);
void  oriel_session_remove_output(oriel_session *s, oriel_output *o);

/* Backend operations: installed at attach, called by session_commit. */
void oriel_session_set_backend_ops(oriel_session *s, const oriel_backend_ops *ops);

/* Backend private pointer (oriel_x11* etc.). */
void  oriel_session_set_backend_priv(oriel_session *s, void *priv);
void *oriel_session_backend_priv(oriel_session *s);

/* Backend teardown hook: called at the START of session_destroy. */
void oriel_session_set_teardown(oriel_session *s, void (*fn)(oriel_session *s));

#endif
