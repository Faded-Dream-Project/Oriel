/* Unit tests: Wayland wire marshalling.
 *
 * Uses a socketpair as a fake compositor: a real oriel_wl_conn cannot be
 * built via oriel_wl_connect() without $WAYLAND_DISPLAY, so this test
 * validates the byte-level protocol with a hand-written server side and
 * a wire-level test hook (see wire_test.c: oriel_wl_test_connect_fd()).
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "oriel/oriel.h"

static int failures = 0;
static int checks = 0;

#define CHECK(cond) do { \
    checks++; \
    if (!(cond)) { \
        failures++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

static uint32_t seen_global_name;
static char seen_global_iface[64];
static uint32_t seen_global_version;
static int n_globals_seen = 0;

static void on_global(const oriel_wl_global *g, void *ud)
{
    (void)ud;
    seen_global_name = g->id;
    snprintf(seen_global_iface, sizeof(seen_global_iface), "%s", g->iface);
    seen_global_version = g->version;
    n_globals_seen++;
}

/* Fake compositor: serve one socketpair end.
 *
 * Requests may coalesce into one read; parse the byte stream one
 * 8-byte-headed message at a time instead of assuming 1 read = 1 message. */
static int fake_compositor(int fd)
{
    uint8_t buf[512];
    size_t have = 0;

    /* Read messages sequentially: get_registry, then sync. */
    for (int msg = 0; msg < 2; msg++) {
        while (have < 8) {
            ssize_t n = read(fd, buf + have, sizeof(buf) - have);
            if (n < 0) return 2;
            if (n == 0) return 3;
            have += (size_t)n;
        }
        /* Parse every complete message currently buffered. */
        for (;;) {
            if (have < 8) break;
            uint32_t hdr2 = (uint32_t)buf[4] | ((uint32_t)buf[5] << 8) |
                            ((uint32_t)buf[6] << 16) | ((uint32_t)buf[7] << 24);
            uint32_t msize = hdr2 >> 16;
            if (msize < 8 || msize % 4) return 4;
            if (have < msize) {
                ssize_t n = read(fd, buf + have, sizeof(buf) - have);
                if (n < 0) return 5;
                if (n == 0) return 6;
                have += (size_t)n;
                continue;
            }
            uint32_t object = (uint32_t)buf[0] | ((uint32_t)buf[1] << 8) |
                              ((uint32_t)buf[2] << 16) | ((uint32_t)buf[3] << 24);
            uint32_t opcode = hdr2 & 0xffffu;
            if (msg == 0) {
                /* expect get_registry */
                if (object != 1 || opcode != 1 || msize != 12) return 7;
                uint32_t newid = (uint32_t)buf[8] | ((uint32_t)buf[9] << 8) |
                                 ((uint32_t)buf[10] << 16) | ((uint32_t)buf[11] << 24);
                if (newid != 2) return 8;

                /* Send one wl_registry.global for "wl_output" name=7 v4. */
                const char *iface = "wl_output";
                size_t ilen = strlen(iface) + 1;
                size_t padded = (ilen + 3) & ~(size_t)3;
                size_t esize = 8 + 4 + 4 + padded + 4;
                uint32_t ev[16] = { 0 };
                ev[0] = 2;
                ev[1] = (uint32_t)((esize << 16) | 0);
                ev[2] = 7;
                ev[3] = (uint32_t)ilen;
                memcpy(&ev[4], iface, ilen);
                ev[4 + padded / 4] = 4;
                if (write(fd, ev, esize) != (ssize_t)esize) return 9;
            } else {
                /* expect wl_display.sync; answer with wl_callback.done */
                if (object != 1 || opcode != 0 || msize != 12) return 10;
                uint32_t cb_id = (uint32_t)buf[8] | ((uint32_t)buf[9] << 8) |
                                 ((uint32_t)buf[10] << 16) | ((uint32_t)buf[11] << 24);
                uint32_t done[3] = { cb_id, (uint32_t)((12u << 16) | 0u), 0 };
                if (write(fd, done, 12) != 12) return 11;
            }
            memmove(buf, buf + msize, have - msize);
            have -= msize;
            break;   /* next expected message */
        }
    }
    return 0;
}

static void test_wire_roundtrip(void)
{
    int sp[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sp) == 0);

    /* Fake compositor in a forked child. */
    fflush(NULL);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        close(sp[1]);
        int rc = fake_compositor(sp[0]);
        close(sp[0]);
        _exit(rc);
    }
    close(sp[0]);

    /* Client: connect the wire to the socketpair fd directly. */
    oriel_wl_conn *c = oriel_wl_test_connect_fd(sp[1]);
    CHECK(c != NULL);
    if (!c) {
        close(sp[1]);
        return;
    }

    oriel_wl_set_globals_handler(c, on_global, NULL);
    CHECK(oriel_wl_roundtrip(c) == 0);

    CHECK(n_globals_seen == 1);
    CHECK(seen_global_name == 7);
    CHECK(strcmp(seen_global_iface, "wl_output") == 0);
    CHECK(seen_global_version == 4);
    CHECK(oriel_wl_global_count(c) == 1);
    const oriel_wl_global *g = oriel_wl_global_at(c, 0);
    CHECK(g && g->id == 7 && strcmp(g->iface, "wl_output") == 0);

    oriel_wl_disconnect(c);

    int status = 0;
    waitpid(pid, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/* Marshalling sanity: new ids grow monotonically; fixed-point helpers. */
static void test_helpers(void)
{
    CHECK(oriel_wl_test_new_id(0) == 0x40000000u);
    CHECK(oriel_wl_test_new_id(3) == 0x40000003u);
    CHECK(oriel_wl_double_to_fixed(1.0) == 256);
    CHECK(oriel_wl_fixed_to_double(256) == 1.0);
    CHECK(oriel_wl_double_to_fixed(0.5) == 128);
}

int main(void)
{
    oriel_init();
    test_helpers();
    test_wire_roundtrip();
    oriel_fini();
    printf("test_wire: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
