/* Unit tests: tiling layouts — determinism, gaps, hints, all algorithms. */
#include <stdio.h>
#include <string.h>

#include "oriel/oriel.h"

static int failures = 0;
static int checks = 0;

#define CHECK(cond) do { \
    checks++; \
    if (!(cond)) { \
        failures++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

/* Helper: run a layout over N plain windows. */
static size_t run(oriel_layout_kind kind, size_t n, float mfact, int nmaster,
                  int gaps, int inner, oriel_tile *out, oriel_rect area)
{
    oriel_layout_surf surfs[64];
    for (size_t i = 0; i < n; i++) {
        memset(&surfs[i], 0, sizeof(surfs[i]));
        surfs[i].id = i + 1;
        surfs[i].cur = (oriel_rect){ .x = 10, .y = 10, .w = 100, .h = 100 };
        surfs[i].floating = false;
    }
    oriel_layout_params p = {
        .kind = kind, .mfact = mfact, .nmaster = nmaster,
        .gaps = gaps, .inner = inner,
    };
    return oriel_layout_arrange(surfs, n, &p, area, out);
}

/* Total tiled area must never exceed the usable area (with gaps). */
static bool tiles_fit(const oriel_tile *t, size_t n, oriel_rect area, int gaps)
{
    int x0 = area.x + gaps, y0 = area.y + gaps;
    int x1 = area.x + area.w - gaps, y1 = area.y + area.h - gaps;
    for (size_t i = 0; i < n; i++) {
        if (!t[i].tiled) continue;
        if (t[i].rect.x < x0 || t[i].rect.y < y0 ||
            t[i].rect.x + t[i].rect.w > x1 ||
            t[i].rect.y + t[i].rect.h > y1)
            return false;
    }
    return true;
}

static void test_master_stack(void)
{
    oriel_tile t[8];
    oriel_rect area = { .x = 0, .y = 0, .w = 800, .h = 600 };

    /* One window: full area. */
    CHECK(run(ORIEL_LAYOUT_MASTER_STACK, 1, 0.55f, 1, 0, 0, t, area) == 1);
    CHECK(t[0].rect.w == 800 && t[0].rect.h == 600);

    /* Two: master left (55%), stack right. */
    CHECK(run(ORIEL_LAYOUT_MASTER_STACK, 2, 0.55f, 1, 0, 0, t, area) == 2);
    CHECK(t[0].rect.w == 440);   /* 800*0.55 */
    CHECK(t[1].rect.x == 440);
    CHECK(t[1].rect.w == 360);
    CHECK(t[0].rect.h == 600);
    CHECK(t[1].rect.h == 600);

    /* Three: master left, two stacked right. */
    CHECK(run(ORIEL_LAYOUT_MASTER_STACK, 3, 0.5f, 1, 0, 0, t, area) == 3);
    CHECK(t[1].rect.h == 300);
    CHECK(t[2].rect.y == 300);
    CHECK(t[1].rect.w == 400);

    /* Two masters. */
    CHECK(run(ORIEL_LAYOUT_MASTER_STACK, 4, 0.5f, 2, 0, 0, t, area) == 4);
    CHECK(t[0].rect.w == 400);
    CHECK(t[1].rect.y == 300);   /* second master below first */

    /* With gaps + inner gaps everything must stay in bounds. */
    CHECK(run(ORIEL_LAYOUT_MASTER_STACK, 3, 0.5f, 1, 8, 6, t, area) == 3);
    CHECK(tiles_fit(t, 3, area, 8));
    CHECK(t[0].rect.x == 8 && t[0].rect.y == 8);
}

static void test_columns_rows(void)
{
    oriel_tile t[8];
    oriel_rect area = { .x = 0, .y = 0, .w = 900, .h = 600 };

    CHECK(run(ORIEL_LAYOUT_COLUMNS, 3, 0.5f, 1, 0, 0, t, area) == 3);
    CHECK(t[0].rect.w == 300);
    CHECK(t[1].rect.x == 300);
    CHECK(t[2].rect.w == 300);   /* remainder goes to the last */
    CHECK(t[0].rect.h == 600);

    CHECK(run(ORIEL_LAYOUT_ROWS, 2, 0.5f, 1, 0, 0, t, area) == 2);
    CHECK(t[0].rect.h == 300);
    CHECK(t[1].rect.y == 300);
}

static void test_bsp(void)
{
    oriel_tile t[8];
    oriel_rect area = { .x = 0, .y = 0, .w = 800, .h = 600 };

    CHECK(run(ORIEL_LAYOUT_BSP, 1, 0, 1, 0, 0, t, area) == 1);
    CHECK(t[0].rect.w == 800 && t[0].rect.h == 600);

    CHECK(run(ORIEL_LAYOUT_BSP, 2, 0, 1, 0, 0, t, area) == 2);
    /* First split is along the longer axis (w=800 > h=600): vertical. */
    CHECK(t[0].rect.w == 400);
    CHECK(t[1].rect.x == 400);

    CHECK(run(ORIEL_LAYOUT_BSP, 4, 0, 1, 0, 0, t, area) == 4);
    CHECK(tiles_fit(t, 4, area, 0));

    /* Determinism. */
    oriel_tile t2[8];
    run(ORIEL_LAYOUT_BSP, 5, 0, 1, 0, 0, t, area);
    run(ORIEL_LAYOUT_BSP, 5, 0, 1, 0, 0, t2, area);
    CHECK(memcmp(t, t2, sizeof(oriel_tile) * 5) == 0);
}

static void test_fibonacci(void)
{
    oriel_tile t[8];
    oriel_rect area = { .x = 0, .y = 0, .w = 1000, .h = 600 };

    CHECK(run(ORIEL_LAYOUT_FIBONACCI, 3, 0, 1, 0, 0, t, area) == 3);
    CHECK(tiles_fit(t, 3, area, 0));
    /* The first slice is 8/13 of the height (fib ratio, horizontal split at depth 0). */
    CHECK(t[0].rect.h == 600 * 8 / 13);

    CHECK(run(ORIEL_LAYOUT_FIBONACCI, 6, 0, 1, 0, 0, t, area) == 6);
    CHECK(tiles_fit(t, 6, area, 0));
}

static void test_floating(void)
{
    oriel_layout_surf surfs[2];
    oriel_tile t[2];
    oriel_rect area = { .x = 0, .y = 0, .w = 800, .h = 600 };

    memset(surfs, 0, sizeof(surfs));
    surfs[0].id = 1;
    surfs[0].cur = (oriel_rect){ .x = 11, .y = 22, .w = 111, .h = 222 };
    surfs[0].floating = true;
    surfs[1].id = 2;
    surfs[1].floating = true;
    surfs[1].cur = (oriel_rect){ .x = 5, .y = 6, .w = 7, .h = 8 };

    oriel_layout_params p = { .kind = ORIEL_LAYOUT_MASTER_STACK, .mfact = 0.55f,
                             .nmaster = 1, .gaps = 0, .inner = 0 };
    CHECK(oriel_layout_arrange(surfs, 2, &p, area, t) == 2);
    CHECK(!t[0].tiled && t[0].rect.x == 11 && t[0].rect.h == 222);
    CHECK(!t[1].tiled && t[1].rect.y == 6);
}

static void test_hints(void)
{
    oriel_hint h = { 0 };
    h.has_min = true; h.min_w = 200; h.min_h = 100;
    oriel_rect r = { .x = 0, .y = 0, .w = 50, .h = 20 };
    r = oriel_hint_apply(&h, r);
    CHECK(r.w == 200 && r.h == 100);

    h.has_max = true; h.max_w = 300; h.max_h = 150;
    r = (oriel_rect){ .x = 0, .y = 0, .w = 900, .h = 800 };
    r = oriel_hint_apply(&h, r);
    CHECK(r.w == 300 && r.h == 150);

    /* increments snap to base + k*inc */
    oriel_hint hi = { 0 };
    hi.has_inc = true; hi.inc_w = 10; hi.inc_h = 20;
    hi.has_base = true; hi.base_w = 50; hi.base_h = 40;
    r = (oriel_rect){ .x = 0, .y = 0, .w = 117, .h = 109 };
    r = oriel_hint_apply(&hi, r);
    CHECK(r.w == 110);   /* 50 + (117-50)/10*10 */
    CHECK(r.h == 100);   /* 40 + (109-40)/20*20 */

    /* ICCCM 4.1.2.3 PAspect: the granted width stays, the height
     * moves INTO the [min,max] ratio range. */
    oriel_hint ha = { 0 };
    ha.has_aspect = true;
    ha.asp_min_num = 2; ha.asp_min_den = 1;    /* w/h >= 2  */
    ha.asp_max_num = 2; ha.asp_max_den = 1;    /* w/h <= 2  */
    r = (oriel_rect){ .x = 5, .y = 5, .w = 400, .h = 300 };
    r = oriel_hint_apply(&ha, r);
    CHECK(r.w == 400 && r.h == 200);           /* shrunk to 2:1 */
    r = (oriel_rect){ .x = 5, .y = 5, .w = 400, .h = 100 };
    r = oriel_hint_apply(&ha, r);
    CHECK(r.w == 400 && r.h == 200);           /* grown back up */
    /* a range, not a single ratio: 3:2..16:9 keeps 400x260 */
    ha.asp_min_num = 3;  ha.asp_min_den = 2;
    ha.asp_max_num = 16; ha.asp_max_den = 9;
    r = (oriel_rect){ .x = 5, .y = 5, .w = 400, .h = 260 };
    r = oriel_hint_apply(&ha, r);
    CHECK(r.w == 400 && r.h == 260);           /* inside: untouched */
    r = (oriel_rect){ .x = 5, .y = 5, .w = 400, .h = 400 };
    r = oriel_hint_apply(&ha, r);
    CHECK(r.w == 400 && r.h == 266);           /* below 3:2: pulled up
                                                 * (floor 800/3) */

    /* ICCCM 4.1.2.3 PWinGravity: a max-shrunk window anchors
     * inside its tile per the gravity. */
    oriel_hint hg = { 0 };
    hg.has_max = true; hg.max_w = 100; hg.max_h = 50;
    oriel_rect tr = { .x = 10, .y = 20, .w = 200, .h = 100 };
    hg.win_gravity = 5; hg.has_gravity = true;         /* Center */
    r = oriel_hint_apply(&hg, tr);
    CHECK(r.w == 100 && r.h == 50);
    CHECK(r.x == 10 + 50 && r.y == 20 + 25);           /* centered */
    hg.win_gravity = 9;                                /* SouthEast */
    r = oriel_hint_apply(&hg, tr);
    CHECK(r.x == 10 + 100 && r.y == 20 + 50);          /* bottom-right */
    hg.win_gravity = 2;                                /* North */
    r = oriel_hint_apply(&hg, tr);
    CHECK(r.x == 10 + 50 && r.y == 20);                /* top-centered */
    hg.has_gravity = false;                            /* default NW */
    r = oriel_hint_apply(&hg, tr);
    CHECK(r.x == 10 && r.y == 20);                     /* top-left kept */

    /* layout applies hints to tiles */
    oriel_layout_surf surfs[2];
    oriel_tile t[2];
    memset(surfs, 0, sizeof(surfs));
    surfs[0].id = 1;
    surfs[0].floating = false;
    surfs[0].hint.has_min = true;
    surfs[0].hint.min_w = 700;
    surfs[0].hint.min_h = 500;
    surfs[1].id = 2;
    surfs[1].floating = false;
    oriel_layout_params p = { .kind = ORIEL_LAYOUT_COLUMNS, .mfact = 0.5f,
                             .nmaster = 1, .gaps = 0, .inner = 0 };
    oriel_rect area = { .x = 0, .y = 0, .w = 800, .h = 600 };
    oriel_layout_arrange(surfs, 2, &p, area, t);
    CHECK(t[0].rect.w == 700);   /* clamped up from 400 */
}

static void test_params(void)
{
    oriel_layout_params p = { .kind = ORIEL_LAYOUT_MASTER_STACK,
                              .mfact = 0.5f, .nmaster = 1, .gaps = 0, .inner = 0 };
    oriel_layout_set_mfact(&p, 0.99f);
    CHECK(p.mfact == 0.95f);
    oriel_layout_set_mfact(&p, 0.01f);
    CHECK(p.mfact == 0.05f);
    oriel_layout_set_nmaster(&p, 0);
    CHECK(p.nmaster == 1);
    oriel_layout_cycle_kind(&p);
    CHECK(p.kind == ORIEL_LAYOUT_BSP);
    for (int i = 0; i < 10; i++)
        oriel_layout_cycle_kind(&p);
    CHECK(p.kind != ORIEL_LAYOUT_FLOATING);   /* never lands on floating */

    CHECK(strcmp(oriel_layout_name(ORIEL_LAYOUT_MASTER_STACK), "Master Stack") == 0);
    CHECK(strcmp(oriel_layout_name(ORIEL_LAYOUT_BSP), "BSP") == 0);
}

int main(void)
{
    oriel_init();
    test_master_stack();
    test_columns_rows();
    test_bsp();
    test_fibonacci();
    test_floating();
    test_hints();
    test_params();
    oriel_fini();
    printf("test_layout: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
