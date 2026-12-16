/* wl_shot — E2E helper: capture a frame through Oriel's wlr-screencopy
 * client API and verify it.
 *
 * Connects to the socket, checks zwlr_screencopy_manager_v1 support,
 * captures the whole first output, and prints:
 *   WL_SHOT <w>x<h> stride=<s> — plus CAPTURE-OK when the buffer has
 *   nonzero pixels (the headless output shows the bar/test surfaces),
 *   WL_SHOT UNSUPPORTED when the compositor lacks the protocol (weston
 *   kiosk-shell: not a failure there, the harness treats it as skip).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "oriel/oriel.h"

int main(int argc, char **argv)
{
    const char *sock = argc > 1 ? argv[1] : NULL;
    oriel_init();
    oriel_log_set_level(ORIEL_LOG_WARN);

    oriel_wl_conn *c = oriel_wl_connect(sock);
    if (!c) {
        printf("WL_SHOT NO-CONN\n");
        return 1;
    }
    oriel_wl_roundtrip(c);

    if (!oriel_wl_capture_supported(c)) {
        printf("WL_SHOT UNSUPPORTED\n");
        oriel_wl_disconnect(c);
        return 0;   /* not a failure: compositor without screencopy */
    }

    oriel_wl_capture *cap = oriel_wl_capture_begin(c, 0, 0, 0, 0);
    if (!cap) {
        printf("WL_SHOT BEGIN-FAILED\n");
        oriel_wl_disconnect(c);
        return 1;
    }
    int w = 0, h = 0;
    oriel_wl_capture_size(cap, &w, &h);
    printf("WL_SHOT %dx%d stride=%d\n", w, h, oriel_wl_capture_stride(cap));

    oriel_pixel_buffer *pb = oriel_wl_capture_finish(cap, 5000);
    if (!pb) {
        printf("CAPTURE-FAILED\n");
        oriel_wl_capture_destroy(cap);
        oriel_wl_disconnect(c);
        return 1;
    }
    /* Count nonzero pixels: a real frame of a live headless session has
     * content; an all-zero buffer means the copy path wrote nothing. */
    size_t lit = 0;
    for (int y = 0; y < pb->height; y++)
        for (int x = 0; x < pb->width; x++)
            if (((uint32_t *)(pb->pixels + (size_t)y * pb->stride))[x] &
                0x00FFFFFF)
                lit++;
    printf("%s (%zu lit pixels)\n", lit ? "CAPTURE-OK" : "CAPTURE-BLANK", lit);

    oriel_pixbuf_destroy(pb);
    oriel_wl_capture_destroy(cap);
    oriel_wl_disconnect(c);
    oriel_fini();
    return lit ? 0 : 2;
}
