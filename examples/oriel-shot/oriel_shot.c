/* oriel-shot — screenshot tool built on Oriel's X11 backend.
 *
 * Captures the root window (or a region) via XGetImage, converts the
 * ZPixmap to RGB, writes a binary PPM (P6) on stdout or a file.  Plain
 * XGetImage keeps it dependency-free; the MIT-SHM path is used by the
 * library draw API, not needed for a one-shot capture.
 *
 * Usage: oriel-shot [-d display] [-o out.ppm] [-g WxH+X+Y] [-q]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <X11/Xlib.h>
#include <X11/Xutil.h>

#include "oriel/oriel.h"

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [-d display] [-o out.ppm] [-g WxH+X+Y]\n"
            "  -d display   X display to connect to\n"
            "  -o file      output PPM (P6) path, default: stdout\n"
            "  -g WxH+X+Y   capture region, default: whole screen\n",
            argv0);
    exit(1);
}

int main(int argc, char **argv)
{
    const char *display = NULL;
    const char *outfile = NULL;
    const char *geom = NULL;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-d") && i + 1 < argc) display = argv[++i];
        else if (!strcmp(argv[i], "-o") && i + 1 < argc) outfile = argv[++i];
        else if (!strcmp(argv[i], "-g") && i + 1 < argc) geom = argv[++i];
        else usage(argv[0]);
    }

    oriel_init();

    Display *dpy = XOpenDisplay(display);
    if (!dpy) {
        fprintf(stderr, "oriel-shot: cannot open display\n");
        return 1;
    }
    int screen = DefaultScreen(dpy);
    Window root = RootWindow(dpy, screen);

    int x = 0, y = 0;
    int w = DisplayWidth(dpy, screen);
    int h = DisplayHeight(dpy, screen);
    if (geom) {
        if (sscanf(geom, "%dx%d+%d+%d", &w, &h, &x, &y) != 4) {
            fprintf(stderr, "oriel-shot: bad geometry '%s'\n", geom);
            XCloseDisplay(dpy);
            return 1;
        }
        if (w <= 0 || h <= 0 || x < 0 || y < 0) {
            fprintf(stderr, "oriel-shot: bad geometry '%s'\n", geom);
            XCloseDisplay(dpy);
            return 1;
        }
    }

    XImage *img = XGetImage(dpy, root, x, y, (unsigned)w, (unsigned)h,
                            AllPlanes, ZPixmap);
    if (!img) {
        fprintf(stderr, "oriel-shot: XGetImage failed\n");
        XCloseDisplay(dpy);
        return 1;
    }

    FILE *out = stdout;
    if (outfile && strcmp(outfile, "-") != 0) {
        out = fopen(outfile, "wb");
        if (!out) {
            perror("oriel-shot: open");
            XDestroyImage(img);
            XCloseDisplay(dpy);
            return 1;
        }
    }

    /* P6 header, then BGR(X) -> RGB rows. */
    fprintf(out, "P6\n%d %d\n255\n", img->width, img->height);
    unsigned long red_mask = img->red_mask;
    unsigned long green_mask = img->green_mask;
    unsigned long blue_mask = img->blue_mask;
    unsigned long red_shift = 0, green_shift = 0, blue_shift = 0;
    while (!(red_mask & 1))   { red_mask >>= 1;   red_shift++; }
    while (!(green_mask & 1)) { green_mask >>= 1; green_shift++; }
    while (!(blue_mask & 1))  { blue_mask >>= 1;  blue_shift++; }

    /* ZPixmap pixels are 32-bit units; index as uint32_t (an unsigned
     * long is 8 bytes here and would read past the row). */
    unsigned char *row = oriel_xmalloc((size_t)img->width * 3);
    if (img->bitmap_unit != 32) {
        fprintf(stderr, "oriel-shot: unexpected bitmap unit %d\n",
                img->bitmap_unit);
    }
    for (int ry = 0; ry < img->height; ry++) {
        uint32_t *line = (uint32_t *)(img->data + (size_t)ry * img->bytes_per_line);
        for (int rx = 0; rx < img->width; rx++) {
            uint32_t px = line[rx];
            row[rx * 3 + 0] = (unsigned char)((px & img->red_mask) >> red_shift);
            row[rx * 3 + 1] = (unsigned char)((px & img->green_mask) >> green_shift);
            row[rx * 3 + 2] = (unsigned char)((px & img->blue_mask) >> blue_shift);
        }
        if (fwrite(row, 3, (size_t)img->width, out) != (size_t)img->width) {
            fprintf(stderr, "oriel-shot: short write\n");
            break;
        }
    }
    free(row);

    if (out != stdout)
        fclose(out);
    XDestroyImage(img);
    XCloseDisplay(dpy);
    oriel_fini();
    return 0;
}
