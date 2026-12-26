/* oriel-bench — performance budgets, measured and enforced (v0.6).
 *
 * The "fast" promise gets numbers; the numbers get budgets.  Each
 * benchmark prints its measurement and PASS/FAIL against a documented
 * budget; `make bench` fails the build when any budget is blown, so a
 * regression is loud instead of folklore.
 *
 * Budgets (documented in Roadmap.md, enforced here):
 *   layout-64   one full layout pass, 64 windows  <= 1 ms
 *   layout-256  one full layout pass, 256 windows <= 8 ms (scaled)
 *   blit        software 32bpp blit throughput     >= 500 MB/s
 *   blit-alpha  alpha-blended blit throughput      >= 200 MB/s
 *   dispatch    session event dispatch overhead    <= 5 us/event
 *
 * Measurement: clock_gettime(CLOCK_MONOTONIC) around N iterations,
 * best-of-3 rounds (min = least noise), arithmetic in doubles.  On a
 * shared/loaded machine min-of-N is the honest estimate of capability;
 * a budget that only holds on an idle box would be a lie.
 *
 * Usage: oriel-bench [-v]
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "oriel/oriel.h"

/* ---- timing ---------------------------------------------------------------- */

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

/* Run 'fn' (arg) 'iters' times; return the best (minimum) per-call
 * time in ms over 3 rounds. */
static double bench_ms(void (*fn)(void *), void *arg, int iters)
{
    double best = 1e9;
    for (int round = 0; round < 3; round++) {
        double t0 = now_ms();
        for (int i = 0; i < iters; i++)
            fn(arg);
        double dt = now_ms() - t0;
        if (dt < best)
            best = dt;
    }
    return best / (double)iters;
}

static int g_failures = 0;

static void report(const char *name, double value, const char *unit,
                   double budget, bool lower_is_better)
{
    bool ok = lower_is_better ? (value <= budget) : (value >= budget);
    printf("  %-12s %10.3f %-6s budget %s %.3f  %s\n",
           name, value, unit, lower_is_better ? "<=" : ">=", budget,
           ok ? "PASS" : "FAIL");
    if (!ok)
        g_failures++;
}

/* ---- 1. layout passes -------------------------------------------------------- */

typedef struct layout_ctx {
    oriel_layout_surf *surfs;
    oriel_tile        *tiles;
    size_t             n;
    oriel_layout_params params;
    oriel_rect         area;
} layout_ctx;

static void layout_once(void *p)
{
    layout_ctx *c = p;
    oriel_layout_arrange(c->surfs, c->n, &c->params, c->area, c->tiles);
}

static layout_ctx *make_layout(size_t n)
{
    /* xcalloc aborts on OOM (a benchmark cannot recover) -- and the
     * bare callocs tripped -Werror=analyzer-possible-null-dereference
     * in CI's -fanalyzer build. */
    layout_ctx *c = oriel_xcalloc(1, sizeof(*c));
    c->n = n;
    c->surfs = oriel_xcalloc(n, sizeof(*c->surfs));
    c->tiles = oriel_xcalloc(n, sizeof(*c->tiles));
    for (size_t i = 0; i < n; i++) {
        c->surfs[i].id = i + 1;
        c->surfs[i].cur = (oriel_rect){ .x = 0, .y = 0, .w = 800, .h = 600 };
    }
    c->params = (oriel_layout_params){
        .kind = ORIEL_LAYOUT_MASTER_STACK,
        .mfact = 0.55f, .nmaster = 1, .gaps = 4, .inner = 4,
    };
    c->area = (oriel_rect){ .x = 0, .y = 0, .w = 1920, .h = 1080 };
    return c;
}

static void free_layout(layout_ctx *c)
{
    free(c->surfs);
    free(c->tiles);
    free(c);
}

/* ---- 2. blits ------------------------------------------------------------------ */

typedef struct blit_ctx {
    oriel_pixel_buffer *src, *dst;
} blit_ctx;

static blit_ctx g_blit;

static void blit_once(void *p)
{
    blit_ctx *b = p;
    oriel_blit(b->dst, b->src, 0, 0);
}

static void blit_alpha_once(void *p)
{
    blit_ctx *b = p;
    oriel_blit_alpha(b->dst, b->src, 0, 0);
}

/* ---- 3. event dispatch ---------------------------------------------------------- */

static oriel_session *g_sess;
static long g_events_counted;

static bool on_event(oriel_session *s, const oriel_event *ev, void *ud)
{
    (void)s; (void)ev; (void)ud;
    g_events_counted++;
    return false;
}

static void dispatch_once(void *p)
{
    oriel_session *s = p;
    oriel_event ev = { .type = ORIEL_EV_KEY };
    oriel_session_dispatch(s, &ev);
}

/* ---- main ------------------------------------------------------------------------ */

int main(int argc, char **argv)
{
    bool verbose = argc > 1 && strcmp(argv[1], "-v") == 0;
    oriel_init();
    oriel_log_set_level(ORIEL_LOG_SILENT);

    printf("oriel-bench: performance budgets (best-of-3, min = capability)\n");

    /* --- layout --- */
    for (size_t n = 64; n <= 256; n *= 4) {
        layout_ctx *c = make_layout(n);
        /* Warmup once (first call may touch lazy pages). */
        layout_once(c);
        double ms = bench_ms(layout_once, c, 200);
        double budget = n == 64 ? 1.0 : 8.0;
        char name[32];
        snprintf(name, sizeof(name), "layout-%zu", n);
        /* Sub-millisecond passes read better in microseconds. */
        if (ms < 0.1)
            report(name, ms * 1000.0, "us/pass", budget * 1000.0, true);
        else
            report(name, ms, "ms/pass", budget, true);
        if (verbose)
            printf("    (%zu windows, Master-Stack w/ hints, 1920x1080)\n", n);
        free_layout(c);
    }

    /* --- blits --- */
    {
        const int W = 1920, H = 1080;
        g_blit.src = oriel_pixbuf_new(W, H);
        g_blit.dst = oriel_pixbuf_new(W, H);
        oriel_clear(g_blit.src, oriel_rgb_hex(0x3366CC));

        double ms = bench_ms(blit_once, &g_blit, 40);
        double mbps = ((double)W * H * 4 / 1e6) / (ms / 1000.0);
        report("blit", mbps, "MB/s", 500.0, false);

        /* Half-transparent source: the alpha path per-pixel blends. */
        oriel_clear(g_blit.src, oriel_rgba_hex(0x3366CC80));
        ms = bench_ms(blit_alpha_once, &g_blit, 40);
        mbps = ((double)W * H * 4 / 1e6) / (ms / 1000.0);
        report("blit-alpha", mbps, "MB/s", 200.0, false);

        oriel_pixbuf_destroy(g_blit.src);
        oriel_pixbuf_destroy(g_blit.dst);
    }

    /* --- event dispatch --- */
    {
        g_sess = oriel_session_new(ORIEL_BACKEND_NONE);
        oriel_session_add_listener(g_sess, on_event, NULL);
        dispatch_once(g_sess);   /* warmup */
        double ms = bench_ms(dispatch_once, g_sess, 20000);
        report("dispatch", ms * 1000.0, "us/ev", 5.0, true);
        if (verbose)
            printf("    (%ld events delivered)\n", g_events_counted);
        oriel_session_destroy(g_sess);
    }

    printf("oriel-bench: %s (%d budget failure(s))\n",
           g_failures ? "FAILED" : "all budgets met", g_failures);
    oriel_fini();
    return g_failures ? 1 : 0;
}
