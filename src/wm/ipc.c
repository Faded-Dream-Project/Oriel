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
#define ORIEL_IPC_MAX_CLIENTS 16

typedef struct ipc_client {
    int         fd;
    oriel_buffer inbuf;   /* partial line accumulation */
    bool        busy;     /* slot in use */
    uint32_t    watch;    /* loop watch id (0 = none) */
    struct oriel_ipc_server *srv;   /* owning server */
} ipc_client;

struct oriel_ipc_server {
    int         listen_fd;
    char       *path;
    char       *name;
    ipc_client  clients[ORIEL_IPC_MAX_CLIENTS];
    oriel_ipc_handler_t handler;
    void       *handler_ud;
    uint32_t    loop_watch;
    oriel_loop *loop;     /* attached loop (for client watches) */
};

/* ---- clients ---------------------------------------------------------------- */

static void client_ready(int fd, uint32_t revents, void *ud);

static void ipc_close_client(oriel_ipc_server *srv, ipc_client *c)
{
    if (c->fd < 0) return;
    if (c->watch && srv->loop) {
        oriel_loop_unwatch_fd(srv->loop, c->watch);
        c->watch = 0;
    }
    close(c->fd);
    c->fd = -1;
    oriel_buffer_free(&c->inbuf);
    c->busy = false;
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

        /* Process every complete line in the buffer. */
        for (;;) {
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
            if (resp.data && resp.len) {
                ssize_t off = 0;
                while (off < (ssize_t)resp.len) {
                    ssize_t wn = write(c->fd, resp.data + off, resp.len - (size_t)off);
                    if (wn < 0 && errno != EINTR)
                        break;
                    off += wn;
                }
            }
            oriel_buffer_free(&resp);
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
        ipc_client *slot = NULL;
        for (int i = 0; i < ORIEL_IPC_MAX_CLIENTS; i++) {
            if (!srv->clients[i].busy) {
                slot = &srv->clients[i];
                break;
            }
        }
        if (!slot) {
            oriel_warn("ipc: too many clients; rejecting");
            close(fd);
            continue;
        }
        slot->fd = fd;
        slot->busy = true;
        slot->watch = 0;
        slot->srv = srv;
        oriel_buffer_init(&slot->inbuf);
        if (srv->loop) {
            slot->watch = oriel_loop_watch_fd(srv->loop, fd, POLLIN,
                                               client_ready, slot);
        }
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
    if (revents & (POLLHUP | POLLERR)) {
        ipc_close_client(srv, c);
        return;
    }
    if (revents & POLLIN)
        ipc_handle_client(srv, c);
}

/* ---- server lifecycle --------------------------------------------------------- */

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
    unlink(path);   /* stale sockets from previous runs */
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        oriel_error("ipc: bind %s: %s", path, strerror(errno));
        close(fd);
        return NULL;
    }
    if (listen(fd, 8) < 0) {
        oriel_error("ipc: listen: %s", strerror(errno));
        close(fd);
        return NULL;
    }

    oriel_ipc_server *srv = oriel_xcalloc(1, sizeof(*srv));
    srv->listen_fd = fd;
    srv->path = oriel_xstrdup(path);
    srv->name = oriel_xstrdup(name ? name : "session");
    for (int i = 0; i < ORIEL_IPC_MAX_CLIENTS; i++)
        srv->clients[i].fd = -1;
    return srv;
}

void oriel_ipc_destroy(oriel_ipc_server *srv)
{
    if (!srv) return;
    for (int i = 0; i < ORIEL_IPC_MAX_CLIENTS; i++)
        if (srv->clients[i].busy)
            ipc_close_client(srv, &srv->clients[i]);
    close(srv->listen_fd);
    unlink(srv->path);
    free(srv->path);
    free(srv->name);
    free(srv);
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
    for (int i = 0; i < ORIEL_IPC_MAX_CLIENTS; i++) {
        if (srv->clients[i].busy)
            ipc_close_client(srv, &srv->clients[i]);
    }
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
    const char *p = out.data;
    size_t left = out.len;
    while (left) {
        ssize_t n = write(fd, p, left);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { close(fd); oriel_buffer_free(&out); return -1; }
        p += n;
        left -= (size_t)n;
    }
    oriel_buffer_free(&out);

    /* Read the response until EOF or a blank line. */
    if (resp)
        oriel_buffer_reset(resp);
    char tmp[1024];
    for (;;) {
        ssize_t n = read(fd, tmp, sizeof(tmp));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        if (resp)
            oriel_buffer_append(resp, tmp, (size_t)n);
        /* Stop at a newline-terminated response boundary. */
        if (resp && resp->len && memchr(tmp, '\n', (size_t)n))
            break;
    }
    close(fd);
    return 0;
}
