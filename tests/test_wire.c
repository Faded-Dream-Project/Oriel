/* Unit tests: the libwayland-based Wayland client layer.
 *
 * Headless: oriel_wl_connect() must fail cleanly (no $WAYLAND_DISPLAY).
 * The wire protocol itself is libwayland's job now; Oriel's tests cover
 * the wrapper contract — connect/disconnect lifecycle, registry globals
 * bookkeeping, roundtrip, fixed-point helpers — against an in-process
 * fake compositor over a socketpair speaking the real wire protocol.
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <unistd.h>

#include <wayland-client.h>

#include "oriel/oriel.h"
#include "backend/wayland/wl_int.h"    /* oriel_wl__memfd (internal) */

static int failures = 0;
static int checks = 0;

#define CHECK(cond) do { \
    checks++; \
    if (!(cond)) { \
        failures++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

/* ---- headless connect -------------------------------------------------- */

static void test_connect_headless(void)
{
    /* No compositor in the test environment: must fail cleanly. */
    unsetenv("WAYLAND_DISPLAY");
    oriel_wl_conn *c = oriel_wl_connect(NULL);
    CHECK(c == NULL);
}

/* ---- globals bookkeeping via fake compositor ---------------------------- */

static uint32_t seen_name;
static char seen_iface[64];
static uint32_t seen_version;
static int n_globals = 0;

static void on_global(const oriel_wl_global *g, void *ud)
{
    (void)ud;
    seen_name = g->id;
    snprintf(seen_iface, sizeof(seen_iface), "%s", g->iface);
    seen_version = g->version;
    n_globals++;
}

/* Fake compositor: enough real wire protocol over a socketpair to
 * satisfy libwayland — answer get_registry with one wl_registry.global
 * event, answer wl_display.sync with wl_callback.done. */
static int fake_compositor(int fd)
{
    uint8_t buf[512];
    size_t have = 0;

    for (int msg = 0; msg < 2; msg++) {
        while (have < 8) {
            ssize_t n = read(fd, buf + have, sizeof(buf) - have);
            if (n < 0) return 2;
            if (n == 0) return 3;
            have += (size_t)n;
        }
        for (;;) {
            if (have < 8) break;
            uint32_t word2 = (uint32_t)buf[4] | ((uint32_t)buf[5] << 8) |
                             ((uint32_t)buf[6] << 16) | ((uint32_t)buf[7] << 24);
            uint32_t msize = word2 >> 16;
            if (msize < 8 || msize % 4) return 4;
            if (have < msize) {
                ssize_t n = read(fd, buf + have, sizeof(buf) - have);
                if (n <= 0) return 5;
                have += (size_t)n;
                continue;
            }
            uint32_t object = (uint32_t)buf[0] | ((uint32_t)buf[1] << 8) |
                              ((uint32_t)buf[2] << 16) | ((uint32_t)buf[3] << 24);
            uint32_t opcode = word2 & 0xffffu;

            if (msg == 0) {
                /* get_registry: object=1, opcode=1, size=12, new_id */
                if (object != 1 || opcode != 1 || msize != 12) return 7;
                uint32_t reg_id = (uint32_t)buf[8] | ((uint32_t)buf[9] << 8) |
                                  ((uint32_t)buf[10] << 16) |
                                  ((uint32_t)buf[11] << 24);
                /* wl_registry.global: name=7 "wl_output" v4 */
                const char *iface = "wl_output";
                size_t ilen = strlen(iface) + 1;
                size_t padded = (ilen + 3) & ~(size_t)3;
                size_t esize = 8 + 4 + 4 + padded + 4;
                uint32_t ev[16] = { 0 };
                ev[0] = reg_id;
                ev[1] = (uint32_t)((esize << 16) | 0);
                ev[2] = 7;
                ev[3] = (uint32_t)ilen;
                memcpy(&ev[4], iface, ilen);
                ev[4 + padded / 4] = 4;
                if (write(fd, ev, esize) != (ssize_t)esize) return 8;
            } else {
                /* sync: object=1, opcode=0, size=12, new_id=callback */
                if (object != 1 || opcode != 0 || msize != 12) return 9;
                uint32_t cb_id = (uint32_t)buf[8] | ((uint32_t)buf[9] << 8) |
                                 ((uint32_t)buf[10] << 16) |
                                 ((uint32_t)buf[11] << 24);
                /* wl_callback.done: opcode 0, serial 0 */
                uint32_t done[3] = { cb_id, (uint32_t)((12u << 16) | 0u), 0 };
                if (write(fd, done, 12) != 12) return 10;
            }
            memmove(buf, buf + msize, have - msize);
            have -= msize;
            break;
        }
    }
    return 0;
}

static void test_roundtrip_with_fake_compositor(void)
{
    int sp[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sp) == 0);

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

    /* Client: libwayland on the raw fd; Oriel wrapper on top. */
    struct wl_display *display = wl_display_connect_to_fd(sp[1]);
    CHECK(display != NULL);
    if (!display) {
        close(sp[1]);
        return;
    }
    oriel_wl_conn *c = oriel_wl_connect_fd(display);
    CHECK(c != NULL);
    if (!c) {
        wl_display_disconnect(display);
        close(sp[1]);
        return;
    }
    oriel_wl_set_globals_handler(c, on_global, NULL);

    CHECK(oriel_wl_roundtrip(c) == 0);
    CHECK(n_globals == 1);
    CHECK(seen_name == 7);
    CHECK(strcmp(seen_iface, "wl_output") == 0);
    CHECK(seen_version == 4);
    CHECK(oriel_wl_global_count(c) == 1);
    const oriel_wl_global *g = oriel_wl_global_at(c, 0);
    CHECK(g && g->id == 7 && strcmp(g->iface, "wl_output") == 0);

    oriel_wl_disconnect(c);   /* wrapper owns the display; frees it */

    int status = 0;
    waitpid(pid, &status, 0);
    CHECK(WIFEXITED(status));
}

/* ---- fixed-point helpers ------------------------------------------------- */

static void test_helpers(void)
{
    CHECK(oriel_wl_double_to_fixed(1.0) == 256);
    CHECK(oriel_wl_fixed_to_double(256) == 1.0);
    CHECK(oriel_wl_double_to_fixed(0.5) == 128);
    CHECK(oriel_wl_fixed_to_double(-256) == -1.0);
}


/* ---- v0.3: evdev->keysym keymap table ---------------------------------- */

static void test_wl_keymap(void)
{
    /* printable range */
    CHECK(oriel_wl_keycode_to_keysym(0x10, false) == 'q');
    CHECK(oriel_wl_keycode_to_keysym(0x10, true) == 'Q');
    CHECK(oriel_wl_keycode_to_keysym(0x1e, false) == 'a');
    CHECK(oriel_wl_keycode_to_keysym(0x1e, true) == 'A');
    CHECK(oriel_wl_keycode_to_keysym(0x02, false) == '1');
    CHECK(oriel_wl_keycode_to_keysym(0x02, true) == '!');
    CHECK(oriel_wl_keycode_to_keysym(0x39, false) == ' ');
    CHECK(oriel_wl_keycode_to_keysym(0x0e, false) == 0xff08);  /* BackSpace */
    /* function + edit keys */
    CHECK(oriel_wl_keycode_to_keysym(0x3b, false) == 0xffbe);  /* F1 */
    CHECK(oriel_wl_keycode_to_keysym(0x46, false) == 0xffc9);  /* F12 */
    CHECK(oriel_wl_keycode_to_keysym(0x1c, false) == 0xff0d);  /* Return */
    /* unmapped code */
    CHECK(oriel_wl_keycode_to_keysym(0x200, false) == 0);
}

/* ---- v0.3: pixbuf damage interop with wl_shm commit ordering ----------- */

static void test_wl_damage_model(void)
{
    /* The damage box drives wl_surface.damage; verify the bbox math on a
     * sequence like the bar's redraw. */
    oriel_pixel_buffer *pb = oriel_pixbuf_new(64, 32);
    oriel_pixbuf_damage_clear(pb);
    CHECK(!oriel_pixbuf_get_damage(pb, NULL, NULL, NULL, NULL));
    oriel_fill_rect(pb, 0, 10, 4, 8, 6);
    int x, y, w, h;
    CHECK(oriel_pixbuf_get_damage(pb, &x, &y, &w, &h));
    CHECK(x == 10 && y == 4 && w == 8 && h == 6);
    oriel_clear(pb, 0);
    CHECK(oriel_pixbuf_get_damage(pb, &x, &y, &w, &h));
    CHECK(x == 0 && y == 0 && w == 64 && h == 32);
    oriel_pixbuf_destroy(pb);
}

/* Roadmap Phase 0: 'SHM segment mode 0600'.  The toolkit's shm
 * segments (memfd or /dev/shm fallback) must not be group/world
 * accessible -- memfd_create defaults to 0777. */
static void test_shm_mode(void)
{
    int fd = oriel_wl__memfd(4096);
    CHECK(fd >= 0);
    if (fd >= 0) {
        struct stat st;
        CHECK(fstat(fd, &st) == 0);
        CHECK((st.st_mode & 0777) == 0600);
        close(fd);
    }
}

int main(void)
{
    test_shm_mode();
    test_wl_keymap();
    test_wl_damage_model();
    oriel_init();
    test_connect_headless();
    test_roundtrip_with_fake_compositor();
    test_helpers();
    oriel_fini();
    printf("test_wire: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
