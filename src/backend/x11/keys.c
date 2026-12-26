/* Keymap helpers: keysym <-> string, XKB indicator state.
 *
 * Key names in config files ("Mod4+Return", "q") map to keysyms; that
 * needs no keymap library — XStringToKeysym / XKeysymToString are core
 * Xlib, ABI-stable for decades.  XkbGetIndicatorState is also core
 * Xlib (in libX11 itself), giving caps/num lock state for indicators.
 */
#include "x11_int.h"
#include <X11/XKBlib.h>

#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "oriel/util.h"

/* Keysym -> printable name for config files and UIs.
 * Returns "?" for unknown symbols.  Buffer must hold 32 bytes. */
const char *oriel_x11_keysym_to_string(uint32_t keysym, char *buf, size_t len)
{
    if (!buf || len == 0) return "?";
    if (keysym == 0) {
        snprintf(buf, len, "?");
        return buf;
    }
    /* Latin-1 printable range: the character itself. */
    if (keysym >= 0x20 && keysym <= 0x7e) {
        snprintf(buf, len, "%c", (int)keysym);
        return buf;
    }
    const char *name = XKeysymToString((KeySym)keysym);
    if (name && *name)
        snprintf(buf, len, "%s", name);
    else
        /* No X name (control codes, unnamed ranges): the 0xNN hex
         * form, which oriel_x11_string_to_keysym() parses back -- the
         * round trip closes for EVERY keysym (found by the x11 fuzz
         * target, seed 102: "0xf..." parsed to 0xf, printed as "?"
         * and never parsed back). */
        snprintf(buf, len, "0x%x", keysym);
    return buf;
}

/* Config-file key name -> keysym.  Handles single characters ("q"),
 * symbolic names ("Return", "space") and "0x..." hex keysyms. */
uint32_t oriel_x11_string_to_keysym(const char *name)
{
    if (!name || !*name) return 0;
    /* Single printable character: its own keysym (XK_* == Latin-1 there). */
    if (name[1] == '\0' && name[0] >= 0x20 && name[0] <= 0x7e)
        return (uint32_t)(unsigned char)name[0];
    if (strncmp(name, "0x", 2) == 0)
        return (uint32_t)strtoul(name, NULL, 16);
    KeySym ks = XStringToKeysym(name);
    return (uint32_t)ks;
}

/* XKB indicator state: bit 0 = caps lock, bit 1 = num lock (core Xlib
 * XkbGetIndicatorState — no libxkbcommon needed).  Returns 0 (or the
 * state when XKB is present; always present in modern servers). */
uint32_t oriel_x11_indicator_state(oriel_x11 *x)
{
    if (!x || !x->dpy) return 0;
    unsigned int state = 0;
    if (XkbGetIndicatorState(x->dpy, XkbUseCoreKbd, &state) != Success)
        return 0;
    return (uint32_t)state;
}
