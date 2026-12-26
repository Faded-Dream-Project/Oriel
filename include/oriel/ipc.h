/* IPC — Unix-domain socket server with a tiny length-prefixed framing.
 *
 * A WM/DE built on Oriel exposes a control socket ($ORIEL_IPC_SOCK or
 * /run/user/$UID/oriel-<name>.sock).  External tools (oriel-bar uses it to
 * talk to the WM, scripting clients) connect, send one request, and get
 * one response.  The protocol is newline-delimited JSON-ish key=value
 * pairs — deliberately simple, no external JSON library needed.
 */
#ifndef ORIEL_IPC_H
#define ORIEL_IPC_H

#include <stdbool.h>

#include "oriel/signal.h"
#include <stddef.h>
#include <stdint.h>

#include "oriel/buffer.h"
#include "oriel/loop.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct oriel_ipc_server oriel_ipc_server;

/* Command handler: gets the raw request line and appends the response
 * to 'resp' buffer.  Return 0 = OK, negative = error code echoed back. */
typedef int (*oriel_ipc_handler_t)(const char *request, oriel_buffer *resp, void *ud);

/* Create a listening socket server bound to 'sock_path'.  If path is NULL
 * uses $ORIEL_IPC_SOCK or /run/user/$UID/oriel.sock.  Returns NULL on
 * failure (logs the reason).  'name' is optional, for logging. */
oriel_ipc_server *oriel_ipc_new(const char *sock_path, const char *name);
/* Tear down the IPC server and remove its socket. */
void oriel_ipc_destroy(oriel_ipc_server *srv);
oriel_signal *oriel_ipc_destroy_signal(oriel_ipc_server *srv);

/* Install the request handler (called once per request line). */
void oriel_ipc_set_handler(oriel_ipc_server *srv, oriel_ipc_handler_t h, void *ud);

/* Attach/detach the server to the session loop (watch the listen fd). */
bool oriel_ipc_attach(oriel_ipc_server *srv, oriel_loop *loop);
/* Detach an attached session from the server without destroying either. */
void oriel_ipc_detach(oriel_ipc_server *sock);

/* Send one request to a server socket and collect the response (blocking,
 * for tools/clients).  Returns 0 on success. */
int oriel_ipc_call(const char *sock_path, const char *request,
                   oriel_buffer *resp);

/* v0.5 binary framing: "ORI1" magic + u32 LE payload length + payload,
 * in both directions.  The same server accepts line and binary frames
 * (auto-detected per message); a v2 reply is length-framed, so the
 * payload may contain newlines/binary.  Returns 0 on success. */
int oriel_ipc_call_v2(const char *sock_path, const char *request,
                      oriel_buffer *resp);

/* The path the server listens on. */
const char *oriel_ipc_path(const oriel_ipc_server *srv);

#ifdef __cplusplus
}
#endif

#endif
