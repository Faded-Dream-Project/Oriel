/* oriel-bar-wl — the Wayland mode of oriel-bar (v0.3 client toolkit).
 *
 * layer-shell panel when the compositor has zwlr_layer_shell_v1,
 * xdg-toplevel fallback otherwise (kiosk shells).  Rendering is pure
 * software into wl_shm; text uses Oriel's embedded 5x7 pixbuf font
 * (v0.5) — no Xft, no fontconfig, no font files on the Wayland side.
 *
 * Usage: oriel-bar-wl [-s SOCKET] [-H HEIGHT]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <poll.h>

#include "oriel/oriel.h"

int main(int argc, char **argv)
{
    const char *sock = NULL;
    int height = 26;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-s") && i + 1 < argc) sock = argv[++i];
        else if (!strcmp(argv[i], "-H") && i + 1 < argc) height = atoi(argv[++i]);
        if (!sock && getenv("WAYLAND_DISPLAY")) sock = getenv("WAYLAND_DISPLAY");
    }
    if (height < 12 || height > 128) height = 26;

    oriel_init();
    oriel_log_set_level(ORIEL_LOG_WARN);
    oriel_wl_conn *c = oriel_wl_connect(sock);
    if (!c) {
        fprintf(stderr, "oriel-bar-wl: cannot connect to compositor\n");
        return 1;
    }
    oriel_wl_roundtrip(c);

    uint32_t bg = oriel_rgb_hex(0x1a1a2e), fg = oriel_rgb_hex(0xe0e0e0);

    bool have_layer = false;
    for (size_t i = 0; i < oriel_wl_global_count(c); i++)
        if (!strcmp(oriel_wl_global_at(c, i)->iface, "zwlr_layer_shell_v1"))
            have_layer = true;

    oriel_wl_window_info info = {
        .role = ORIEL_WL_ROLE_LAYER,
        .layer = ORIEL_WL_LAYER_TOP,
        .anchor = ORIEL_WL_ANCHOR_TOP | ORIEL_WL_ANCHOR_LEFT
                  | ORIEL_WL_ANCHOR_RIGHT,
        .height = height,
        .exclusive_zone = height,
        .title = "oriel-bar",
    };
    if (!have_layer) {
        info.role = ORIEL_WL_ROLE_TOPLEVEL;
        info.width = 640;
        info.anchor = 0;
        fprintf(stderr, "oriel-bar-wl: no layer-shell; xdg fallback\n");
    }
    oriel_wl_window *win = oriel_wl_window_new(c, &info);
    if (!win) {
        fprintf(stderr, "oriel-bar-wl: window creation failed\n");
        return 1;
    }
    oriel_wl_bind_seat(c);

    /* Wait for the first configure (2 s budget). */
    int w = 0, h = 0;
    for (int i = 0; i < 80; i++) {
        struct pollfd pfd = { .fd = oriel_wl_fd(c), .events = POLLIN };
        poll(&pfd, 1, 25);
        if (oriel_wl_dispatch(c) < 0) break;
        oriel_wl_window_get_size(win, &w, &h);
        if (w > 0 && h > 0) break;
    }
    oriel_wl_window_get_size(win, &w, &h);
    if (w <= 0) w = 640;
    if (h <= 0) h = height;

    oriel_wl_shm_buffer *buf = oriel_wl_shm_buffer_new(c, w, h);
    if (!buf) {
        fprintf(stderr, "oriel-bar-wl: shm buffer failed\n");
        return 1;
    }

    for (;;) {
        oriel_pixel_buffer *pb = oriel_wl_shm_pixbuf(buf);
        char clock[16];
        time_t t = time(NULL);
        struct tm tmv;
        localtime_r(&t, &tmv);
        strftime(clock, sizeof(clock), "%H:%M:%S", &tmv);
        oriel_clear(pb, bg);
        oriel_draw_text(pb, fg, 8, (h - oriel_text_height()) / 2, clock);
        oriel_draw_hline(pb, oriel_rgb_hex(0x6633cc), 0, w - 1, h - 1);
        oriel_wl_surface_set_opaque(oriel_wl_window_surface(win), w, h);
        oriel_wl_shm_commit(buf, oriel_wl_window_surface(win));

        struct pollfd pfd = { .fd = oriel_wl_fd(c), .events = POLLIN };
        int n = poll(&pfd, 1, 250);
        if (n < 0) break;
        if (n > 0 && oriel_wl_dispatch(c) < 0) break;
    }
    oriel_wl_shm_buffer_destroy(buf);
    oriel_wl_window_destroy(win);
    oriel_wl_disconnect(c);
    oriel_fini();
    return 0;
}
