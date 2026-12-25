/* GPU smoke test — run under a display (Xvfb in the E2E suite).
 *
 * Verifies the real-GLX path end to end:
 *   1. libGL runtime loads (dlopen),
 *   2. a GLX context can be created and bound to a window,
 *   3. a texture upload + draw + swap completes without error.
 * If the server has no GLX at all (possible on minimal Xvfb builds),
 * the test asserts the documented graceful fallback instead:
 * oriel_x11_gpu_init() returns false and nothing crashes.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <X11/Xlib.h>
#include <X11/Xutil.h>

#include "oriel/oriel.h"

int main(void)
{
    oriel_init();

    oriel_x11 *x = oriel_x11_open(NULL);
    if (!x) {
        fprintf(stderr, "test_gpu: cannot open display\n");
        return 1;
    }

    if (!oriel_gpu_available(NULL)   /* §9: table probe */) {
        printf("test_gpu: libGL runtime unavailable — fallback OK (no crash)\n");
        oriel_x11_close(x);
        return 0;
    }

    Display *dpy = oriel_x11_display(x);
    int screen = DefaultScreen(dpy);
    Window win = XCreateSimpleWindow(dpy, RootWindow(dpy, screen),
                                     0, 0, 128, 128, 0, 0, 0);
    XMapWindow(dpy, win);
    XFlush(dpy);

    if (!oriel_x11_gpu_init(x, win, 128, 128)) {
        /* GL present but context failed (e.g. no GLX visual on this
         * server): that must degrade, not die. */
        printf("test_gpu: GLX context unavailable — fallback OK (no crash)\n");
        XDestroyWindow(dpy, win);
        oriel_x11_close(x);
        return 0;
    }

    /* Full frame: clear, upload a pixbuf as texture, draw, swap. */
    if (!oriel_gpu_begin(oriel_x11_gpu(x), NULL)) {
        fprintf(stderr, "test_gpu: gpu_begin failed\n");
        return 1;
    }
    oriel_pixel_buffer *b = oriel_pixbuf_new(64, 64);
    oriel_clear(b, oriel_rgb_hex(0x3366cc));
    oriel_fill_rect(b, oriel_rgb_hex(0xffcc00), 8, 8, 48, 48);
    oriel_gpu_tex t = oriel_gpu_tex_upload(oriel_x11_gpu(x), b);
    oriel_gpu_draw_tex(oriel_x11_gpu(x), t, 32, 32, 64, 64);
    oriel_gpu_end(oriel_x11_gpu(x));
    oriel_gpu_tex_destroy(oriel_x11_gpu(x), t);

    /* Per-surface texture cache (v0.2.1): same surface id must reuse the
     * same texture object; a damage-marked update keeps the id too; drop
     * frees it. */
    oriel_pixbuf_damage_clear(b);
    oriel_gpu_tex c1 = oriel_gpu_tex_cache_put(oriel_x11_gpu(x), 0xabc, b);
    if (c1 == ORIEL_GPU_TEX_NONE) {
        fprintf(stderr, "test_gpu: tex_cache_put failed\n");
        return 1;
    }
    oriel_gpu_tex c2 = oriel_gpu_tex_cache_put(oriel_x11_gpu(x), 0xabc, b);
    if (c1 != c2) {
        fprintf(stderr, "test_gpu: cache did not reuse texture\n");
        return 1;
    }
    /* Partial-damage refresh keeps the texture id as well. */
    oriel_pixbuf_damage_clear(b);
    oriel_fill_rect(b, oriel_rgb_hex(0xff0000), 16, 16, 8, 8);
    oriel_gpu_tex c3 = oriel_gpu_tex_cache_put(oriel_x11_gpu(x), 0xabc, b);
    if (c3 != c1) {
        fprintf(stderr, "test_gpu: damage refresh changed texture id\n");
        return 1;
    }
    oriel_gpu_tex_cache_drop(oriel_x11_gpu(x), 0xabc);
    if (oriel_gpu_tex_cache_get(oriel_x11_gpu(x), 0xabc) != ORIEL_GPU_TEX_NONE) {
        fprintf(stderr, "test_gpu: cache_drop did not free\n");
        return 1;
    }
    oriel_pixbuf_destroy(b);

    oriel_x11_gpu_finish(x);
    XDestroyWindow(dpy, win);
    oriel_x11_close(x);
    oriel_fini();
    printf("test_gpu: GLX context + texture frame OK\n");
    return 0;
}
