/* Oriel Wayland compositor — seat + input (v0.4).
 *
 * One wl_seat with pointer/keyboard/touch capabilities.  Input events
 * arrive from the oriel_comp_* feed functions (libinput/evdev backends
 * and the nested host feed them); this module routes them to the
 * focused client through that client's wl_pointer/wl_keyboard/wl_touch
 * resources, and ALSO into the session as ORIEL_EV_* so WM policy sees
 * keys before clients do.
 *
 * Keymap serving: the built-in US keymap string (xkb "keymap" text
 * format, compiled by the client's xkbcommon against its system xkb
 * data) is served over a memfd; a cfg.keymap_path replaces it.  Oriel
 * keeps its own from-scratch evdev->keysym table for the session-side
 * translation (same one the client toolkit uses).
 */
#define _GNU_SOURCE   /* memfd_create (glibc) before the headers */
#include "server_int.h"
#include "pointer_constraints_protocol_srv.h"
#include "relative_pointer_protocol_srv.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "oriel/log.h"
#include "oriel/util.h"
#include "oriel/event.h"

/* Built-in fallback keymap: US layout, the canonical minimal complete
 * keymap string (xkbcommon resolves the includes against the client
 * system's /usr/share/X11/xkb). */
static const char *builtin_keymap =
    "xkb_keymap {\n"
    "xkb_keycodes { include \"evdev+aliases(qwerty)\" };\n"
    "xkb_types { include \"complete\" };\n"
    "xkb_compat { include \"complete\" };\n"
    "xkb_symbols { include \"pc+us+inet(evdev)\" };\n"
    "};\n";

static uint32_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

/* ---- input resource tracking -------------------------------------------------- */

/* Every wl_pointer/wl_keyboard/wl_touch resource clients create; sending
 * picks the resources owned by the target client.  Multiple binds per
 * client are legal, so this is a list, not a slot. */
enum { INPUT_RES_POINTER = 1, INPUT_RES_KEYBOARD, INPUT_RES_TOUCH };

static void input_res_destroy(struct wl_resource *res)
{
    comp_input_res *ir = wl_resource_get_user_data(res);
    if (!ir) return;
    wl_list_remove(&ir->link);
    free(ir);
    wl_resource_set_user_data(res, NULL);
}

static struct wl_resource *input_res_create(oriel_comp *c,
                                            struct wl_client *client,
                                            const struct wl_interface *iface,
                                            uint32_t version, uint32_t id,
                                            const void *handlers, int type)
{
    struct wl_resource *res =
        wl_resource_create(client, iface, version, id);
    if (!res) { wl_client_post_no_memory(client); return NULL; }
    comp_input_res *ir = oriel_xcalloc(1, sizeof(*ir));
    ir->res = res;
    ir->client = client;
    ir->type = type;
    wl_list_insert(c->input_res.prev, &ir->link);
    wl_resource_set_implementation(res, handlers, ir, input_res_destroy);
    return res;
}

static comp_input_res *first_input_res(oriel_comp *c, struct wl_client *wl,
                                       int type)
{
    comp_input_res *ir;
    wl_list_for_each(ir, &c->input_res, link) {
        if (ir->client == wl && ir->type == type)
            return ir;
    }
    return NULL;
}

/* ---- keymap ------------------------------------------------------------------ */

static void load_keymap(oriel_comp *c)
{
    const char *km_str = builtin_keymap;
    size_t len = strlen(km_str);

    if (c->cfg.keymap_path && *c->cfg.keymap_path) {
        FILE *f = fopen(c->cfg.keymap_path, "rb");
        if (f) {
            fseek(f, 0, SEEK_END);
            long flen = ftell(f);
            fseek(f, 0, SEEK_SET);
            if (flen > 0 && (size_t)flen < sizeof(c->keymap_str)) {
                size_t rd = fread(c->keymap_str, 1, (size_t)flen, f);
                c->keymap_str[rd] = '\0';
                km_str = c->keymap_str;
                len = rd;
            } else {
                oriel_warn("comp: keymap '%s' too large; built-in used",
                           c->cfg.keymap_path);
            }
            fclose(f);
        } else {
            oriel_warn("comp: cannot open keymap '%s' (%s); built-in used",
                       c->cfg.keymap_path, strerror(errno));
        }
    }

    int fd = memfd_create("oriel-keymap", MFD_CLOEXEC);
    if (fd < 0) {
        oriel_warn("comp: memfd_create failed; keyboard keymap not served");
        return;
    }
    /* memfd defaults to 0777 and the mode is visible through /proc --
    * same 0600 rule as every other shm segment (audit B1). */
    fchmod(fd, 0600);
    if ((size_t)write(fd, km_str, len) != len) {
        close(fd);
        return;
    }
    c->keymap_fd = (uint32_t)fd;
    c->keymap_len = len;
    oriel_info("comp: keymap served (%zu bytes, memfd %d)", len, fd);
}

/* ---- per-input-resource handlers ---------------------------------------------- */

static void kb_release(struct wl_client *client, struct wl_resource *res)
{
    ORIEL_UNUSED(client);
    wl_resource_destroy(res);
}

static const struct wl_keyboard_interface kb_handlers = {
    .release = kb_release,
};

static void ptr_release(struct wl_client *client, struct wl_resource *res)
{
    ORIEL_UNUSED(client);
    wl_resource_destroy(res);
}

static void ptr_set_cursor(struct wl_client *client, struct wl_resource *res,
                           uint32_t serial, struct wl_resource *surface,
                           int32_t hotspot_x, int32_t hotspot_y)
{
    /* The client attached a cursor wl_surface; v0.4 compositors draw
     * their own cursor plane, so the contents are only recorded. */
    ORIEL_UNUSED(client); ORIEL_UNUSED(res); ORIEL_UNUSED(serial);
    ORIEL_UNUSED(surface); ORIEL_UNUSED(hotspot_x); ORIEL_UNUSED(hotspot_y);
}

static const struct wl_pointer_interface ptr_handlers = {
    .release = ptr_release,
    .set_cursor = ptr_set_cursor,
};

static void touch_release(struct wl_client *client, struct wl_resource *res)
{
    ORIEL_UNUSED(client);
    wl_resource_destroy(res);
}

static const struct wl_touch_interface touch_handlers = {
    .release = touch_release,
};

/* ---- wl_seat ----------------------------------------------------------------- */

static void seat_get_pointer(struct wl_client *client,
                             struct wl_resource *res, uint32_t id)
{
    oriel_comp *c = wl_resource_get_user_data(res);
    input_res_create(c, client, &wl_pointer_interface,
                     wl_resource_get_version(res), id,
                     &ptr_handlers, INPUT_RES_POINTER);
}

static void seat_get_keyboard(struct wl_client *client,
                              struct wl_resource *res, uint32_t id)
{
    oriel_comp *c = wl_resource_get_user_data(res);
    struct wl_resource *kb =
        input_res_create(c, client, &wl_keyboard_interface,
                         wl_resource_get_version(res) < 7
                             ? wl_resource_get_version(res) : 7,
                         id, &kb_handlers, INPUT_RES_KEYBOARD);
    if (!kb) return;
    /* The keymap ships with the keyboard resource (fd dup'd per send). */
    if (c->keymap_fd > 0) {
        wl_keyboard_send_keymap(kb, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1,
                                (int32_t)c->keymap_fd, c->keymap_len);
    }
    if (wl_resource_get_version(kb) >= 4)
        wl_keyboard_send_repeat_info(kb, 25, 250);
    /* If a surface already has focus, enter immediately (late binder)
     * -- but only when THIS client owns the focused surface: sending
     * another client's surface would disclose it cross-client and
     * leave the client with an enter it can never leave (audit C3). */
    if (c->seat.kb_focus && c->seat.kb_focus->client->wl == client) {
        struct wl_array keys;
        wl_array_init(&keys);   /* empty array: marshalling rejects NULL */
        wl_keyboard_send_enter(kb, comp_next_serial(c),
                               c->seat.kb_focus->res, &keys);
        wl_array_release(&keys);
        wl_keyboard_send_modifiers(kb, comp_next_serial(c),
                                   c->seat.mods_depressed,
                                   c->seat.mods_latched,
                                   c->seat.mods_locked, c->seat.group);
    }
}

static void seat_get_touch(struct wl_client *client,
                           struct wl_resource *res, uint32_t id)
{
    oriel_comp *c = wl_resource_get_user_data(res);
    input_res_create(c, client, &wl_touch_interface,
                     wl_resource_get_version(res) < 8
                         ? wl_resource_get_version(res) : 8,
                     id, &touch_handlers, INPUT_RES_TOUCH);
}

static void seat_release(struct wl_client *client, struct wl_resource *res)
{
    ORIEL_UNUSED(client);
    wl_resource_destroy(res);
}

static const struct wl_seat_interface seat_handlers = {
    .get_pointer = seat_get_pointer,
    .get_keyboard = seat_get_keyboard,
    .get_touch = seat_get_touch,
    .release = seat_release,
};

static void bind_seat(struct wl_client *client, void *data,
                      uint32_t version, uint32_t name)
{
    oriel_comp *c = data;
    uint32_t v = version < 7 ? version : 7;
    struct wl_resource *res =
        wl_resource_create(client, &wl_seat_interface, v, name);
    if (!res) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &seat_handlers, c, NULL);
    wl_seat_send_capabilities(res, WL_SEAT_CAPABILITY_POINTER |
                                   WL_SEAT_CAPABILITY_KEYBOARD |
                                   WL_SEAT_CAPABILITY_TOUCH);
    if (v >= 2)
        wl_seat_send_name(res, "seat0");
}

/* ---- keyboard focus ------------------------------------------------------------ */

xdg_role *comp_xdg_of(comp_surface *cs)
{
    /* role_data is an xdg_role* ONLY for xdg roles; a LAYER surface
     * carries a layer_role* -- same field, different type. */
    if (!cs || (cs->role != SURFACE_ROLE_XDG_TOPLEVEL &&
                cs->role != SURFACE_ROLE_XDG_POPUP))
        return NULL;
    return cs->role_data;
}

/* The comp_surface whose session surface is 'sf' (NULL if none). */
comp_surface *comp_surface_for_sf(oriel_comp *c, oriel_surface *sf)
{
    if (!c || !sf) return NULL;
    oriel_list_link *p;
    oriel_list_foreach(&c->all_surfaces, p) {
        comp_surface *cs = oriel_list_entry(p, comp_surface, global_link);
        if (cs->role == SURFACE_ROLE_LAYER) {
            layer_role *lr = cs->role_data;
            if (lr && lr->session_sf == sf)
                return cs;
            continue;
        }
        xdg_role *r = comp_xdg_of(cs);
        if (r && r->session_sf == sf)
            return cs;
    }
    return NULL;
}

void comp_seat_set_kb_focus(oriel_comp *c, comp_surface *cs)
{
    if (!c) return;
    if (c->seat.kb_focus == cs) return;
    comp_surface *old = c->seat.kb_focus;
    c->seat.kb_focus = cs;

    if (old) {
        comp_input_res *ir = first_input_res(c, old->client->wl,
                                            INPUT_RES_KEYBOARD);
        if (ir) {
            wl_keyboard_send_leave(ir->res, comp_next_serial(c), old->res);
            xdg_role *r = old->role_data;
            if (r && r->session_sf) {
                oriel_event ev = {
                    .type = ORIEL_EV_FOCUS_OUT,
                    .surface = r->session_sf->id,
                };
                oriel_session_dispatch(c->session, &ev);
            }
        }
    }
    if (cs) {
        comp_input_res *ir = first_input_res(c, cs->client->wl,
                                            INPUT_RES_KEYBOARD);
        if (ir) {
            struct wl_array keys;
            wl_array_init(&keys);
            wl_keyboard_send_enter(ir->res, comp_next_serial(c), cs->res,
                                   &keys);
            wl_array_release(&keys);
            wl_keyboard_send_modifiers(ir->res, comp_next_serial(c),
                                       c->seat.mods_depressed,
                                       c->seat.mods_latched,
                                       c->seat.mods_locked, c->seat.group);
            xdg_role *r = cs->role_data;
            if (r && r->session_sf) {
                oriel_event ev = {
                    .type = ORIEL_EV_FOCUS_IN,
                    .surface = r->session_sf->id,
                };
                oriel_session_dispatch(c->session, &ev);
            }
        }
    }
}

/* ---- relative pointer fan-out ---------------------------------------------------- */

static void rel_ptr_destroy_res(struct wl_resource *res)
{
    comp_rel_ptr *rp = wl_resource_get_user_data(res);
    if (!rp) return;
    wl_list_remove(&rp->link);
    free(rp);
    wl_resource_set_user_data(res, NULL);
}

static void rel_ptr_destroy(struct wl_client *client, struct wl_resource *res)
{
    ORIEL_UNUSED(client);
    wl_resource_destroy(res);
}

static const struct zwp_relative_pointer_v1_interface rel_ptr_handlers = {
    .destroy = rel_ptr_destroy,
};

static void rp_mgr_get_relative(struct wl_client *client,
                                struct wl_resource *res, uint32_t id,
                                struct wl_resource *pointer)
{
    ORIEL_UNUSED(pointer);
    oriel_comp *c = wl_resource_get_user_data(res);
    struct wl_resource *rres =
        wl_resource_create(client, &zwp_relative_pointer_v1_interface, 1, id);
    if (!rres) { wl_client_post_no_memory(client); return; }
    comp_rel_ptr *rp = oriel_xcalloc(1, sizeof(*rp));
    rp->res = rres;
    rp->client = client;
    wl_list_insert(c->relative_pointers.prev, &rp->link);
    wl_resource_set_implementation(rres, &rel_ptr_handlers, rp,
                                   rel_ptr_destroy_res);
}

static void rp_mgr_destroy(struct wl_client *client, struct wl_resource *res)
{
    ORIEL_UNUSED(client);
    wl_resource_destroy(res);
}

static const struct zwp_relative_pointer_manager_v1_interface rp_mgr_handlers = {
    .destroy = rp_mgr_destroy,
    .get_relative_pointer = rp_mgr_get_relative,
};

static void bind_rp_mgr(struct wl_client *client, void *data,
                        uint32_t version, uint32_t name)
{
    struct wl_resource *res =
        wl_resource_create(client,
                           &zwp_relative_pointer_manager_v1_interface,
                           version, name);
    if (!res) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &rp_mgr_handlers, data, NULL);
}

/* ---- pointer constraints ----------------------------------------------------------- */

static void constraint_res_destroy(struct wl_resource *res);

static void lock_destroy(struct wl_client *client, struct wl_resource *res)
{
    ORIEL_UNUSED(client);
    wl_resource_destroy(res);
}

static void lock_set_cursor_hint(struct wl_client *client,
                                 struct wl_resource *res,
                                 wl_fixed_t sx, wl_fixed_t sy)
{
    ORIEL_UNUSED(client); ORIEL_UNUSED(res); ORIEL_UNUSED(sx); ORIEL_UNUSED(sy);
}

static void lock_set_region(struct wl_client *client, struct wl_resource *res,
                            struct wl_resource *region)
{
    ORIEL_UNUSED(client); ORIEL_UNUSED(res); ORIEL_UNUSED(region);
}

static const struct zwp_locked_pointer_v1_interface lock_handlers = {
    .destroy = lock_destroy,
    .set_cursor_position_hint = lock_set_cursor_hint,
    .set_region = lock_set_region,
};

static void confine_destroy(struct wl_client *client, struct wl_resource *res)
{
    ORIEL_UNUSED(client);
    wl_resource_destroy(res);
}

static void confine_set_region(struct wl_client *client,
                               struct wl_resource *res,
                               struct wl_resource *region)
{
    ORIEL_UNUSED(client); ORIEL_UNUSED(res); ORIEL_UNUSED(region);
}

static const struct zwp_confined_pointer_v1_interface confine_handlers = {
    .destroy = confine_destroy,
    .set_region = confine_set_region,
};

static void pc_destroy(struct wl_client *client, struct wl_resource *res)
{
    ORIEL_UNUSED(client);
    wl_resource_destroy(res);
}

static void pc_lock(struct wl_client *client, struct wl_resource *res,
                    uint32_t id, struct wl_resource *surface,
                    struct wl_resource *pointer,
                    struct wl_resource *region,
                    enum zwp_pointer_constraints_v1_lifetime lifetime)
{
    ORIEL_UNUSED(pointer); ORIEL_UNUSED(region); ORIEL_UNUSED(lifetime);
    oriel_comp *c = wl_resource_get_user_data(res);
    struct wl_resource *lres =
        wl_resource_create(client, &zwp_locked_pointer_v1_interface, 1, id);
    if (!lres) { wl_client_post_no_memory(client); return; }
    comp_constraint *ct = oriel_xcalloc(1, sizeof(*ct));
    ct->res = lres;
    ct->client = client;
    ct->surface = surface;
    wl_resource_set_implementation(lres, &lock_handlers, ct,
                                   constraint_res_destroy);
    wl_list_insert(c->constraints.prev, &ct->link);
    /* Acknowledge the lock immediately (headless: the pointer is a
     * logical position; motion keeps flowing as relative events). */
    zwp_locked_pointer_v1_srv_send_locked(lres);
}

static void pc_confine(struct wl_client *client, struct wl_resource *res,
                       uint32_t id, struct wl_resource *surface,
                       struct wl_resource *pointer,
                       struct wl_resource *region,
                       enum zwp_pointer_constraints_v1_lifetime lifetime)
{
    ORIEL_UNUSED(pointer); ORIEL_UNUSED(region); ORIEL_UNUSED(lifetime);
    oriel_comp *c = wl_resource_get_user_data(res);
    struct wl_resource *cres =
        wl_resource_create(client, &zwp_confined_pointer_v1_interface, 1, id);
    if (!cres) { wl_client_post_no_memory(client); return; }
    comp_constraint *ct = oriel_xcalloc(1, sizeof(*ct));
    ct->res = cres;
    ct->client = client;
    ct->surface = surface;
    wl_resource_set_implementation(cres, &confine_handlers, ct,
                                   constraint_res_destroy);
    wl_list_insert(c->constraints.prev, &ct->link);
    zwp_confined_pointer_v1_srv_send_confined(cres);
}

static void constraint_res_destroy(struct wl_resource *res)
{
    comp_constraint *ct = wl_resource_get_user_data(res);
    if (!ct) return;
    wl_list_remove(&ct->link);
    free(ct);
    wl_resource_set_user_data(res, NULL);
}

static const struct zwp_pointer_constraints_v1_interface pc_handlers = {
    .destroy = pc_destroy,
    .lock_pointer = pc_lock,
    .confine_pointer = pc_confine,
};

static void bind_pc(struct wl_client *client, void *data,
                    uint32_t version, uint32_t name)
{
    struct wl_resource *res =
        wl_resource_create(client, &zwp_pointer_constraints_v1_interface,
                           version, name);
    if (!res) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &pc_handlers, data, NULL);
}

/* ---- input routing (public feed API) ---------------------------------------------- */

void oriel_comp_pointer_motion(oriel_comp *c, int32_t x, int32_t y)
{
    if (!c) return;
    int32_t dx = x - c->seat.px;
    int32_t dy = y - c->seat.py;
    c->seat.px = x;
    c->seat.py = y;

    /* Topmost visible role surface under the pointer. */
    comp_surface *target = NULL;
    oriel_list_link *p;
    oriel_list_foreach(&c->all_surfaces, p) {
        comp_surface *cs = oriel_list_entry(p, comp_surface, global_link);
        xdg_role *r = cs->role_data;
        if (!r || !cs->has_buffer || !r->session_sf) continue;
        const oriel_surface_info *info = oriel_surface_get_info(r->session_sf);
        if (!info || !r->session_sf->visible) continue;
        if (x >= info->x && x < info->x + info->w &&
            y >= info->y && y < info->y + info->h)
            target = cs;
    }

    if (target != c->seat.ptr_focus) {
        if (c->seat.ptr_focus) {
            comp_input_res *ir = first_input_res(
                c, c->seat.ptr_focus->client->wl, INPUT_RES_POINTER);
            if (ir) {
                wl_pointer_send_leave(ir->res, comp_next_serial(c),
                                      c->seat.ptr_focus->res);
                wl_pointer_send_frame(ir->res);
            }
        }
        c->seat.ptr_focus = target;
        if (target) {
            comp_input_res *ir = first_input_res(c, target->client->wl,
                                                 INPUT_RES_POINTER);
            if (ir) {
                const oriel_surface_info *info =
                    oriel_surface_get_info(((xdg_role *)target->role_data)->session_sf);
                wl_pointer_send_enter(ir->res, comp_next_serial(c),
                                      target->res,
                                      wl_fixed_from_int(x - (info ? info->x : 0)),
                                      wl_fixed_from_int(y - (info ? info->y : 0)));
                wl_pointer_send_frame(ir->res);
            }
        }
    } else if (target) {
        comp_input_res *ir = first_input_res(c, target->client->wl,
                                            INPUT_RES_POINTER);
        if (ir) {
            const oriel_surface_info *info =
                oriel_surface_get_info(((xdg_role *)target->role_data)->session_sf);
            wl_pointer_send_motion(ir->res, comp_next_serial(c),
                                   wl_fixed_from_int(x - (info ? info->x : 0)),
                                   wl_fixed_from_int(y - (info ? info->y : 0)));
            wl_pointer_send_frame(ir->res);
        }
    }

    /* Relative pointer subscribers (games, launchers). */
    if (dx || dy) {
        comp_rel_ptr *rp;
        uint32_t t = now_ms();
        wl_list_for_each(rp, &c->relative_pointers, link) {
            zwp_relative_pointer_v1_srv_send_relative_motion(
                rp->res, 0, t, wl_fixed_from_int(dx), wl_fixed_from_int(dy),
                wl_fixed_from_int(dx), wl_fixed_from_int(dy));
        }
    }

    oriel_event ev = {
        .type = ORIEL_EV_POINTER_MOTION,
        .u.pointer = { .x = x, .y = y, .dx = dx, .dy = dy },
    };
    /* Echo to the session (WM policy sees keys): set the re-entrancy
     * guard so a nested-mode input bridge does not feed this echo back
     * into oriel_comp_* -- unbounded recursion, stack overflow. */
    bool was_echo = c->input_echo;
    c->input_echo = true;
    oriel_session_dispatch(c->session, &ev);
    c->input_echo = was_echo;
}

void oriel_comp_pointer_button(oriel_comp *c, uint32_t button, bool down)
{
    if (!c) return;
    comp_surface *cs = c->seat.ptr_focus;
    if (cs) {
        comp_input_res *ir = first_input_res(c, cs->client->wl,
                                            INPUT_RES_POINTER);
        if (ir) {
            wl_pointer_send_button(ir->res, comp_next_serial(c), now_ms(),
                                   button,
                                   down ? WL_POINTER_BUTTON_STATE_PRESSED
                                        : WL_POINTER_BUTTON_STATE_RELEASED);
            wl_pointer_send_frame(ir->res);
        }
    }
    oriel_event ev = {
        .type = ORIEL_EV_POINTER_BUTTON,
        .u.pointer = { .button = button, .down = down,
                       .x = c->seat.px, .y = c->seat.py },
    };
    /* Echo to the session (WM policy sees keys): set the re-entrancy
     * guard so a nested-mode input bridge does not feed this echo back
     * into oriel_comp_* -- unbounded recursion, stack overflow. */
    bool was_echo = c->input_echo;
    c->input_echo = true;
    oriel_session_dispatch(c->session, &ev);
    c->input_echo = was_echo;
}

void oriel_comp_pointer_axis(oriel_comp *c, int32_t dx, int32_t dy)
{
    if (!c) return;
    comp_surface *cs = c->seat.ptr_focus;
    if (cs && (dx || dy)) {
        comp_input_res *ir = first_input_res(c, cs->client->wl,
                                            INPUT_RES_POINTER);
        if (ir) {
            if (dy)
                wl_pointer_send_axis(ir->res, comp_next_serial(c),
                                    WL_POINTER_AXIS_VERTICAL_SCROLL,
                                    wl_fixed_from_int(dy));
            if (dx)
                wl_pointer_send_axis(ir->res, comp_next_serial(c),
                                     WL_POINTER_AXIS_HORIZONTAL_SCROLL,
                                     wl_fixed_from_int(dx));
            wl_pointer_send_frame(ir->res);
        }
    }
}

void oriel_comp_key(oriel_comp *c, uint32_t evdev_keycode, bool down)
{
    if (!c) return;

    /* Oriel's own evdev->keysym table (client toolkit shares it). */
    bool shift = (c->seat.oriel_mods & ORIEL_MOD_SHIFT) != 0;
    uint32_t keysym = oriel_wl_keycode_to_keysym(evdev_keycode, shift);

    /* Modifier bookkeeping: ORIEL_MOD_* for session events, XKB
     * modifier masks for wl_keyboard.modifiers. */
    struct { uint32_t code; uint32_t oriel; uint32_t xkb_bit; } mods[] = {
        { 0x2a, ORIEL_MOD_SHIFT, 1 },   /* L shift  -> xkb mod 0  */
        { 0x36, ORIEL_MOD_SHIFT, 1 },   /* R shift  -> xkb mod 0  */
        { 0x1d, ORIEL_MOD_CTRL,  4 },   /* L ctrl   -> xkb mod 2  */
        { 0x61, ORIEL_MOD_CTRL,  4 },   /* R ctrl   -> xkb mod 2  */
        { 0x38, ORIEL_MOD_ALT,   8 },   /* L alt    -> xkb mod 3  */
        { 0x64, ORIEL_MOD_ALT,   8 },   /* R alt    -> xkb mod 3  */
        { 0x37, ORIEL_MOD_LOGO, 64 },   /* L logo   -> xkb mod 6  */
        { 0x6c, ORIEL_MOD_LOGO, 64 },   /* R logo   -> xkb mod 6  */
    };
    for (size_t i = 0; i < sizeof(mods) / sizeof(mods[0]); i++) {
        if (mods[i].code != evdev_keycode) continue;
        if (down) {
            c->seat.oriel_mods |= mods[i].oriel;
            c->seat.mods_depressed |= mods[i].xkb_bit;
        } else {
            c->seat.oriel_mods &= ~mods[i].oriel;
            c->seat.mods_depressed &= ~mods[i].xkb_bit;
        }
    }

    comp_surface *cs = c->seat.kb_focus;
    if (cs) {
        comp_input_res *ir = first_input_res(c, cs->client->wl,
                                            INPUT_RES_KEYBOARD);
        if (ir) {
            wl_keyboard_send_modifiers(ir->res, comp_next_serial(c),
                                       c->seat.mods_depressed,
                                       c->seat.mods_latched,
                                       c->seat.mods_locked, c->seat.group);
            /* wl_keyboard.key carries the RAW evdev code.  The
             * protocol is explicit (wayland.xml, keymap_format xkb_v1):
             * "to determine the xkb keycode, clients must add 8 to the
             * key event keycode" -- the +8 is the CLIENT's job, in its
             * xkb lookups only.  Sending it shifted here would make a
             * real client resolve 38+8=46 -> 'u' instead of 'a'.  The
             * session model also carries raw evdev, so the code goes
             * on the wire unchanged (audit C1, reverted: the be5af32
             * version added 8 here, against the spec). */
            wl_keyboard_send_key(ir->res, comp_next_serial(c), now_ms(),
                                 evdev_keycode,
                                 down ? WL_KEYBOARD_KEY_STATE_PRESSED
                                      : WL_KEYBOARD_KEY_STATE_RELEASED);
        }
    }

    oriel_event ev = {
        .type = ORIEL_EV_KEY,
        .u.key = {
            .keycode = evdev_keycode,
            .keysym = keysym,
            .mods = c->seat.oriel_mods,
            .down = down,
        },
    };
    /* Echo to the session (WM policy sees keys): set the re-entrancy
     * guard so a nested-mode input bridge does not feed this echo back
     * into oriel_comp_* -- unbounded recursion, stack overflow. */
    bool was_echo = c->input_echo;
    c->input_echo = true;
    oriel_session_dispatch(c->session, &ev);
    c->input_echo = was_echo;
}

void oriel_comp_touch_motion(oriel_comp *c, int32_t id, int32_t x, int32_t y)
{
    if (!c) return;
    comp_surface *cs = c->seat.ptr_focus;
    if (!cs) return;
    comp_input_res *ir = first_input_res(c, cs->client->wl, INPUT_RES_TOUCH);
    if (!ir) return;
    /* surface-LOCAL coordinates, like the down path */
    xdg_role *r = cs->role_data;
    if (r && r->session_sf) {
        const oriel_surface_info *info = oriel_surface_get_info(r->session_sf);
        if (info) {
            x -= info->x;
            y -= info->y;
        }
    }
    wl_touch_send_motion(ir->res, now_ms(), id,
                         wl_fixed_from_int(x), wl_fixed_from_int(y));
    wl_touch_send_frame(ir->res);
}

void oriel_comp_touch(oriel_comp *c, int32_t id, int32_t x, int32_t y, bool down)
{
    if (!c) return;
    comp_surface *cs = c->seat.ptr_focus;
    if (cs) {
        comp_input_res *ir = first_input_res(c, cs->client->wl,
                                            INPUT_RES_TOUCH);
        if (ir) {
            if (down) {
                /* Surface-LOCAL coordinates (spec): translate the
                 * screen point into the touched surface's space, like
                 * the pointer enter/motion path does. */
                xdg_role *r = cs->role_data;
                if (r && r->session_sf) {
                    const oriel_surface_info *info =
                        oriel_surface_get_info(r->session_sf);
                    if (info) {
                        x -= info->x;
                        y -= info->y;
                    }
                }
                wl_touch_send_down(ir->res, comp_next_serial(c), now_ms(),
                                   cs->res, id,
                                   wl_fixed_from_int(x), wl_fixed_from_int(y));
            }
            else
                wl_touch_send_up(ir->res, comp_next_serial(c), now_ms(), id);
            wl_touch_send_frame(ir->res);
        }
    }
}

void oriel_comp_pointer_pos(oriel_comp *c, int32_t *x, int32_t *y)
{
    if (x) *x = c ? c->seat.px : 0;
    if (y) *y = c ? c->seat.py : 0;
}

/* ---- init/finish ------------------------------------------------------------------ */

void comp_input_init(oriel_comp *c)
{
    load_keymap(c);
    wl_list_init(&c->input_res);
    wl_list_init(&c->relative_pointers);
    wl_list_init(&c->constraints);
    c->seat_global = wl_global_create(c->display, &wl_seat_interface,
                                      7, c, bind_seat);
    c->pc_global = wl_global_create(c->display,
        &zwp_pointer_constraints_v1_interface, 1, c, bind_pc);
    c->rp_global = wl_global_create(c->display,
        &zwp_relative_pointer_manager_v1_interface, 1, c, bind_rp_mgr);
}

void comp_input_finish(oriel_comp *c)
{
    if (!c) return;
    if (c->seat_global) { wl_global_remove(c->seat_global); c->seat_global = NULL; }
    if (c->pc_global)   { wl_global_remove(c->pc_global);   c->pc_global = NULL; }
    if (c->rp_global)   { wl_global_remove(c->rp_global);   c->rp_global = NULL; }
    if (c->keymap_fd > 0) {
        close((int)c->keymap_fd);
        c->keymap_fd = 0;
    }
}
