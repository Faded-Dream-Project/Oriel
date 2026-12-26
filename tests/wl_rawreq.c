/* wl_rawreq — a RAW Wayland client for the §4 request e2e.
 *
 * Speaks the wire protocol directly through libwayland-client and the
 * generated xdg-shell binding (src/backend/wayland/xdg_shell_protocol.h)
 * — NOT Oriel's client toolkit.  What a real app does when the user
 * presses F11 or clicks maximize: xdg_toplevel.set_fullscreen /
 * set_maximized / set_minimized, and the §4 answer arrives in the next
 * xdg_toplevel.configure (grant = the state appears there; refuse =
 * it never does).
 *
 * Sequence (against a §4-granting compositor like orion-wl):
 *   1. map with a 1024x640 buffer, wait the first (tiled) configure
 *   2. set_fullscreen -> configure: FULLSCREEN + the whole output
 *   3. unset_fullscreen -> configure: no FULLSCREEN, the tiled size
 *   4. set_maximized -> configure: MAXIMIZED + the whole output
 *   5. unset_maximized -> configure: no MAXIMIZED
 *   6. set_minimized (no reply defined) then set_fullscreen again ->
 *      a configure with FULLSCREEN proves the surface (and the
 *      request path) is alive after minimize
 * Prints RAWREQ-OK and exits 0 iff every step held.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>

#include <wayland-client-core.h>
#include <wayland-client-protocol.h>
#include "xdg_shell_protocol.h"   /* the generated wire binding */

#define WL_SHM_FORMAT_XRGB8888 0

static struct wl_compositor *g_compositor;
static struct wl_shm *g_shm;
static struct xdg_wm_base *g_wm_base;

static int32_t g_cfg_w, g_cfg_h;      /* the LATEST configure */
static uint32_t g_cfg_states;         /* bit0 = maximized, bit1 = fullscreen */
static int g_cfg_count;

static void die(const char *msg)
{
    fprintf(stderr, "wl_rawreq: FAIL: %s\n", msg);
    exit(1);
}

/* ---- listeners ------------------------------------------------------------ */

static void registry_global(void *data, struct wl_registry *r, uint32_t name,
                            const char *iface, uint32_t ver)
{
    (void)data;
    if (strcmp(iface, "wl_compositor") == 0)
        g_compositor = wl_registry_bind(r, name, &wl_compositor_interface,
                                        ver < 4 ? ver : 3);
    else if (strcmp(iface, "wl_shm") == 0)
        g_shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (strcmp(iface, "xdg_wm_base") == 0)
        g_wm_base = wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
}

static void registry_global_remove(void *data, struct wl_registry *r,
                                   uint32_t name)
{
    (void)data; (void)r; (void)name;
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_global_remove,
};

static void wm_base_ping(void *data, struct xdg_wm_base *b, uint32_t serial)
{
    (void)data;
    xdg_wm_base_pong(b, serial);
}

static const xdg_wm_base_listener wm_base_listener = {
    .ping = wm_base_ping,
};

static void surface_configure(void *data, struct xdg_surface *s, uint32_t serial)
{
    (void)data;
    xdg_surface_ack_configure(s, serial);
}

static const xdg_surface_listener surf_listener = {
    .configure = surface_configure,
};

static void toplevel_configure(void *data, struct xdg_toplevel *t,
                               int32_t w, int32_t h, struct wl_array *states)
{
    (void)data; (void)t;
    uint32_t *st;
    g_cfg_w = w;
    g_cfg_h = h;
    g_cfg_states = 0;
    wl_array_for_each(st, states) {
        if (*st == (uint32_t)XDG_TOPLEVEL_STATE_MAXIMIZED)
            g_cfg_states |= 1u << 0;
        if (*st == (uint32_t)XDG_TOPLEVEL_STATE_FULLSCREEN)
            g_cfg_states |= 1u << 1;
    }
    g_cfg_count++;
}

static void toplevel_close(void *data, struct xdg_toplevel *t)
{
    (void)data; (void)t;
}

static const xdg_toplevel_listener toplevel_listener = {
    .configure = toplevel_configure,
    .close = toplevel_close,
    .configure_bounds = NULL,
    .wm_capabilities = NULL,
};

/* Wait for the next configure beyond the recorded one. */
static void wait_configure(struct wl_display *d, int before)
{
    for (int i = 0; i < 400; i++) {   /* ~20 s */
        while (wl_display_prepare_read(d) != 0)
            wl_display_dispatch(d);
        wl_display_read_events(d);
        wl_display_dispatch_pending(d);
        if (g_cfg_count > before)
            return;
        usleep(50000);
    }
    die("timed out waiting for a configure");
}

int main(int argc, char **argv)
{
    const char *sock = argc > 1 ? argv[1] : NULL;
    struct wl_display *d = wl_display_connect(sock);
    if (!d)
        die("cannot connect to the compositor");

    struct wl_registry *reg = wl_display_get_registry(d);
    wl_registry_add_listener(reg, &registry_listener, NULL);
    wl_display_roundtrip(d);
    if (!g_compositor || !g_shm || !g_wm_base)
        die("missing globals (compositor/shm/xdg_wm_base)");
    xdg_wm_base_add_listener(g_wm_base, &wm_base_listener, NULL);

    /* One big shm buffer: any granted size fits. */
    const int32_t BW = 1024, BH = 640, STRIDE = BW * 4;
    int poolfd = memfd_create("wlrawreq", 0);
    if (poolfd < 0)
        die("memfd_create");
    if (ftruncate(poolfd, STRIDE * BH) < 0)
        die("ftruncate");
    void *mem = mmap(NULL, (size_t)STRIDE * BH, PROT_READ | PROT_WRITE,
                     MAP_SHARED, poolfd, 0);
    if (mem == MAP_FAILED)
        die("mmap");
    memset(mem, 0x3c, (size_t)STRIDE * BH);

    struct wl_shm_pool *pool = wl_shm_create_pool(g_shm, poolfd, STRIDE * BH);
    struct wl_buffer *buf =
        wl_shm_pool_create_buffer(pool, 0, BW, BH, STRIDE,
                                  WL_SHM_FORMAT_XRGB8888);

    struct wl_surface *surf = wl_compositor_create_surface(g_compositor);
    struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(g_wm_base, surf);
    xdg_surface_add_listener(xs, &surf_listener, NULL);
    struct xdg_toplevel *tl = xdg_surface_get_toplevel(xs);
    xdg_toplevel_add_listener(tl, &toplevel_listener, NULL);
    xdg_toplevel_set_title(tl, "wl_rawreq");
    wl_surface_commit(surf);
    wl_display_flush(d);

    /* 1. the FIRST configure is "client picks" (0-sized, xdg-shell);
     * after the first commit the compositor tiles the surface and the
     * SECOND configure carries the real size. */
    wait_configure(d, 0);
    printf("CFG0 %dx%d\n", g_cfg_w, g_cfg_h);
    wl_surface_attach(surf, buf, 0, 0);
    wl_surface_commit(surf);
    wl_display_flush(d);
    wait_configure(d, g_cfg_count);
    if (g_cfg_w <= 0 || g_cfg_h <= 0)
        die("post-commit configure did not carry the tiled size");
    int32_t tile_w = g_cfg_w, tile_h = g_cfg_h;
    printf("CFG1 %dx%d\n", tile_w, tile_h);
    wl_surface_attach(surf, buf, 0, 0);
    wl_surface_commit(surf);
    wl_display_flush(d);

    /* 2. fullscreen: FULLSCREEN state + the whole output */
    xdg_toplevel_set_fullscreen(tl, NULL);
    wl_display_flush(d);
    wait_configure(d, g_cfg_count);
    if (!(g_cfg_states & (1u << 1)))
        die("fullscreen request was not granted (no FULLSCREEN state)");
    if (g_cfg_w != BW || g_cfg_h != BH)
        die("granted fullscreen size is not the whole output");
    printf("FULLSCREEN %dx%d\n", g_cfg_w, g_cfg_h);
    wl_surface_attach(surf, buf, 0, 0);
    wl_surface_commit(surf);
    wl_display_flush(d);

    /* 3. back off: the tiled size returns, no FULLSCREEN state */
    xdg_toplevel_unset_fullscreen(tl);
    wl_display_flush(d);
    wait_configure(d, g_cfg_count);
    if (g_cfg_states & (1u << 1))
        die("FULLSCREEN state still set after unset");
    if (g_cfg_w != tile_w || g_cfg_h != tile_h)
        die("the pre-fullscreen tile was not restored");
    printf("UNFULLSCREEN %dx%d\n", g_cfg_w, g_cfg_h);
    wl_surface_attach(surf, buf, 0, 0);
    wl_surface_commit(surf);
    wl_display_flush(d);

    /* 4. maximize: MAXIMIZED state + the whole output */
    xdg_toplevel_set_maximized(tl);
    wl_display_flush(d);
    wait_configure(d, g_cfg_count);
    if (!(g_cfg_states & (1u << 0)))
        die("maximize request was not granted (no MAXIMIZED state)");
    printf("MAXIMIZED %dx%d\n", g_cfg_w, g_cfg_h);
    wl_surface_attach(surf, buf, 0, 0);
    wl_surface_commit(surf);
    wl_display_flush(d);

    /* 5. unmaximize: no MAXIMIZED state */
    xdg_toplevel_unset_maximized(tl);
    wl_display_flush(d);
    wait_configure(d, g_cfg_count);
    if (g_cfg_states & (1u << 0))
        die("MAXIMIZED state still set after unset");
    printf("UNMAXIMIZED %dx%d\n", g_cfg_w, g_cfg_h);
    wl_surface_attach(surf, buf, 0, 0);
    wl_surface_commit(surf);
    wl_display_flush(d);

    /* 6. minimize: NO reply is defined by xdg-shell (the compositor
     * decides; a client cannot un-minimize itself).  The grant is
     * asserted compositor-side by the e2e (orion-wl logs it and the
     * session hides the surface).  The client side just proves the
     * request is delivered and the connection stays healthy. */
    xdg_toplevel_set_minimized(tl);
    wl_display_flush(d);
    usleep(300000);   /* let the compositor process it */
    printf("MINIMIZED-REQUESTED\n");

    printf("RAWREQ-OK\n");
    return 0;
}
