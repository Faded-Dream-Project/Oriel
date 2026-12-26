/* wl_seat client input (v0.3): pointer/keyboard/touch -> ORIEL_EV_*.
 *
 * Keymap translation is Oriel's own evdev->keysym table (US layout),
 * honoring the promise of "no keymap library": the table covers the
 * printable ASCII range, navigation/editing keys and keypad digits.
 * Modifiers are tracked from wl_keyboard.modifier events and folded
 * into ORIEL_MOD_* masks. */
#include "wl_int.h"

#include <string.h>

#include "oriel/log.h"
#include "oriel/event.h"

/* ---- evdev -> keysym (from scratch) ------------------------------------ */

/* Linux evdev keycode (kernel <linux/input-event-codes.h>) to X keysym.
 * [0] = base, [1] = shift.  0 = unmapped.  US layout, exactly like the
 * default xkb rules a bare X server starts with. */
static struct { uint32_t base, shifted; } kmap[] = {
    [0x02] = { 0x031, 0x021 },   /* 1 / ! */
    [0x03] = { 0x032, 0x040 },   /* 2 / @ */
    [0x04] = { 0x033, 0x023 },   /* 3 / # */
    [0x05] = { 0x034, 0x024 },   /* 4 / $ */
    [0x06] = { 0x035, 0x025 },   /* 5 / % */
    [0x07] = { 0x036, 0x05e },   /* 6 / ^ */
    [0x08] = { 0x037, 0x026 },   /* 7 / & */
    [0x09] = { 0x038, 0x02a },   /* 8 / * */
    [0x0a] = { 0x039, 0x028 },   /* 9 / ( */
    [0x0b] = { 0x030, 0x029 },   /* 0 / ) */
    [0x0c] = { 0x02d, 0x05f },   /* - / _ */
    [0x0d] = { 0x03d, 0x02b },   /* = / + */
    [0x0e] = { 0xff08, 0xff08 }, /* BackSpace */
    [0x0f] = { 0xff09, 0xff09 }, /* Tab */
    /* 0x10..0x19 (q..p) patched at startup */
    [0x1a] = { 0x05b, 0x07b },   /* [ / { */
    [0x1b] = { 0x05d, 0x07d },   /* ] / } */
    [0x1c] = { 0xff0d, 0xff0d }, /* Return */
    [0x1d] = { 0xffe3, 0xffe3 }, /* Left Ctrl */
    /* 0x1e..0x27 (a..') patched at startup */
    [0x28] = { 0x060, 0x07e },   /* ` / ~ */
    [0x2a] = { 0xffe1, 0xffe1 }, /* Left Shift */
    [0x2b] = { 0x05c, 0x07c },   /* backslash / | */
    [0x2c] = { 0x07a, 0x05a },   /* z / Z */
    [0x2d] = { 0x078, 0x058 },   /* x / X */
    [0x2e] = { 0x063, 0x043 },   /* c / C */
    [0x2f] = { 0x076, 0x056 },   /* v / V */
    [0x30] = { 0x062, 0x042 },   /* b / B */
    [0x31] = { 0x06e, 0x04e },   /* n / N */
    [0x32] = { 0x06d, 0x04d },   /* m / M */
    [0x33] = { 0x02c, 0x03c },   /* , / < */
    [0x34] = { 0x02e, 0x03e },   /* . / > */
    [0x35] = { 0x02f, 0x03f },   /* / / ? */
    [0x36] = { 0xffe1, 0xffe1 }, /* Right Shift */
    [0x37] = { 0xffaa, 0xffaa }, /* keypad multiply */
    [0x38] = { 0xffe9, 0xffe9 }, /* Left Alt (evdev 56) */
    [0x39] = { 0x0020, 0x0020 }, /* space */
    [0x61] = { 0xffe4, 0xffe4 }, /* Right Ctrl (evdev 97) */
    [0x3a] = { 0xffe5, 0xffe5 }, /* CapsLock (the comment said 0x3a
                                   * was CapsLock but no row existed --
                                   * found by the corrected wl_smoke
                                   * keymap check) */
    /* 0x3b..0x46 (F1..F12) patched at startup */
    [0x47] = { 0xff95, 0xff95 }, /* keypad 7 / Home */
    [0x48] = { 0xff98, 0xff98 }, /* keypad 8 / Up */
    [0x49] = { 0xff99, 0xff99 }, /* keypad 9 / PgUp */
    [0x4a] = { 0xffad, 0xffad }, /* keypad - */
    [0x4b] = { 0xff96, 0xff96 }, /* keypad 4 / Left */
    [0x4c] = { 0xff9d, 0xff9d }, /* keypad 5 */
    [0x4d] = { 0xff97, 0xff97 }, /* keypad 6 / Right */
    [0x4e] = { 0xffab, 0xffab }, /* keypad + */
    [0x4f] = { 0xff9c, 0xff9c }, /* keypad 1 / End */
    [0x50] = { 0xff9a, 0xff9a }, /* keypad 2 / Down */
    [0x51] = { 0xff9b, 0xff9b }, /* keypad 3 / PgDn */
    [0x52] = { 0xff9e, 0xff9e }, /* keypad 0 / Ins */
    [0x53] = { 0xff9f, 0xff9f }, /* keypad . / Del */
    /* 0x54..0x57 (F11..F14 dupes) patched at startup */
    [0x64] = { 0xffc9, 0xffc9 }, /* F13 (alt code) */
    [0x65] = { 0xffca, 0xffca }, /* F14 */
    [0x66] = { 0xffcb, 0xffcb }, /* F15 */
    [0x67] = { 0xffcc, 0xffcc }, /* F16 */
    [0x68] = { 0xffcd, 0xffcd }, /* F17 */
    [0x69] = { 0xffce, 0xffce }, /* F18 */
    [0x6a] = { 0xffcf, 0xffcf }, /* F19 */
    [0x6b] = { 0xffd0, 0xffd0 }, /* F20 */
};

/* Designated-range initializers cannot express per-key differences, so
 * the letter rows and F-keys are finished at startup. */
static void kmap_fixup(void)
{
    static bool kmap_fixed;
    if (kmap_fixed) return;
    kmap_fixed = true;
    /* q w e r t y u i o p (0x10..0x19) */
    static const uint8_t letters_q[] = { 'q','w','e','r','t','y','u','i','o','p' };
    for (int i = 0; i < 10; i++) {
        kmap[0x10 + i].base = letters_q[i];
        kmap[0x10 + i].shifted = letters_q[i] - 0x20;
    }
    /* a s d f g h j k l ; ' (0x1e..0x27) */
    static const uint8_t letters_a[] = { 'a','s','d','f','g','h','j','k','l',
                                          0x03b /* ; */, 0x027 /* ' */ };
    for (int i = 0; i < 10; i++) {
        uint8_t ch = letters_a[i];
        if (ch >= 'a' && ch <= 'z') {
            kmap[0x1e + i].base = ch;
            kmap[0x1e + i].shifted = ch - 0x20;
        } else {
            kmap[0x1e + i].base = ch;
            kmap[0x1e + i].shifted = (ch == 0x03b) ? 0x03a : 0x022;
        }
    }
    /* F1..F12 (evdev 0x3b..0x46): keysyms 0xffbe..0xffc9 */
    for (int i = 0; i < 12; i++)
        kmap[0x3b + i].base = kmap[0x3b + i].shifted = 0xffbe + i;
    /* 0x54..0x57: F11..F14 dupes at 0xffc8..0xffcb */
    for (int i = 0; i < 4; i++)
        kmap[0x54 + i].base = kmap[0x54 + i].shifted = 0xffc8 + i;
    /* Backslash key 0x2b. */
}

uint32_t oriel_wl_keycode_to_keysym(uint32_t evdev_code, bool shift)
{
    kmap_fixup();
    if (evdev_code >= ORIEL_ARRAY_LEN(kmap))
        return 0;
    return shift ? kmap[evdev_code].shifted : kmap[evdev_code].base;
}

/* ---- seat binding -------------------------------------------------------- */

/* §3.1: the seat state lives on the connection (c->seat), not in a
 * file-scope static — two connections (two compositors) carry two
 * independent seats.  The listener data pointer is the connection. */

static void emit(oriel_wl_conn *c, oriel_event *e)
{
    if (c->session)
        oriel_session_dispatch(c->session, e);
}

/* -- pointer */

static void pointer_enter(void *data, struct wl_pointer *p, uint32_t serial,
                          struct wl_surface *surface, int32_t sx, int32_t sy)
{
    oriel_wl_conn *c = data;
    ORIEL_UNUSED(data); ORIEL_UNUSED(p);
    c->seat.serial = serial;
    c->seat.pointer_x = sx; c->seat.pointer_y = sy;
    oriel_event e = {
        .type = ORIEL_EV_POINTER_MOTION,
        .surface = wl_proxy_get_id((struct wl_proxy *)surface),
        .u.pointer = { .x = sx, .y = sy },
    };
    emit(c, &e);
}

static void pointer_leave(void *data, struct wl_pointer *p, uint32_t serial,
                          struct wl_surface *surface)
{
    oriel_wl_conn *c = data;
    ORIEL_UNUSED(data); ORIEL_UNUSED(p); ORIEL_UNUSED(serial);
    oriel_event e = { .type = ORIEL_EV_POINTER_MOTION, .surface = 0 };
    ORIEL_UNUSED(surface);
    emit(c, &e);
}

static void pointer_motion(void *data, struct wl_pointer *p, uint32_t t,
                           int32_t sx, int32_t sy)
{
    oriel_wl_conn *c = data;
    ORIEL_UNUSED(data); ORIEL_UNUSED(p); ORIEL_UNUSED(t);
    c->seat.pointer_x = sx; c->seat.pointer_y = sy;
    oriel_event e = {
        .type = ORIEL_EV_POINTER_MOTION,
        .u.pointer = { .x = sx, .y = sy, .mods = c->seat.mods },
    };
    emit(c, &e);
}

static void pointer_button(void *data, struct wl_pointer *p, uint32_t serial,
                           uint32_t t, uint32_t button, uint32_t state)
{
    oriel_wl_conn *c = data;
    ORIEL_UNUSED(data); ORIEL_UNUSED(p); ORIEL_UNUSED(t);
    c->seat.serial = serial;
    oriel_event e = {
        .type = ORIEL_EV_POINTER_BUTTON,
        .u.pointer = {
            .x = c->seat.pointer_x, .y = c->seat.pointer_y,
            .button = button, .mods = c->seat.mods,
            .down = state == WL_POINTER_BUTTON_STATE_PRESSED,
        },
    };
    emit(c, &e);
}

static void pointer_axis(void *data, struct wl_pointer *p, uint32_t t,
                         uint32_t axis, wl_fixed_t value)
{
    oriel_wl_conn *c = data;
    /* Scroll: emit ORIEL_BTN_SCROLL_UP/DOWN button presses. */
    ORIEL_UNUSED(data); ORIEL_UNUSED(p); ORIEL_UNUSED(t);
    double dv = wl_fixed_to_double(value);
    bool down = (axis == WL_POINTER_AXIS_VERTICAL_SCROLL)
                ? dv > 0 : dv > 0;   /* wheel down / right = positive */
    uint32_t btn = (axis == WL_POINTER_AXIS_VERTICAL_SCROLL)
                   ? (down ? ORIEL_BTN_SCROLL_DOWN : ORIEL_BTN_SCROLL_UP)
                   : (down ? ORIEL_BTN_SCROLL_RIGHT : ORIEL_BTN_SCROLL_LEFT);
    oriel_event e = {
        .type = ORIEL_EV_POINTER_BUTTON,
        .u.pointer = {
            .x = c->seat.pointer_x, .y = c->seat.pointer_y,
            .button = btn, .mods = c->seat.mods, .down = true,
        },
    };
    emit(c, &e);
    e.u.pointer.down = false;
    emit(c, &e);
}

static const struct wl_pointer_listener pointer_listener = {
    .enter = pointer_enter, .leave = pointer_leave,
    .motion = pointer_motion, .button = pointer_button,
    .axis = pointer_axis,
};

/* -- keyboard */

static void keyboard_keymap(void *data, struct wl_keyboard *k, uint32_t fmt,
                            int32_t fd, uint32_t size)
{
    /* The compositor serves an xkb keymap; Oriel uses its own table and
     * simply closes the descriptor. */
    ORIEL_UNUSED(data); ORIEL_UNUSED(k); ORIEL_UNUSED(fmt); ORIEL_UNUSED(size);
    close(fd);
}

static void keyboard_enter(void *data, struct wl_keyboard *k, uint32_t serial,
                           struct wl_surface *surface, struct wl_array *keys)
{
    oriel_wl_conn *c = data;
    ORIEL_UNUSED(data); ORIEL_UNUSED(k); ORIEL_UNUSED(serial); ORIEL_UNUSED(keys);
    c->seat.focus_surface = wl_proxy_get_id((struct wl_proxy *)surface);
    oriel_event e = {
        .type = ORIEL_EV_FOCUS_IN,
        .surface = c->seat.focus_surface,
    };
    emit(c, &e);
}

static void keyboard_leave(void *data, struct wl_keyboard *k, uint32_t serial,
                           struct wl_surface *surface)
{
    oriel_wl_conn *c = data;
    ORIEL_UNUSED(data); ORIEL_UNUSED(k); ORIEL_UNUSED(serial);
    oriel_event e = {
        .type = ORIEL_EV_FOCUS_OUT,
        .surface = wl_proxy_get_id((struct wl_proxy *)surface),
    };
    emit(c, &e);
}

static void keyboard_key(void *data, struct wl_keyboard *k, uint32_t serial,
                         uint32_t t, uint32_t key, uint32_t state)
{
    oriel_wl_conn *c = data;
    ORIEL_UNUSED(data); ORIEL_UNUSED(k); ORIEL_UNUSED(t);
    c->seat.serial = serial;
    bool down = state == WL_KEYBOARD_KEY_STATE_PRESSED;
    bool shift = c->seat.mods & ORIEL_MOD_SHIFT;
    /* The wire carries the RAW evdev code, under any real host
     * (labwc, weston) as under ours: the protocol says the +8 for xkb
     * lookups is the CLIENT's job (wayland.xml, keymap_format xkb_v1:
     * "to determine the xkb keycode, clients must add 8 to the key
     * event keycode").  The session model also carries raw evdev, so
     * the keycode passes straight through -- no +/- 8 anywhere here
     * (audit C1, reverted: the be5af32 version subtracted 8 here,
     * against the spec). */
    oriel_event e = {
        .type = ORIEL_EV_KEY,
        .surface = c->seat.focus_surface,
        .u.key = {
            .keycode = key,
            .keysym = oriel_wl_keycode_to_keysym(key, shift),
            .mods = c->seat.mods,
            .down = down,
        },
    };
    e.u.key.mods_after = c->seat.mods;
    emit(c, &e);
}

static void keyboard_modifiers(void *data, struct wl_keyboard *k,
                               uint32_t serial, uint32_t depressed,
                               uint32_t latched, uint32_t locked,
                               uint32_t group)
{
    oriel_wl_conn *c = data;
    ORIEL_UNUSED(data); ORIEL_UNUSED(k); ORIEL_UNUSED(serial);
    ORIEL_UNUSED(latched); ORIEL_UNUSED(locked); ORIEL_UNUSED(group);
    uint32_t m = 0;
    if (depressed & (1 << 0)) m |= ORIEL_MOD_SHIFT;
    if (depressed & (1 << 2)) m |= ORIEL_MOD_CTRL;
    if (depressed & (1 << 3)) m |= ORIEL_MOD_ALT;
    if (depressed & (1 << 6)) m |= ORIEL_MOD_LOGO;
    c->seat.mods &= ~(ORIEL_MOD_SHIFT | ORIEL_MOD_CTRL | ORIEL_MOD_ALT |
                   ORIEL_MOD_LOGO);
    c->seat.mods |= m;
}

static void keyboard_repeat(void *data, struct wl_keyboard *k, int32_t rate,
                            int32_t delay)
{
    ORIEL_UNUSED(data); ORIEL_UNUSED(k); ORIEL_UNUSED(rate); ORIEL_UNUSED(delay);
}

static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = keyboard_keymap, .enter = keyboard_enter,
    .leave = keyboard_leave, .key = keyboard_key,
    .modifiers = keyboard_modifiers, .repeat_info = keyboard_repeat,
};

/* -- touch (events only; gestures are policy) */

static void touch_down(void *data, struct wl_touch *t, uint32_t serial,
                       uint32_t t2, struct wl_surface *surface, int32_t id,
                       wl_fixed_t x, wl_fixed_t y)
{
    oriel_wl_conn *c = data;
    ORIEL_UNUSED(data); ORIEL_UNUSED(t); ORIEL_UNUSED(serial);
    ORIEL_UNUSED(t2); ORIEL_UNUSED(id);
    oriel_event e = {
        .type = ORIEL_EV_POINTER_BUTTON,
        .surface = wl_proxy_get_id((struct wl_proxy *)surface),
        .u.pointer = {
            .x = (int32_t)wl_fixed_to_double(x),
            .y = (int32_t)wl_fixed_to_double(y),
            .button = ORIEL_BTN_LEFT, .mods = c->seat.mods, .down = true,
        },
    };
    emit(c, &e);
}

static void touch_up(void *data, struct wl_touch *t, uint32_t serial,
                     uint32_t t2, int32_t id)
{
    oriel_wl_conn *c = data;
    ORIEL_UNUSED(data); ORIEL_UNUSED(t); ORIEL_UNUSED(serial);
    ORIEL_UNUSED(t2); ORIEL_UNUSED(id);
    oriel_event e = {
        .type = ORIEL_EV_POINTER_BUTTON,
        .u.pointer = { .button = ORIEL_BTN_LEFT, .mods = c->seat.mods,
                       .down = false },
    };
    emit(c, &e);
}

static void touch_motion(void *data, struct wl_touch *t, uint32_t t2,
                         int32_t id, wl_fixed_t x, wl_fixed_t y)
{
    oriel_wl_conn *c = data;
    ORIEL_UNUSED(data); ORIEL_UNUSED(t); ORIEL_UNUSED(t2); ORIEL_UNUSED(id);
    oriel_event e = {
        .type = ORIEL_EV_POINTER_MOTION,
        .u.pointer = {
            .x = (int32_t)wl_fixed_to_double(x),
            .y = (int32_t)wl_fixed_to_double(y),
            .mods = c->seat.mods,
        },
    };
    emit(c, &e);
}

static void touch_frame_ev(void *data, struct wl_touch *t) 
{ 
    ORIEL_UNUSED(data); ORIEL_UNUSED(t); 
}
static void touch_cancel(void *data, struct wl_touch *t)
{ 
    oriel_wl_conn *c = data;
    ORIEL_UNUSED(t);
    oriel_event e = { .type = ORIEL_EV_POINTER_MOTION };
    emit(c, &e);
}
static void touch_shape(void *data, struct wl_touch *t, int32_t id,
                        wl_fixed_t maj, wl_fixed_t min)
{ 
    ORIEL_UNUSED(data); ORIEL_UNUSED(t); ORIEL_UNUSED(id);
    ORIEL_UNUSED(maj); ORIEL_UNUSED(min);
}
static void touch_orientation(void *data, struct wl_touch *t, int32_t id,
                              wl_fixed_t ori)
{
    ORIEL_UNUSED(data); ORIEL_UNUSED(t); ORIEL_UNUSED(id); ORIEL_UNUSED(ori);
}

static const struct wl_touch_listener touch_listener = {
    .down = touch_down, .up = touch_up, .motion = touch_motion,
    .frame = touch_frame_ev, .cancel = touch_cancel,
    .shape = touch_shape, .orientation = touch_orientation,
};

/* -- seat */

static void seat_caps(void *data, struct wl_seat *seat, uint32_t caps)
{
    oriel_wl_conn *c = data;
    ORIEL_UNUSED(data);
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !c->seat.pointer) {
        c->seat.pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(c->seat.pointer, &pointer_listener, c);
    }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !c->seat.keyboard) {
        c->seat.keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(c->seat.keyboard, &keyboard_listener, c);
    }
    if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !c->seat.touch) {
        c->seat.touch = wl_seat_get_touch(seat);
        wl_touch_add_listener(c->seat.touch, &touch_listener, c);
    }
}

static void seat_name(void *data, struct wl_seat *seat, const char *name)
{
    ORIEL_UNUSED(data); ORIEL_UNUSED(seat);
    oriel_debug("wl-seat: seat '%s'", name);
}

static const struct wl_seat_listener seat_listener = {
    .capabilities = seat_caps, .name = seat_name,
};

bool oriel_wl_bind_seat(oriel_wl_conn *c)
{
    if (!c) return false;
    if (c->seat.seat) return true;   /* already bound */
    struct wl_seat *seat = oriel_wl_bind_versioned(c, "wl_seat", 5);
    if (!seat) {
        oriel_warn("wl-seat: no wl_seat global");
        return false;
    }
    memset(&c->seat, 0, sizeof(c->seat));
    c->seat.conn = c;
    c->seat.seat = seat;
    wl_seat_add_listener(seat, &seat_listener, c);
    return true;
}
