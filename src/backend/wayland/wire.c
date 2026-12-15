/* Oriel Wayland wire protocol — from-scratch implementation (no libwayland).
 *
 * The Wayland protocol is a simple binary stream over a Unix socket:
 *   - Every message: 8-byte header { object-id (u32), size|opcode (u32) }
 *     followed by the argument payload, padded to 4 bytes.
 *   - Object ids below SERVER_ID_LIMIT (0xff000000... actually 0x40000000
 *     in modern protocol) are server-created; above it, client-created.
 *   - File descriptors ride along out-of-band via SCM_RIGHTS, matched to
 *     the following message by order.
 *
 * This file implements the marshalling + connection.  See wire.h.
 */
#include "wire.h"

#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>

#include "oriel/log.h"
#include "oriel/util.h"
#include "oriel/map.h"

/* Client-allocated object ids start above this (protocol spec: the server
 * objects take the low range; modern servers use 1..; clients allocate
 * from 0x40000000 upward — but stay conservative for compat). */
#define CLIENT_ID_BASE 0x40000000u

struct oriel_wl_conn {
    int fd;
    uint32_t next_id;

    oriel_buffer inbox;    /* raw bytes read, unparsed */
    oriel_buffer fds_in;   /* received fds as ints (binary blob) */
    size_t   nfds_in;

    /* globals discovered via wl_registry */
    oriel_list globals;    /* oriel_wl_global_ent.link */
    size_t    nglobals;

    oriel_wl_globals_cb globals_cb;
    void *globals_ud;

    /* event dispatching: one callback per object id */
    oriel_map *handlers;   /* u64 object id -> oriel_wl_event_cb */
};

/* ---- Connection ----------------------------------------------------------- */

static int wl_connect_socket(const char *path)
{
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path)) {
        close(fd);
        oriel_error("wl: socket path too long: %s", path);
        return -1;
    }
    strcpy(addr.sun_path, path);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        oriel_error("wl: connect %s: %s", path, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

oriel_wl_conn *oriel_wl_connect(const char *socket_name)
{
    const char *name = socket_name ? socket_name : getenv("WAYLAND_DISPLAY");
    if (!name || !*name)
        name = "wayland-0";

    char path[256];
    if (name[0] == '/') {
        snprintf(path, sizeof(path), "%s", name);
    } else {
        const char *xdg = getenv("XDG_RUNTIME_DIR");
        if (!xdg || !*xdg) {
            oriel_error("wl: XDG_RUNTIME_DIR not set");
            return NULL;
        }
        snprintf(path, sizeof(path), "%s/%s", xdg, name);
    }

    int fd = wl_connect_socket(path);
    if (fd < 0)
        return NULL;

    oriel_wl_conn *c = oriel_xcalloc(1, sizeof(*c));
    c->fd = fd;
    c->next_id = CLIENT_ID_BASE;
    oriel_buffer_init(&c->inbox);
    oriel_buffer_init(&c->fds_in);
    oriel_list_init(&c->globals);
    c->handlers = oriel_map_new(ORIEL_MAP_U64);

    /* wl_display (id 1) + wl_registry via wl_display.get_registry (opcode 1):
     * new_id argument. */
    oriel_wl_request *r = oriel_wl_req(c, 1, 1);
    oriel_wl_put_new_id(r, ORIEL_WL_REGISTRY_ID);
    if (oriel_wl_send(r) < 0) {
        oriel_error("wl: get_registry failed");
        oriel_wl_disconnect(c);
        return NULL;
    }
    return c;
}

void oriel_wl_disconnect(oriel_wl_conn *c)
{
    if (!c) return;
    close(c->fd);
    oriel_buffer_free(&c->inbox);
    oriel_buffer_free(&c->fds_in);
    oriel_list_link *p, *tmp;
    oriel_list_foreach_safe(&c->globals, p, tmp) {
        oriel_wl_global_ent *g = oriel_list_entry(p, oriel_wl_global_ent, link);
        free((void *)g->g.iface);
        free(g);
    }
    oriel_map_free(c->handlers);
    free(c);
}

int oriel_wl_fd(const oriel_wl_conn *c)
{
    return c ? c->fd : -1;
}

/* ---- Globals discovery ------------------------------------------------------ */

void oriel_wl_set_globals_handler(oriel_wl_conn *c, oriel_wl_globals_cb cb, void *ud)
{
    if (!c) return;
    c->globals_cb = cb;
    c->globals_ud = ud;
}

size_t oriel_wl_global_count(const oriel_wl_conn *c)
{
    return c ? c->nglobals : 0;
}

const oriel_wl_global *oriel_wl_global_at(const oriel_wl_conn *c, size_t i)
{
    if (!c || i >= c->nglobals) return NULL;
    oriel_list_link *p = c->globals.next;
    for (size_t k = 0; k < i; k++)
        p = p->next;
    return &oriel_list_entry(p, oriel_wl_global_ent, link)->g;
}

/* ---- Event handlers per object ---------------------------------------------- */

void oriel_wl_set_event_handler(oriel_wl_conn *c, uint32_t object,
                                 oriel_wl_event_cb cb, void *ud)
{
    if (!c) return;
    oriel_wl_event_ent *ent = oriel_map_get_u64(c->handlers, object);
    if (!ent) {
        ent = oriel_xcalloc(1, sizeof(*ent));
        oriel_map_set_u64(c->handlers, object, ent);
    }
    ent->cb = cb;
    ent->ud = ud;
}

/* ---- Marshalling --------------------------------------------------------------- */

oriel_wl_request *oriel_wl_req(oriel_wl_conn *c, uint32_t object, uint32_t opcode)
{
    /* The request struct embeds a small arena; header written on send. */
    oriel_wl_request *r = oriel_xcalloc(1, sizeof(*r));
    r->conn = c;
    r->object = object;
    r->opcode = opcode;
    return r;
}

static uint32_t *req_slot(oriel_wl_request *r)
{
    if (r->len + 4 > sizeof(r->buf))
        oriel_fatal("wl: request arena overflow");
    uint32_t *slot = (uint32_t *)((char *)r->buf + r->len);
    r->len += 4;
    return slot;
}

void oriel_wl_put_int(oriel_wl_request *r, int32_t v)
{
    *req_slot(r) = (uint32_t)v;
}

void oriel_wl_put_fixed(oriel_wl_request *r, double v)
{
    *req_slot(r) = (uint32_t)oriel_wl_double_to_fixed(v);
}

void oriel_wl_put_string(oriel_wl_request *r, const char *s)
{
    size_t len = strlen(s) + 1;
    uint32_t *lp = req_slot(r);
    *lp = (uint32_t)len;
    /* copy bytes + padding into the arena */
    size_t padded = (len + 3) & ~3u;
    if (r->len + padded > sizeof(r->buf))
        oriel_fatal("wl: request arena overflow");
    memcpy((char *)r->buf + r->len, s, len);
    /* zero padding */
    memset((char *)r->buf + r->len + len, 0, padded - len);
    r->len += padded;
}

void oriel_wl_put_array(oriel_wl_request *r, const void *data, size_t len)
{
    uint32_t *lp = req_slot(r);
    *lp = (uint32_t)len;
    size_t padded = (len + 3) & ~3u;
    if (r->len + padded > sizeof(r->buf))
        oriel_fatal("wl: request arena overflow");
    if (data && len)
        memcpy((char *)r->buf + r->len, data, len);
    memset((char *)r->buf + r->len + len, 0, padded - len);
    r->len += padded;
}

void oriel_wl_put_new_id(oriel_wl_request *r, uint32_t id)
{
    *req_slot(r) = id;
}

void oriel_wl_put_fd(oriel_wl_request *r, int fd)
{
    if (r->nfds >= ORIEL_ARRAY_LEN(r->fds))
        oriel_fatal("wl: too many fds in one request");
    r->fds[r->nfds++] = fd;
}

int oriel_wl_send(oriel_wl_request *r)
{
    if (!r) return -1;
    oriel_wl_conn *c = r->conn;
    /* Header: object id, then (size<<16)|opcode. */
    uint32_t header[2] = {
        r->object,
        ((uint32_t)(r->len + 8) << 16) | (r->opcode & 0xffff),
    };

    struct iovec iov[2] = {
        { .iov_base = header, .iov_len = 8 },
        { .iov_base = r->buf, .iov_len = r->len },
    };
    char cmsg_buf[CMSG_SPACE(sizeof(int) * 8)];
    memset(cmsg_buf, 0, sizeof(cmsg_buf));
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = iov;
    msg.msg_iovlen = 2;
    if (r->nfds) {
        msg.msg_control = cmsg_buf;
        msg.msg_controllen = CMSG_SPACE(sizeof(int) * r->nfds);
        struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int) * r->nfds);
        memcpy(CMSG_DATA(cmsg), r->fds, sizeof(int) * r->nfds);
    }

    ssize_t n;
    do {
        n = sendmsg(c->fd, &msg, MSG_NOSIGNAL);
    } while (n < 0 && errno == EINTR);

    free(r);
    if (n < 0) {
        oriel_error("wl: sendmsg: %s", strerror(errno));
        return -1;
    }
    return 0;
}

uint32_t oriel_wl_new_id(oriel_wl_conn *c)
{
    return c->next_id++;
}

/* ---- Demarshalling --------------------------------------------------------------- */

/* Parse events from the inbox; dispatch through handlers.  Returns the
 * number of events processed, or -1 on malformed input. */
static int wl_parse(oriel_wl_conn *c)
{
    int processed = 0;
    size_t off = 0;
    uint8_t *data = (uint8_t *)c->inbox.data;
    size_t avail = c->inbox.len;

    while (avail - off >= 8) {
        uint32_t object = ((uint32_t *)data)[off / 4];
        uint32_t word2  = ((uint32_t *)data)[off / 4 + 1];
        uint32_t size   = word2 >> 16;
        uint32_t opcode = word2 & 0xffff;
        if (size < 8 || size % 4 != 0) {
            oriel_error("wl: malformed event (size %u)", size);
            return -1;
        }
        if (avail - off < size)
            break;   /* partial message: wait for more bytes */

        oriel_wl_event ev = {
            .object = object,
            .opcode = opcode,
            .data = data + off + 8,
            .size = size - 8,
        };

        /* wl_registry events build the global list. */
        if (object == ORIEL_WL_REGISTRY_ID) {
            if (opcode == 0) {   /* wl_registry.global */
                uint32_t name = ((uint32_t *)ev.data)[0];
                uint32_t ilen = ((uint32_t *)ev.data)[1];
                const char *iface = (const char *)(ev.data + 8);
                uint32_t version = ((uint32_t *)(ev.data + 8 + ((ilen + 3) & ~3u)))[0];
                oriel_wl_global_ent *ent = oriel_xcalloc(1, sizeof(*ent));
                ent->g.id = name;
                ent->g.iface = oriel_xstrdup(iface);
                ent->g.version = version;
                oriel_list_append(&c->globals, &ent->link);
                c->nglobals++;
                if (c->globals_cb)
                    c->globals_cb(&ent->g, c->globals_ud);
            } else if (opcode == 1) {   /* wl_registry.global_remove */
                uint32_t name = ((uint32_t *)ev.data)[0];
                oriel_list_link *p, *tmp;
                oriel_list_foreach_safe(&c->globals, p, tmp) {
                    oriel_wl_global_ent *g = oriel_list_entry(p, oriel_wl_global_ent, link);
                    if (g->g.id == name) {
                        oriel_list_unlink(&g->link);
                        free((void *)g->g.iface);
                        free(g);
                        c->nglobals--;
                        break;
                    }
                }
            }
        }

        oriel_wl_event_ent *ent = oriel_map_get_u64(c->handlers, object);
        if (ent && ent->cb)
            ent->cb(c, &ev, ent->ud);

        processed++;
        off += size;
    }

    /* Consume what we parsed. */
    if (off) {
        memmove(c->inbox.data, (char *)c->inbox.data + off, c->inbox.len - off);
        c->inbox.len -= off;
    }
    return processed;
}

/* Pull bytes from the socket, then parse.  block=true waits for at least
 * one message (used by roundtrip); false drains only what is ready. */
static int wl_read_socket(oriel_wl_conn *c, bool block)
{
    bool got_any = false;
    for (;;) {
        char tmp[4096];
        int fd_flags = (block && !got_any) ? 0 : MSG_DONTWAIT;
        struct iovec iov = { .iov_base = tmp, .iov_len = sizeof(tmp) };
        char cmsg_buf[CMSG_SPACE(sizeof(int) * 28)];
        memset(cmsg_buf, 0, sizeof(cmsg_buf));
        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = cmsg_buf;
        msg.msg_controllen = sizeof(cmsg_buf);

        ssize_t n = recvmsg(c->fd, &msg, fd_flags);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;   /* drained */
            oriel_error("wl: recvmsg: %s", strerror(errno));
            return -1;
        }
        if (n == 0) {
            /* EOF: the compositor is gone.  If we already drained events
             * this pass, let the caller parse them first (the connection
             * will fail on the next read with no data). */
            if (got_any)
                break;
            oriel_error("wl: compositor closed the connection");
            return -1;
        }

        /* Stash any received fds (order-matched to messages). */
        for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
            if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
                int nf = (int)((cm->cmsg_len - CMSG_LEN(0)) / sizeof(int));
                oriel_buffer_append(&c->fds_in, CMSG_DATA(cm), (size_t)nf * sizeof(int));
                c->nfds_in += (size_t)nf;
            }
        }

        oriel_buffer_append(&c->inbox, tmp, (size_t)n);
        got_any = true;
        /* Loop continues with MSG_DONTWAIT: drain what is buffered,
         * then return so the caller can parse. */
    }
    return 0;
}

static void trip_done_cb(oriel_wl_conn *c, const oriel_wl_event *ev, void *ud)
{
    ORIEL_UNUSED(c);
    ORIEL_UNUSED(ev);
    *(bool *)ud = true;
}

/* ---- test hooks --------------------------------------------------------------- */

oriel_wl_conn *oriel_wl_test_connect_fd(int fd)
{
    oriel_wl_conn *c = oriel_xcalloc(1, sizeof(*c));
    c->fd = fd;
    c->next_id = CLIENT_ID_BASE;
    oriel_buffer_init(&c->inbox);
    oriel_buffer_init(&c->fds_in);
    oriel_list_init(&c->globals);
    c->handlers = oriel_map_new(ORIEL_MAP_U64);

    oriel_wl_request *r = oriel_wl_req(c, 1, 1);
    oriel_wl_put_new_id(r, ORIEL_WL_REGISTRY_ID);
    if (oriel_wl_send(r) < 0) {
        oriel_wl_disconnect(c);
        return NULL;
    }
    return c;
}

uint32_t oriel_wl_test_new_id(uint32_t next)
{
    return CLIENT_ID_BASE + next;
}

int oriel_wl_dispatch(oriel_wl_conn *c)
{
    if (!c) return -1;
    if (wl_read_socket(c, false) < 0)
        return -1;
    return wl_parse(c);
}

int oriel_wl_roundtrip(oriel_wl_conn *c)
{
    if (!c) return -1;
    /* wl_display.sync: opcode 0, new_id callback. */
    uint32_t cb_id = oriel_wl_new_id(c);
    oriel_wl_request *r = oriel_wl_req(c, 1 /* wl_display */, 0 /* sync */);
    oriel_wl_put_new_id(r, cb_id);
    if (oriel_wl_send(r) < 0)
        return -1;

    /* Block until the callback arrives (handler sets 'done'). */
    bool done = false;
    oriel_wl_set_event_handler(c, cb_id, trip_done_cb, &done);
    while (!done) {
        int rc = wl_read_socket(c, true);
        /* Parse first: events read before an EOF must still dispatch. */
        if (wl_parse(c) < 0) {
            oriel_wl_set_event_handler(c, cb_id, NULL, NULL);
            return -1;
        }
        if (rc < 0) {
            oriel_wl_set_event_handler(c, cb_id, NULL, NULL);
            return -1;   /* EOF with nothing new: truly gone */
        }
    }
    oriel_wl_set_event_handler(c, cb_id, NULL, NULL);
    return 0;
}
