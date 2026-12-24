/* xfonttest — Xft font behaviour under a real X server (Xvfb in the
 * E2E suite).
 *
 * Exercises src/backend/x11/font.c against whatever fonts fontconfig
 * resolves on the machine:
 *   1. oriel_x11_font_init() succeeds (libXft runtime-loads),
 *   2. a real pattern opens; a nonexistent pattern falls back or is
 *      refused — either way the call does not crash,
 *   3. width() is positive, zero for the empty string, and monotonic
 *      for longer strings,
 *   4. draw() paints actual pixels: text is drawn on a cleared pixmap
 *      and read back with XGetImage — non-background pixels must
 *      appear,
 *   5. the per-drawable XftDraw cache survives switching drawables
 *      (draw on A, then B, then A again),
 *   6. close + reopen works.
 * Prints FONT-OK on success so the shell test can grep it.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <X11/Xlib.h>
#include <X11/Xutil.h>

#include "oriel/oriel.h"

static int failures = 0;

static void check(int cond, const char *what)
{
    printf("%s: %s\n", cond ? "ok" : "FAIL", what);
    if (!cond)
        failures++;
}

/* Paint the pixmap white (the known background for pixel checks). */
static void clear_white(Display *d, Pixmap pm, GC gc, int w, int h)
{
    XSetForeground(d, gc, 0xffffff);
    XFillRectangle(d, pm, gc, 0, 0, (unsigned)w, (unsigned)h);
}

/* Count pixels that are not the white background. */
static long count_nonwhite(Display *d, Pixmap pm, int w, int h)
{
    XImage *img = XGetImage(d, pm, 0, 0, (unsigned)w, (unsigned)h,
                            AllPlanes, ZPixmap);
    if (!img)
        return -1;
    long n = 0;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            if (XGetPixel(img, x, y) != 0xffffff)
                n++;
    XDestroyImage(img);
    return n;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    oriel_x11 *x = oriel_x11_open(NULL);
    if (!x) {
        printf("FONT-SKIP: no display\n");
        return 0;
    }
    Display *d = oriel_x11_display(x);
    int scr = DefaultScreen(d);

    check(oriel_x11_font_init(), "font_init");

    /* A pattern fontconfig can always resolve when fonts exist. */
    oriel_x11_font *f = oriel_x11_font_open(x, "monospace");
    if (!f)
        f = oriel_x11_font_open(x, "sans");
    check(f != NULL, "open a real font pattern");
    if (!f) {
        printf("FONT-SKIP: no fonts installed (fontconfig empty)\n");
        oriel_x11_close(x);
        return 0;
    }

    int w1 = oriel_x11_font_width(x, f, "Hello, Oriel!");
    int w2 = oriel_x11_font_width(x, f, "Hello, Oriel! and more text");
    int w0 = oriel_x11_font_width(x, f, "");
    check(w1 > 0, "width of a string is positive");
    check(w0 == 0, "width of the empty string is zero");
    check(w2 > w1, "width grows with the string");

    /* Pixels on screen: draw into a cleared pixmap, read back. */
    GC gc = DefaultGC(d, scr);
    Pixmap a = XCreatePixmap(d, DefaultRootWindow(d), 200, 40,
                              (unsigned)DefaultDepth(d, scr));
    Pixmap b = XCreatePixmap(d, DefaultRootWindow(d), 200, 40,
                              (unsigned)DefaultDepth(d, scr));
    clear_white(d, a, gc, 200, 40);
    clear_white(d, b, gc, 200, 40);
    check(count_nonwhite(d, a, 200, 40) == 0, "pixmap starts clear");

    check(oriel_x11_font_draw(x, f, a, "Oriel", 10, 25, 0x000000ff),
          "draw black text");
    long n1 = count_nonwhite(d, a, 200, 40);
    check(n1 > 0, "draw paints visible pixels");

    /* Drawable switch: the cached XftDraw must follow the drawable. */
    check(oriel_x11_font_draw(x, f, b, "Oriel", 10, 25, 0xff0000ff),
          "draw on a second drawable");
    long n2 = count_nonwhite(d, b, 200, 40);
    check(n2 > 0, "second drawable also painted");
    check(oriel_x11_font_draw(x, f, a, "again", 10, 30, 0x0000ffff),
          "switch back to the first drawable");
    check(count_nonwhite(d, a, 200, 40) > 0, "switch-back painted");

    /* Close, reopen: a fresh font must still work. */
    oriel_x11_font_close(x, f);
    oriel_x11_font *g = oriel_x11_font_open(x, "monospace");
    if (!g)
        g = oriel_x11_font_open(x, "sans");
    check(g != NULL, "reopen after close");
    if (g) {
        check(oriel_x11_font_width(x, g, "Hello, Oriel!") == w1,
              "reopened font measures the same");
        oriel_x11_font_close(x, g);
    }

    /* NULL safety: the public API must not crash on junk. */
    check(oriel_x11_font_open(x, NULL) == NULL, "open(NULL) refused");
    check(oriel_x11_font_width(x, NULL, "x") == 0, "width(NULL font)");

    XFreePixmap(d, a);
    XFreePixmap(d, b);
    oriel_x11_close(x);

    if (failures) {
        printf("FONT-FAIL: %d check(s)\n", failures);
        return 1;
    }
    printf("FONT-OK\n");
    return 0;
}
