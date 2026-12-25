/* IPC — Unix-domain socket server — see include/oriel/ipc.h.
 *
 * Protocol: line-based requests terminated by '\n' (max 4 KiB), responses
 * are lines terminated by '\n'.  Multiple clients supported; each gets a
 * per-connection read buffer.  Keep it this simple: a WM control socket
 * must be trivial to talk to from a shell with `printf | socat`.
 */
#define _GNU_SOURCE
#include "oriel/ipc.h"

#include <sys/socket.h>
#include <sys/un.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <errno.h>
#include <poll.h>

#include "oriel/log.h"
#include "oriel/util.h"
#include "oriel/loop.h"

#define ORIEL_IPC_MAX_LINE 4096

/* Fixed-limit removal: clients are heap slots behind a growable
 * pointer array.  Each ipc_client is malloc'd individually so its
 * pointer — the loop-watch user data — stays stable across growth. */
typedef struct ipc_client {
    int         fd;
    oriel_buffer inbuf;   /* partial line accumulation */
    uint32_t    watch;    /* loop watch id (0 = none) */
    struct oriel_ipc_server *srv;   /* owning server */
} ipc_client;

#include "wm/session_priv.h"   /* oriel_object base + §2.4 ctx */

struct oriel_ipc_server {
    oriel_object obj;        /* base: destroy + tombstone          */
    oriel_grave  grave;
    int         listen_fd;
    char       *path;
    char       *name;
    ipc_client **clients;    /* growable, one heap slot each */
    size_t      nclients;
    oriel_ipc_handler_t handler;
    void       *handler_ud;
    uint32_t    loop_watch;
    oriel_loop *loop;     /* attached loop (for client watches) */
};

/* ---- clients ---------------------------------------------------------------- */

static void client_ready(int fd, uint32_t revents, void *ud);

/* Write a whole buffer to a connected socket.  MSG_NOSIGNAL: a peer
 * that hung up surfaces as EPIPE here instead of SIGPIPE (whose
 * default action kills the process -- one vanished ipc client must
 * never take the WM down).  EINTR is retried; partial writes are
 * completed.  Returns 0, or -1 when the peer is gone. */
static int sock_send_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    size_t left = len;
    while (left > 0) {
        ssize_t n = send(fd, p, left, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        p += n;
        left -= (size_t)n;
    }
    return 0;
}

static void ipc_close_client(oriel_ipc_server *srv, ipc_client *c)
{
    for (size_t i = 0; i < srv->nclients; i++) {
        if (srv->clients[i] != c)
            continue;
        if (c->watch && srv->loop) {
            oriel_loop_unwatch_fd(srv->loop, c->watch);
            c->watch = 0;
        }
        close(c->fd);
        oriel_buffer_free(&c->inbuf);
        free(c);
        /* swap-remove; other slots' pointers are individually stable */
        srv->clients[i] = srv->clients[srv->nclients - 1];
        srv->nclients--;
        return;
    }
}

static void ipc_handle_client(oriel_ipc_server *srv, ipc_client *c)
{
    char tmp[1024];
    for (;;) {
        ssize_t n = read(c->fd, tmp, sizeof(tmp));
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return;   /* wait for more */
            ipc_close_client(srv, c);
            return;
        }
        if (n == 0) {
            ipc_close_client(srv, c);
            return;
        }
        oriel_buffer_append(&c->inbuf, tmp, (size_t)n);

        /* Process every complete message.  Two framings share the
         * socket, auto-detected per message:
         *   line   — payload up to '\n' (the v0.1 shell-friendly form;
         *            response is the payload lines + '\n')
         *   binary — "ORI1" magic + u32 LE payload length (the v0.5
         *            form for programs; response is identically framed
         *            with the raw payload, no newline added) */
        for (;;) {
            if (c->inbuf.len >= 4 && memcmp(c->inbuf.data, "ORI1", 4) == 0) {
                /* Binary frame: need the full header first. */
                if (c->inbuf.len < 8)
                    return;
                uint32_t plen =
                    (uint32_t)(unsigned char)c->inbuf.data[4] |
                    ((uint32_t)(unsigned char)c->inbuf.data[5] << 8) |
                    ((uint32_t)(unsigned char)c->inbuf.data[6] << 16) |
                    ((uint32_t)(unsigned char)c->inbuf.data[7] << 24);
                if (plen > ORIEL_IPC_MAX_LINE) {
                    oriel_warn("ipc: binary frame too big (%u); dropping", plen);
                    ipc_close_client(srv, c);
                    return;
                }
                if (c->inbuf.len < 8 + (size_t)plen)
                    return;   /* wait for the rest */
                char *payload = oriel_xstrndup(c->inbuf.data + 8, plen);
                memmove(c->inbuf.data, c->inbuf.data + 8 + plen,
                        c->inbuf.len - 8 - plen);
                c->inbuf.len -= 8 + plen;

                oriel_buffer resp;
                oriel_buffer_init(&resp);
                int rc = srv->handler
                    ? srv->handler(oriel_trim(payload), &resp, srv->handler_ud)
                    : -1;
                free(payload);
                if (rc != 0)
                    oriel_buffer_printf(&resp, "err %d", rc);
                /* Frame the reply: ORI1 + u32 LE length + payload. */
                char hdr[8] = { 'O', 'R', 'I', '1',
                                (char)(resp.len & 0xFF),
                                (char)((resp.len >> 8) & 0xFF),
                                (char)((resp.len >> 16) & 0xFF),
                                (char)((resp.len >> 24) & 0xFF) };
                bool gone = sock_send_all(c->fd, hdr, 8) < 0;
                if (!gone && resp.data && resp.len)
                    gone = sock_send_all(c->fd, resp.data, resp.len) < 0;
                oriel_buffer_free(&resp);
                if (gone) {
                    /* peer hung up: drop it, keep serving */
                    ipc_close_client(srv, c);
                    return;
                }
                if (c->fd < 0)
                    return;
                continue;
            }
            char *nl = memchr(c->inbuf.data, '\n', c->inbuf.len);
            if (!nl) {
                if (c->inbuf.len > ORIEL_IPC_MAX_LINE) {
                    oriel_warn("ipc: client overflow; dropping");
                    ipc_close_client(srv, c);
                }
                return;
            }
            size_t line_len = (size_t)(nl - c->inbuf.data);
            char *line = oriel_xstrndup(c->inbuf.data, line_len);
            /* consume the line from the buffer */
            memmove(c->inbuf.data, nl + 1, c->inbuf.len - line_len - 1);
            c->inbuf.len -= line_len + 1;

            oriel_buffer resp;
            oriel_buffer_init(&resp);
            int rc = srv->handler ? srv->handler(oriel_trim(line), &resp, srv->handler_ud) : -1;
            free(line);
            if (rc != 0)
                oriel_buffer_printf(&resp, "err %d\n", rc);
            else
                oriel_buffer_puts(&resp, "\n");
            bool gone = !(resp.data && resp.len) ||
                        sock_send_all(c->fd, resp.data, resp.len) < 0;
            oriel_buffer_free(&resp);
            if (gone) {
                /* peer hung up: drop it, keep serving */
                ipc_close_client(srv, c);
                return;
            }
            if (c->fd < 0)
                return;   /* handler closed us */
        }
    }
}

static void ipc_accept(oriel_ipc_server *srv)
{
    for (;;) {
        int fd = accept4(srv->listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EINTR) continue;
            return;   /* EAGAIN or transient */
        }
        /* No cap: grow the pointer array. */
        ipc_client *slot = oriel_xcalloc(1, sizeof(*slot));
        slot->fd = fd;
        slot->watch = 0;
        slot->srv = srv;
        oriel_buffer_init(&slot->inbuf);
        if (srv->loop) {
            slot->watch = oriel_loop_watch_fd(srv->loop, fd, POLLIN,
                                               client_ready, slot);
            if (!slot->watch) {
                /* Cannot poll it: reject the client instead of
                 * parking it in a slot that never fires. */
                oriel_warn("ipc: watch failed; rejecting client");
                oriel_buffer_free(&slot->inbuf);
                free(slot);
                close(fd);
                continue;
            }
        }
        srv->clients = oriel_xrealloc(srv->clients,
                                       (srv->nclients + 1) * sizeof(*srv->clients));
        srv->clients[srv->nclients++] = slot;
    }
}

static void listen_ready(int fd, uint32_t revents, void *ud)
{
    oriel_ipc_server *srv = ud;
    ORIEL_UNUSED(fd);
    if (revents & POLLIN)
        ipc_accept(srv);
}

static void client_ready(int fd, uint32_t revents, void *ud)
{
    ipc_client *c = ud;
    oriel_ipc_server *srv = c->srv;
    ORIEL_UNUSED(fd);
    /* POLLHUP must not shortcut: a client that fires its last request
     * and exits still has that request queued, and it must be served
     * (the reply write is EPIPE-guarded, so writing back to the dead
     * peer is safe).  The read loop closes on EOF (n == 0) or error. */
    if (revents & (POLLIN | POLLHUP | POLLERR))
        ipc_handle_client(srv, c);
}

/* ---- server lifecycle --------------------------------------------------------- */

static void ipc_obj_free(void *p) { free(p); }
static const oriel_object_type ipc_type =
    { "oriel_ipc_server", ipc_obj_free };

oriel_ipc_server *oriel_ipc_new(const char *sock_path, const char *name)
{
    char path[256];
    if (sock_path && *sock_path) {
        snprintf(path, sizeof(path), "%s", sock_path);
    } else {
        const char *env = getenv("ORIEL_IPC_SOCK");
        const char *run = getenv("XDG_RUNTIME_DIR");
        if (!run || !*run)
            run = "/tmp";
        if (env && *env)
            snprintf(path, sizeof(path), "%s", env);
        else
            snprintf(path, sizeof(path), "%s/oriel-%s.sock", run,
                     name && *name ? name : "session");
    }

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        oriel_error("ipc: socket: %s", strerror(errno));
        return NULL;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path)) {
        oriel_error("ipc: path too long: %s", path);
        close(fd);
        return NULL;
    }
    strcpy(addr.sun_path, path);
    /* A live server on this path must not be silently replaced: probe
     * it first (a connect() that succeeds means a peer is serving);
     * only a dead socket gets unlinked. */
    {
        int probe = socket(AF_UNIX, SOCK_STREAM, 0);
        if (probe >= 0) {
            if (connect(probe, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
                close(probe);
                close(fd);
                oriel_error("ipc: %s is already served by a live server",
                            path);
                return NULL;
            }
            close(probe);
        }
    }
    unlink(path);   /* stale socket from a dead server */
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        oriel_error("ipc: bind %s: %s", path, strerror(errno));
        close(fd);
        return NULL;
    }
    /* Fixed-limit removal: the backlog was 8 -- nine simultaneous
     * connects were refused before the accept loop ran. */
    if (listen(fd, SOMAXCONN) < 0) {
        oriel_error("ipc: listen: %s", strerror(errno));
        close(fd);
        return NULL;
    }

    oriel_ipc_server *srv = oriel_xcalloc(1, sizeof(*srv));
    oriel_object_init(&srv->obj, &ipc_type, NULL);   /* standalone */
    srv->listen_fd = fd;
    srv->path = oriel_xstrdup(path);
    srv->name = oriel_xstrdup(name ? name : "session");
    srv->clients = NULL;
    srv->nclients = 0;
    return srv;
}

oriel_signal *oriel_ipc_destroy_signal(oriel_ipc_server *srv)
{
    return srv ? &srv->obj.destroy : NULL;
}

void oriel_ipc_destroy(oriel_ipc_server *srv)
{
    if (!srv) return;
    if (srv->obj.tombstoned) return;
    oriel_object_begin_destroy(&srv->obj);
    while (srv->nclients > 0)
        ipc_close_client(srv, srv->clients[0]);
    free(srv->clients);
    close(srv->listen_fd);
    unlink(srv->path);
    free(srv->path);
    free(srv->name);
    oriel_object_release(&srv->obj, &srv->grave);
}

void oriel_ipc_set_handler(oriel_ipc_server *srv, oriel_ipc_handler_t h, void *ud)
{
    if (!srv) return;
    srv->handler = h;
    srv->handler_ud = ud;
}

bool oriel_ipc_attach(oriel_ipc_server *srv, oriel_loop *loop)
{
    if (!srv || !loop) return false;
    srv->loop = loop;
    /* Watch the listen fd; accepted clients register their own watches. */
    srv->loop_watch = oriel_loop_watch_fd(loop, srv->listen_fd, POLLIN,
                                           listen_ready, srv);
    return srv->loop_watch != 0;
}

void oriel_ipc_detach(oriel_ipc_server *srv)
{
    if (!srv) return;
    if (srv->loop && srv->loop_watch)
        oriel_loop_unwatch_fd(srv->loop, srv->loop_watch);
    while (srv->nclients > 0)
        ipc_close_client(srv, srv->clients[0]);
    srv->loop_watch = 0;
    srv->loop = NULL;
}

const char *oriel_ipc_path(const oriel_ipc_server *srv)
{
    return srv ? srv->path : NULL;
}

/* ---- client side ------------------------------------------------------------ */

int oriel_ipc_call(const char *sock_path, const char *request, oriel_buffer *resp)
{
    if (!sock_path || !request) return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(sock_path) >= sizeof(addr.sun_path)) {
        close(fd);
        return -1;
    }
    strcpy(addr.sun_path, sock_path);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }

    /* Send the request line. */
    oriel_buffer out;
    oriel_buffer_init(&out);
    oriel_buffer_puts(&out, request);
    oriel_buffer_putc(&out, '\n');
    if (sock_send_all(fd, out.data, out.len) < 0) {
        /* server vanished mid-call: EPIPE, not SIGPIPE */
        close(fd);
        oriel_buffer_free(&out);
        return -1;
    }
    oriel_buffer_free(&out);

    /* Read the response until a newline-terminated line.  A reply that
     * dies before the line is complete (EOF or read error) is an
     * ERROR, not success with a truncated payload. */
    if (resp)
        oriel_buffer_reset(resp);
    char tmp[1024];
    bool got_line = false;
    for (;;) {
        ssize_t n = read(fd, tmp, sizeof(tmp));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            close(fd);
            return -1;   /* read error mid-reply */
        }
        if (n == 0) break;
        if (resp)
            oriel_buffer_append(resp, tmp, (size_t)n);
        /* Stop at a newline-terminated response boundary. */
        if (memchr(tmp, '\n', (size_t)n)) {
            got_line = true;
            break;
        }
    }
    close(fd);
    return got_line ? 0 : -1;
}

/* v0.5 binary framing: ORI1 + u32 LE length + payload, both ways.
 * Unlike the line form the payload may contain anything (no newline
 * trimming, no ambiguity), and the reply length is explicit — a
 * client can stream structured data through one call. */
int oriel_ipc_call_v2(const char *sock_path, const char *request,
                      oriel_buffer *resp)
{
    if (!sock_path || !request) return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(sock_path) >= sizeof(addr.sun_path)) {
        close(fd);
        return -1;
    }
    strcpy(addr.sun_path, sock_path);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }

    size_t plen = strlen(request);
    if (plen > ORIEL_IPC_MAX_LINE) {
        close(fd);
        return -1;
    }
    unsigned char hdr[8] = { 'O', 'R', 'I', '1',
                             (unsigned char)(plen & 0xFF),
                             (unsigned char)((plen >> 8) & 0xFF),
                             (unsigned char)((plen >> 16) & 0xFF),
                             (unsigned char)((plen >> 24) & 0xFF) };
    if (sock_send_all(fd, hdr, 8) < 0 ||
        sock_send_all(fd, request, plen) < 0) {
        close(fd);
        return -1;
    }

    /* Read the framed reply: 8-byte header then exactly plen bytes. */
    if (resp)
        oriel_buffer_reset(resp);
    unsigned char rhdr[8];
    size_t got = 0;
    while (got < 8) {
        ssize_t n = read(fd, rhdr + got, 8 - got);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { close(fd); return -1; }
        got += (size_t)n;
    }
    if (memcmp(rhdr, "ORI1", 4) != 0) {
        close(fd);
        return -1;   /* not a v2 server reply */
    }
    uint32_t rlen = (uint32_t)rhdr[4] | ((uint32_t)rhdr[5] << 8) |
                    ((uint32_t)rhdr[6] << 16) | ((uint32_t)rhdr[7] << 24);
    if (rlen > (1u << 20)) {
        close(fd);
        return -1;
    }
    char tmp[1024];
    got = 0;
    while (got < rlen) {
        ssize_t n = read(fd, tmp,
                         (size_t)((ssize_t)rlen - (ssize_t)got) < sizeof(tmp)
                             ? (size_t)rlen - got : sizeof(tmp));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            close(fd);
            return -1;   /* read error mid-reply */
        }
        if (n == 0) break;
        if (resp)
            oriel_buffer_append(resp, tmp, (size_t)n);
        got += (size_t)n;
    }
    close(fd);
    return got == rlen ? 0 : -1;   /* a short body is not success */
}
