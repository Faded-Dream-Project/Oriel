/* Embedded bitmap font — the v0.5 "no Xft on Wayland" answer.
 *
 * A 5x7 ASCII table (public domain, the classic glcdfont) is compiled
 * into the library, so bars, panels and decorations can draw text on
 * any backend — headless pixbufs, wl_shm surfaces, X pixmaps — with
 * zero font-config, zero fontconfig, zero Xft.  Scaling is integer
 * nearest-neighbor (pixel-perfect, the right look for a bitmap font).
 *
 * Encoding: one byte per column, bit r = row r, LSB = top row (the
 * classic Adafruit/GFX layout, see src/render/font5x7.h).
 */
#include "oriel/render.h"

#include <string.h>

#include "font5x7.h"

/* Horizontal advance of a string in pixels (glyph + gap per char). */
int oriel_text_width(const char *s)
{
    if (!s)
        return 0;
    return (int)strlen(s) * ORIEL_FONT5X7_ADV;
}

/* Glyph height in pixels (constant for a fixed font). */
int oriel_text_height(void)
{
    return ORIEL_FONT5X7_ROWS;
}

/* Draw 's' at (x, y) with the top-left of the first glyph at that
 * point.  Characters outside the table render as blank cells (the
 * table itself covers all 256 byte values; non-ASCII UTF-8 bytes just
 * show their (usually empty) glyph).  Returns the new x cursor. */
int oriel_draw_text(oriel_pixel_buffer *b, oriel_color c, int x, int y,
                    const char *s)
{
    return oriel_draw_text_scaled(b, c, x, y, s, 1);
}

/* Integer-scaled variant: each font pixel becomes a scale x scale
 * block.  scale <= 0 draws nothing (defensive, not an error). */
int oriel_draw_text_scaled(oriel_pixel_buffer *b, oriel_color c, int x,
                           int y, const char *s, int scale)
{
    if (!b || !s || scale <= 0)
        return x;
    for (const char *q = s; *q; q++) {
        const uint8_t *glyph = oriel_font5x7[(unsigned char)*q];
        for (int col = 0; col < ORIEL_FONT5X7_COLS; col++) {
            uint8_t bits = glyph[col];
            if (!bits)
                continue;
            for (int row = 0; row < ORIEL_FONT5X7_ROWS; row++)
                if (bits & (1u << row))
                    oriel_fill_rect(b, c,
                                    x + col * scale,
                                    y + row * scale,
                                    scale, scale);
        }
        x += ORIEL_FONT5X7_ADV * scale;
    }
    return x;
}

/* Width of a scaled string. */
int oriel_text_width_scaled(const char *s, int scale)
{
    if (scale <= 0)
        return 0;
    return oriel_text_width(s) * scale;
}
