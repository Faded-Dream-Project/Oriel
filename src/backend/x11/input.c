/* X11 input translation — modifiers, buttons, keycodes. */
#include "x11_int.h"

#include <string.h>

#include "oriel/util.h"

#include "oriel/log.h"

/* XKeycodeToKeysym (core Xlib, ABI-stable) is flagged deprecated in favor
 * of XKB; using XKB keymaps would add a libxkbcommon dependency, which
 * Oriel refuses.  Silence the note for this translation unit. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"

/* X modifier masks -> ORIEL_MOD_*. */
uint32_t oriel_x11_xstate_to_mods(oriel_x11 *x, unsigned int state)
{
    uint32_t mods = 0;
    if (state & ShiftMask)   mods |= ORIEL_MOD_SHIFT;
    if (state & ControlMask) mods |= ORIEL_MOD_CTRL;
    if (state & Mod1Mask)    mods |= ORIEL_MOD_ALT;
    if (state & Mod4Mask)    mods |= ORIEL_MOD_LOGO;
    if (state & Mod2Mask)    mods |= ORIEL_MOD_MOD2;
    if (state & Mod3Mask)    mods |= ORIEL_MOD_MOD3;
    if (state & Mod5Mask)    mods |= ORIEL_MOD_MOD5;
    /* LockMask (caps lock) is intentionally not a WM modifier. */
    ORIEL_UNUSED(x);
    return mods;
}

KeySym oriel_x11_keycode_to_keysym(oriel_x11 *x, KeyCode code, unsigned int state)
{
    /* Column 0 (no modifiers) and column 1 (shift); the keysym space above
     * 0x10000 is layout-specific but this covers ASCII keyboard use. */
    KeySym ks = XKeycodeToKeysym(x->dpy, code, (state & ShiftMask) ? 1 : 0);
    if (state & LockMask) {
        /* Caps lock: prefer the capital form for letters. */
        KeySym alt = XKeycodeToKeysym(x->dpy, code, 0);
        if (alt >= 'a' && alt <= 'z')
            ks = XKeycodeToKeysym(x->dpy, code, 1);
    }
    return ks;
}

/* Which X button number is which (X button 1..9 mapped to ORIEL_BTN_*). */
static uint32_t xbutton_to_oriel(unsigned int button)
{
    switch (button) {
    case 1: return ORIEL_BTN_LEFT;
    case 2: return ORIEL_BTN_MIDDLE;
    case 3: return ORIEL_BTN_RIGHT;
    case 4: return ORIEL_BTN_SCROLL_UP;
    case 5: return ORIEL_BTN_SCROLL_DOWN;
    case 6: return ORIEL_BTN_SCROLL_LEFT;
    case 7: return ORIEL_BTN_SCROLL_RIGHT;
    case 8: return ORIEL_BTN_EXTRA;
    case 9: return ORIEL_BTN_SIDE;
    default: return ORIEL_BTN_LEFT + button;
    }
}

uint32_t oriel_x11_xbutton_to_oriel_public(unsigned int button)
{
    return xbutton_to_oriel(button);
}

void oriel_x11_grab_buttons(oriel_x11 *x, Window w)
{
    /* Grab button 1..3 with the common modifier combos so the WM can act
     * on clicks in client areas too (click-to-focus style).  Grabs are
     * async so the client still receives its events. */
    if (!x) return;
    static const unsigned int modifiers[] = { 0, LockMask, Mod2Mask, Mod2Mask | LockMask };
    for (int b = 1; b <= 3; b++) {
        for (size_t i = 0; i < sizeof(modifiers) / sizeof(modifiers[0]); i++) {
            XGrabButton(x->dpy, b, modifiers[i], w, False,
                        ButtonPressMask | ButtonReleaseMask,
                        GrabModeAsync, GrabModeAsync, None, None);
        }
    }
}

/* XKeycodeToKeysym is marked deprecated in favor of XKB, but XKB keymap
 * handling needs libxkbcommon; Oriel keeps its zero-dependency promise,
 * so we use the (always-present, ABI-stable) core call and silence the
 * deprecation note around this whole file. */
/* Event translation used by x11.c's dispatch. */
void oriel_x11_dispatch_key(oriel_x11 *x, XKeyEvent *ev)
{
    if (!x->session) return;
    KeySym ks = oriel_x11_keycode_to_keysym(x, ev->keycode, ev->state);
    oriel_event e = {
        .type = ORIEL_EV_KEY,
        .surface = 0,
        .u.key = {
            .keycode = ev->keycode,
            .keysym = (uint32_t)ks,
            .mods = oriel_x11_xstate_to_mods(x, ev->state),
            .down = ev->type == KeyPress,
        },
    };
    oriel_session_dispatch(x->session, &e);
}

void oriel_x11_dispatch_button(oriel_x11 *x, XButtonEvent *ev)
{
    if (!x->session) return;
    oriel_event e = {
        .type = ORIEL_EV_POINTER_BUTTON,
        .surface = (oriel_surface_id)ev->window,
        .u.pointer = {
            .x = ev->x_root,
            .y = ev->y_root,
            .button = xbutton_to_oriel(ev->button),
            .mods = oriel_x11_xstate_to_mods(x, ev->state),
            .down = ev->type == ButtonPress,
        },
    };
    oriel_session_dispatch(x->session, &e);
}

void oriel_x11_dispatch_motion(oriel_x11 *x, XMotionEvent *ev)
{
    if (!x->session) return;
    oriel_event e = {
        .type = ORIEL_EV_POINTER_MOTION,
        .surface = (oriel_surface_id)ev->window,
        .u.pointer = {
            .x = ev->x_root,
            .y = ev->y_root,
            .mods = oriel_x11_xstate_to_mods(x, ev->state),
        },
    };
    oriel_session_dispatch(x->session, &e);
}
#pragma GCC diagnostic pop
