/* custom_layout — §7: custom layouts and workspace models from the
 * PUBLIC API alone (docs/API.md §7).
 *
 * A DE adds its own tiling algorithm as an oriel_layout_impl living
 * in ITS translation unit, registers it per session, and pins it on a
 * workspace state; oriel_session_arrange uses it.  The same goes for
 * workspace models (what "tiled for this workspace" means).
 *
 * The proof runs the REAL Wayland compositor backend headless: the
 * example's own toolkit windows become session surfaces, then the
 * custom layout and model drive oriel_session_arrange.
 *
 *   - a "deck" layout: master on the left at mfact; every other
 *     window fills one deck rect on the right (the top of the deck
 *     is what you see) -- the classic deck tiling;
 *   - a "show-minimized" workspace model that tiles hidden windows
 *     too (the default model keeps them out of the layout).
 *
 * Public headers only: nothing here reaches into src/.
 */
#include "oriel/oriel.h"
#include "oriel/compositor.h"
#include "oriel/session.h"
#include "oriel/wayland.h"
#include "oriel/event.h"
#include "oriel/layout.h"
#include "oriel/render.h"
#include "oriel/log.h"

#include <poll.h>
#include <stdio.h>
#include <string.h>

/* ---- the DE's own layout: "deck" --------------------------------------------
 * master on the left at mfact; every other window fills the same deck
 * rect on the right (the top of the deck is what you see). */
static size_t deck_arrange(oriel_layout_surf *surfs, size_t n,
                           const oriel_layout_params *p,
                           oriel_rect area,
                           oriel_tile *tiles, size_t max_tiles)
{
    (void)surfs;   /* the deck tiles by INDEX, not by hints */
    if (!tiles || max_tiles < n)
        return n;   /* phase 1: the deck always writes one tile each */

    oriel_rect inner = {
        area.x + p->gaps, area.y + p->gaps,
        area.w - 2 * p->gaps, area.h - 2 * p->gaps,
    };
    int master_w = (int)(inner.w * p->mfact) - p->inner;
    oriel_rect master = { inner.x, inner.y, master_w, inner.h };
    oriel_rect deck = { inner.x + master_w + 2 * p->inner, inner.y,
                        inner.w - master_w - 2 * p->inner, inner.h };
    for (size_t i = 0; i < n; i++) {
        tiles[i].rect = (i == 0) ? master : deck;
        tiles[i].tiled = true;
    }
    return n;
}

static const oriel_layout_impl deck_layout = {
    .name = "deck",
    .arrange = deck_arrange,
};

/* ---- the DE's own workspace model: "show-minimized" -------------------------
 * tiles hidden windows too -- the default model leaves them out. */
static bool show_minimized_tiled(const oriel_session *s,
                                 const oriel_surface *sf)
{
    (void)s;
    /* opaque pointers + public accessors: a DE decides with these */
    const oriel_surface_info *si = oriel_surface_get_info(sf);
    return si && si->role != ORIEL_ROLE_DOCK;
}

static const oriel_workspace_impl show_minimized_model = {
    .name = "show-minimized",
    .tiled = show_minimized_tiled,
};

/* ---- the check --------------------------------------------------------------- */
static int failures;

static void check(bool ok, const char *what)
{
    printf("%s %s\n", ok ? "OK" : "FAIL", what);
    if (!ok) failures++;
}

/* Drive both sides of the in-process compositor: the comp's loop, a
 * frame (which also flushes the server's clients), and the toolkit
 * connection.  Public calls only. */
static void pump(oriel_comp *comp, oriel_wl_conn *c, int rounds)
{
    for (int i = 0; i < rounds; i++) {
        oriel_loop_poll_once(oriel_comp_loop(comp));
        oriel_comp_frame(comp);
        oriel_wl_flush(c);
        struct pollfd pfd = { .fd = oriel_wl_fd(c), .events = POLLIN };
        poll(&pfd, 1, 0);
        if (pfd.revents & POLLIN)
            oriel_wl_dispatch(c);
    }
}

int main(void)
{
    oriel_init();

    /* The real headless compositor: 800x600, its own socket. */
    oriel_comp_config cfg = {0};
    cfg.mode = ORIEL_COMP_MODE_HEADLESS;
    cfg.width = 800;
    cfg.height = 600;
    oriel_comp *comp = oriel_comp_new(&cfg);
    check(comp != NULL, "headless compositor");
    if (!comp) {
        printf("custom-layout: FAIL (no compositor)\n");
        return 1;
    }
    oriel_session *s = oriel_comp_session(comp);
    const char *sock = oriel_comp_socket(comp);

    /* Register: per session, no global registry. */
    check(oriel_session_register_layout(s, &deck_layout),
          "register the deck layout");
    check(!oriel_session_register_layout(s, &deck_layout),
          "duplicate name rejected");
    check(oriel_session_layout(s, "deck") == &deck_layout,
          "lookup finds the registered layout");
    check(oriel_session_layout(s, "master-stack") != NULL,
          "built-in lookup still works");
    check(oriel_session_layout(s, "no-such-layout") == NULL,
          "unknown layout is NULL");

    /* Four REAL windows through the public toolkit client. */
    oriel_wl_conn *c = oriel_wl_connect(sock);
    check(c != NULL, "toolkit client connects");
    pump(comp, c, 60);   /* registry + xdg_wm_base bind first */
    oriel_wl_window_info wi = {0};
    wi.title = "deck";
    oriel_wl_window *w[4] = {0};
    for (int i = 0; i < 4; i++) {
        w[i] = oriel_wl_window_new(c, &wi);
        check(w[i] != NULL, "window created");
        /* an xdg window maps on its first content commit */
        oriel_wl_shm_buffer *sb = oriel_wl_shm_buffer_new(c, 60, 40);
        if (sb) {
            oriel_clear(oriel_wl_shm_pixbuf(sb), 0xff445566);
            oriel_wl_shm_commit(sb, oriel_wl_window_surface(w[i]));
        }
    }
    pump(comp, c, 60);
    check(oriel_session_surface_count(s) == 4,
          "four windows mapped as session surfaces");

    /* Pin the custom layout + the custom model on workspace 0. */
    oriel_ws_state *st =
        (oriel_ws_state *)oriel_workspace_state(oriel_session_workspace(s, 0));
    check(st != NULL, "workspace state");
    st->impl = &deck_layout;
    st->model = &show_minimized_model;
    st->mfact = 0.5f;
    st->gaps = 0;

    /* One window minimized: the custom model tiles it anyway. */
    oriel_surface *sf[4] = {0};
    {
        oriel_surface *it = oriel_session_first_surface(s);
        for (int i = 0; i < 4 && it; i++) {
            sf[i] = it;
            it = oriel_session_next_surface(s, it);
        }
    }
    check(oriel_surface_set_minimized(sf[3], true), "minimize window 4");

    check(oriel_session_arrange(s), "arrange with the custom layout");

    const int DECK_X = 400;   /* 800 x mfact 0.5, no gaps */
    const oriel_surface_info *si0 = oriel_surface_get_info(sf[0]);
    const oriel_surface_info *si1 = oriel_surface_get_info(sf[1]);
    const oriel_surface_info *si3 = oriel_surface_get_info(sf[3]);
    check(si0 && si0->w == DECK_X && si0->h == 600,
          "master at mfact width (deck layout ran)");
    check(si1 && si1->x == DECK_X && si1->w == 800 - DECK_X,
          "the deck column starts at mfact");
    check(si1 && si3 && si1->x == si3->x && si1->y == si3->y &&
          si1->w == si3->w && si1->h == si3->h,
          "every deck window stacks on the same rect");
    check(si3 && si3->w > 0,
          "the MINIMIZED window got a tile (custom workspace model)");

    /* And the default model still keeps hidden windows out: unset
     * the model, re-arrange; the minimized window keeps its old
     * tile but the deck now has three members. */
    st->model = NULL;
    check(oriel_session_arrange(s), "arrange with the default model");
    const oriel_surface_info *si3b = oriel_surface_get_info(sf[3]);
    check(si3b && si3 && si3b->w == si3->w && si3b->x == si3->x,
          "minimized window untouched by the default model");

    oriel_wl_disconnect(c);
    oriel_comp_destroy(comp);
    printf(failures ? "custom-layout: FAIL (%d)\n" : "custom-layout: PASS\n",
           failures);
    return failures ? 1 : 0;
}
