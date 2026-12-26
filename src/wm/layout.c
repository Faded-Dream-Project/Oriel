/* Tiling layout engine — see include/oriel/layout.h.
 *
 * Pure geometry: given N surfaces and an output area, produce N tiles.
 * Everything is integer math; gaps and size-hints are honored exactly.
 * The same code paths run in the unit tests and on the live X11 backend.
 */
#include "oriel/layout.h"

#include <string.h>

#include "oriel/util.h"
#include "oriel/log.h"

/* Fixed-size scratch arrays: layouts are per-output, and a single output
 * realistically never shows more than 64 tiles.  Guarded in compute. */

const char *oriel_layout_name(oriel_layout_kind k)
{
    switch (k) {
    case ORIEL_LAYOUT_FLOATING:    return "Floating";
    case ORIEL_LAYOUT_MASTER_STACK: return "Master Stack";
    case ORIEL_LAYOUT_BSP:        return "BSP";
    case ORIEL_LAYOUT_COLUMNS:     return "Columns";
    case ORIEL_LAYOUT_ROWS:        return "Rows";
    case ORIEL_LAYOUT_FIBONACCI:   return "Fibonacci";
    default:                       return "Unknown";
    }
}

/* ---- size hints ----------------------------------------------------------- */

oriel_rect oriel_hint_apply(const oriel_hint *h, oriel_rect r)
{
    if (!h)
        return r;
    oriel_rect tile = r;   /* the unconstrained rect: gravity anchors
                            * the clamped window inside it */
    /* Program increments first, then base/extent, then clamp, then
     * aspect, then gravity anchoring. */
    if (h->has_inc && (h->inc_w > 0 || h->inc_h > 0)) {
        if (h->inc_w > 0) {
            int32_t base = h->has_base ? h->base_w : 0;
            r.w = base + (r.w - base) / h->inc_w * h->inc_w;
        }
        if (h->inc_h > 0) {
            int32_t base = h->has_base ? h->base_h : 0;
            r.h = base + (r.h - base) / h->inc_h * h->inc_h;
        }
    }
    if (h->has_min) {
        if (h->min_w > 0) r.w = ORIEL_MAX(r.w, h->min_w);
        if (h->min_h > 0) r.h = ORIEL_MAX(r.h, h->min_h);
    }
    if (h->has_max) {
        if (h->max_w > 0) r.w = ORIEL_MIN(r.w, h->max_w);
        if (h->max_h > 0) r.h = ORIEL_MIN(r.h, h->max_h);
    }
    /* ICCCM 4.1.2.3 PAspect: min_aspect <= w/h <= max_aspect (the
     * fractions are inclusive; aspect num/den means w/h).  Keep the
     * width the tiler granted and move the HEIGHT into range:
     * too tall (w/h < min)  -> h = floor(w * min_den / min_num)
     * too flat (w/h > max)  -> h = ceil (w * max_den / max_num)
     * so rounding can never re-violate the boundary it fixes. */
    if (h->has_aspect && h->asp_min_num > 0 && h->asp_max_num > 0 &&
        h->asp_min_den > 0 && h->asp_max_den > 0 && r.w > 0) {
        if ((int64_t)r.w * h->asp_min_den < (int64_t)r.h * h->asp_min_num)
            r.h = (int32_t)(((int64_t)r.w * h->asp_min_den) /
                            h->asp_min_num);
        else if ((int64_t)r.w * h->asp_max_den > (int64_t)r.h * h->asp_max_num)
            r.h = (int32_t)(((int64_t)r.w * h->asp_max_den +
                             h->asp_max_num - 1) / h->asp_max_num);
    }
    if (r.w < 1) r.w = 1;
    if (r.h < 1) r.h = 1;
    /* ICCCM 4.1.2.3 PWinGravity: the hints shrank the window inside
     * its tile -- anchor it there per the gravity.  Numbers are the
     * ICCCM/X values: 1 NW, 2 N, 3 NE, 4 W, 5 C, 6 E, 7 SW, 8 S,
     * 9 SE.  Default (no hint): NW, the pre-gravity behavior. */
    if (h->has_gravity && h->win_gravity >= 1 && h->win_gravity <= 9) {
        int32_t dx = tile.w - r.w;   /* >= 0 unless a min grew it */
        int32_t dy = tile.h - r.h;
        if (dx < 0) dx = 0;
        if (dy < 0) dy = 0;
        switch (h->win_gravity) {
        case 1: break;                                   /* NW */
        case 2: r.x += dx / 2;                break;      /* N  */
        case 3: r.x += dx;                    break;      /* NE */
        case 4: r.y += dy / 2;                break;      /* W  */
        case 5: r.x += dx / 2; r.y += dy / 2; break;      /* C  */
        case 6: r.x += dx;     r.y += dy / 2; break;      /* E  */
        case 7: r.y += dy;                    break;      /* SW */
        case 8: r.x += dx / 2; r.y += dy;     break;      /* S  */
        case 9: r.x += dx;     r.y += dy;     break;      /* SE */
        }
    }
    return r;
}

/* ---- area math helpers ------------------------------------------------------ */

/* Subtract gaps: the tiling area is inset by 'gaps' on all sides. */
static oriel_rect inset_area(oriel_rect a, int gaps)
{
    a.x += gaps;
    a.y += gaps;
    a.w -= 2 * gaps;
    a.h -= 2 * gaps;
    if (a.w < 1) a.w = 1;
    if (a.h < 1) a.h = 1;
    return a;
}

/* ---- master-stack (dwm-style) ------------------------------------------------ */

static size_t layout_master_stack(const oriel_layout_input *in, oriel_tile *out,
                                  oriel_rect area)
{
    size_t n = in->n;
    const oriel_layout_params *p = &in->params;

    if (n == 0)
        return 0;

    int inner = p->inner;
    int mfact_px = (int)((float)area.w * p->mfact);

    if (n <= (size_t)(p->nmaster > 0 ? p->nmaster : 1)) {
        /* All windows are masters: stacked vertically. */
        int each = (area.h - (int)(n - 1) * inner) / (int)n;
        int y = area.y;
        for (size_t i = 0; i < n; i++) {
            out[i].rect.x = area.x;
            out[i].rect.y = y;
            out[i].rect.w = area.w;
            out[i].rect.h = each;
            out[i].tiled = true;
            y += each + inner;
        }
        return n;
    }

    /* Masters: nmaster windows on the left (mfact of width). */
    int nm = ORIEL_MAX(1, p->nmaster);
    int mstack_w = mfact_px - inner / 2;
    int each_m = (area.h - (nm - 1) * inner) / nm;
    int y = area.y;
    for (int i = 0; i < nm; i++) {
        out[i].rect.x = area.x;
        out[i].rect.y = y;
        out[i].rect.w = mstack_w;
        out[i].rect.h = each_m;
        out[i].tiled = true;
        y += each_m + inner;
    }

    /* Stack: (n - nm) windows on the right. */
    size_t ns = n - (size_t)nm;
    int sx = area.x + mfact_px + inner;
    int sw = area.w - mfact_px - inner;
    if (sw < 1) sw = 1;
    int each_s = (area.h - (int)(ns - 1) * inner) / (int)ns;
    y = area.y;
    for (size_t i = 0; i < ns; i++) {
        out[(size_t)nm + i].rect.x = sx;
        out[(size_t)nm + i].rect.y = y;
        out[(size_t)nm + i].rect.w = sw;
        out[(size_t)nm + i].rect.h = each_s;
        out[(size_t)nm + i].tiled = true;
        y += each_s + inner;
    }
    return n;
}

/* ---- BSP --------------------------------------------------------------------- */

void oriel_layout_bsp_split(oriel_rect in, bool horizontal, oriel_rect *a, oriel_rect *b)
{
    if (horizontal) {
        int half = in.h / 2;
        a->x = in.x; a->y = in.y; a->w = in.w; a->h = half;
        b->x = in.x; b->y = in.y + half; b->w = in.w; b->h = in.h - half;
    } else {
        int half = in.w / 2;
        a->x = in.x; a->y = in.y; a->w = half; a->h = in.h;
        b->x = in.x + half; b->y = in.y; b->w = in.w - half; b->h = in.h;
    }
}

static size_t layout_bsp(const oriel_layout_input *in, oriel_tile *out, oriel_rect area)
{
    /* Classic "even" BSP: repeatedly split the largest remaining leaf,
     * alternating orientation.  Deterministic, balanced, testable. */
    size_t n = in->n;
    if (n == 0) return 0;
    if (n == 1) {
        out[0].rect = area;
        out[0].tiled = true;
        return 1;
    }

    /* Fixed-limit removal: [ORIEL_LAYOUT_MAX_TILED] stack array; with
     * the compute-level cap gone this was an overflow for n > 64. */
    oriel_rect *leaves = calloc(n, sizeof(*leaves));
    if (!leaves)
        return 0;   /* allocation failure: no tiles this round */
    size_t nleaves = 1;
    leaves[0] = area;

    while (nleaves < n) {
        /* find the largest-area leaf (ties: lowest index) */
        size_t best = 0;
        long best_area = -1;
        for (size_t i = 0; i < nleaves; i++) {
            long a2 = (long)leaves[i].w * leaves[i].h;
            if (a2 > best_area) {
                best_area = a2;
                best = i;
            }
        }
        oriel_rect a, b;
        bool horizontal = leaves[best].w < leaves[best].h; /* split along the longer axis */
        oriel_layout_bsp_split(leaves[best], horizontal, &a, &b);
        /* replace leaf[best] with a; append b */
        leaves[best] = a;
        leaves[nleaves++] = b;
    }

    /* keep insertion order == window order by reversing the split sequence:
     * simplest deterministic mapping: assign leaf i to window i. */
    for (size_t i = 0; i < n; i++) {
        out[i].rect = leaves[i];
        out[i].tiled = true;
    }
    free(leaves);
    return n;
}

/* ---- columns / rows ----------------------------------------------------------- */

static size_t layout_columns(const oriel_layout_input *in, oriel_tile *out, oriel_rect area)
{
    size_t n = in->n;
    if (n == 0) return 0;
    int inner = in->params.inner;
    int each = (area.w - (int)(n - 1) * inner) / (int)n;
    int x = area.x;
    for (size_t i = 0; i < n; i++) {
        out[i].rect.x = x;
        out[i].rect.y = area.y;
        out[i].rect.w = each;
        out[i].rect.h = area.h;
        out[i].tiled = true;
        x += each + inner;
    }
    return n;
}

static size_t layout_rows(const oriel_layout_input *in, oriel_tile *out, oriel_rect area)
{
    size_t n = in->n;
    if (n == 0) return 0;
    int inner = in->params.inner;
    int each = (area.h - (int)(n - 1) * inner) / (int)n;
    int y = area.y;
    for (size_t i = 0; i < n; i++) {
        out[i].rect.x = area.x;
        out[i].rect.y = y;
        out[i].rect.w = area.w;
        out[i].rect.h = each;
        out[i].tiled = true;
        y += each + inner;
    }
    return n;
}

/* ---- fibonacci ------------------------------------------------------------------ */

void oriel_layout_fib_split(oriel_rect in, int depth, oriel_rect *a, oriel_rect *b)
{
    /* Alternate orientation each level; 'a' takes the golden-ish half. */
    bool horizontal = depth % 2 == 0;
    if (horizontal) {
        int ha = in.h * 8 / 13;   /* fibonacci-ish ratio, deterministic */
        a->x = in.x; a->y = in.y; a->w = in.w; a->h = ha;
        b->x = in.x; b->y = in.y + ha; b->w = in.w; b->h = in.h - ha;
    } else {
        int wa = in.w * 8 / 13;
        a->x = in.x; a->y = in.y; a->w = wa; a->h = in.h;
        b->x = in.x + wa; b->y = in.y; b->w = in.w - wa; b->h = in.h;
    }
}

static size_t layout_fibonacci(const oriel_layout_input *in, oriel_tile *out, oriel_rect area)
{
    /* Recursively carve the remaining space: window i gets a fib-slice,
     * window i+1.. live in the rest. */
    size_t n = in->n;
    oriel_rect rest = area;
    for (size_t i = 0; i < n; i++) {
        if (i == n - 1) {
            out[i].rect = rest;
            out[i].tiled = true;
            break;
        }
        oriel_rect a, b;
        oriel_layout_fib_split(rest, (int)i, &a, &b);
        out[i].rect = a;
        out[i].tiled = true;
        rest = b;
    }
    return n;
}

/* ---- entry points --------------------------------------------------------------- */

size_t oriel_layout_compute(const oriel_layout_input *in, oriel_tile *out_tiles)
{
    if (!in || !out_tiles || in->n == 0)
        return 0;

    /* Define every byte of the output: field-by-field writes leave
     * struct padding holding caller stack garbage, which makes tiles
     * non-comparable (memcmp) and non-reproducible across calls. */
    memset(out_tiles, 0, in->n * sizeof(*out_tiles));

    oriel_rect area = inset_area(in->area, in->params.gaps);

    /* Floating surfaces keep their current geometry. */
    size_t ntiled = 0;
    for (size_t i = 0; i < in->n; i++) {
        if (in->surfs[i].floating) {
            out_tiles[i].rect = in->surfs[i].cur;
            out_tiles[i].tiled = false;
        } else {
            ntiled++;
        }
    }

    if (ntiled == 0)
        return in->n;

    /* Layout only the tiled ones, in order, then map tiles back so
     * floating windows don't leave holes in the grid.
     * Fixed-limit removal (API.md §1.4: "the 65th tiled window is
     * skipped by the arrange loop"): these were [ORIEL_LAYOUT_MAX_TILED]
     * stack arrays with a first-64-only degradation.  They are sized
     * to the real tiled count now. */
    oriel_layout_surf *tiled = calloc(ntiled, sizeof(*tiled));
    size_t *tiled_of = calloc(ntiled, sizeof(*tiled_of));
    oriel_tile *tiles = calloc(ntiled, sizeof(*tiles));
    if (!tiled || !tiled_of || !tiles) {
        /* Allocation failure, reported: no tiles this round. */
        oriel_warn("layout: out of memory arranging %zu surfaces", ntiled);
        free(tiled);
        free(tiled_of);
        free(tiles);
        return 0;
    }

    size_t k = 0;
    for (size_t i = 0; i < in->n && k < ntiled; i++) {
        if (!in->surfs[i].floating) {
            tiled[k] = in->surfs[i];
            tiled_of[k] = i;
            k++;
        }
    }

    oriel_layout_input tin = {
        .surfs = tiled,
        .n = ntiled,
        .params = in->params,
        .area = area,
    };

    size_t done = 0;
    switch (in->params.kind) {
    case ORIEL_LAYOUT_FLOATING:
        for (size_t i = 0; i < ntiled; i++) {
            tiles[i].rect = tiled[i].cur;
            tiles[i].tiled = false;
        }
        done = ntiled;
        break;
    case ORIEL_LAYOUT_MASTER_STACK:
        done = layout_master_stack(&tin, tiles, area);
        break;
    case ORIEL_LAYOUT_BSP:
        done = layout_bsp(&tin, tiles, area);
        break;
    case ORIEL_LAYOUT_COLUMNS:
        done = layout_columns(&tin, tiles, area);
        break;
    case ORIEL_LAYOUT_ROWS:
        done = layout_rows(&tin, tiles, area);
        break;
    case ORIEL_LAYOUT_FIBONACCI:
        done = layout_fibonacci(&tin, tiles, area);
        break;
    default:
        done = layout_master_stack(&tin, tiles, area);
        break;
    }

    /* Apply size hints and write back through the index map. */
    for (size_t j = 0; j < done; j++) {
        oriel_rect r = oriel_hint_apply(&tiled[j].hint, tiles[j].rect);
        out_tiles[tiled_of[j]].rect = r;
        out_tiles[tiled_of[j]].tiled = tiles[j].tiled;
    }
    free(tiled);
    free(tiled_of);
    free(tiles);

    return in->n;
}

size_t oriel_layout_arrange(oriel_layout_surf *surfs, size_t n,
                            const oriel_layout_params *params,
                            oriel_rect area,
                            oriel_tile *out_tiles)
{
    oriel_layout_input in = {
        .surfs = surfs,
        .n = n,
        .params = *params,
        .area = area,
    };
    return oriel_layout_compute(&in, out_tiles);
}

/* §7: the built-ins exposed as oriel_layout_impl (one wrapper each;
 * the classic compute() contract needs all n tiles at once, so the
 * two-phase "needed" phase answers n). */
static size_t builtin_arrange(oriel_layout_surf *surfs, size_t n,
                              const oriel_layout_params *p,
                              oriel_rect area, oriel_tile *tiles,
                              size_t max_tiles)
{
    if (!tiles || max_tiles < n)
        return n;   /* phase 1: the classic engine always writes n */
    return oriel_layout_arrange(surfs, n, p, area, tiles);
}

#define BUILTIN_IMPL(sym, str, k_) \
static oriel_layout_params sym##_kind_of(const oriel_layout_params *p) { \
    oriel_layout_params q = *p; q.kind = (k_); return q; } \
static size_t sym##_arrange(oriel_layout_surf *s, size_t n, \
                            const oriel_layout_params *p, oriel_rect a, \
                            oriel_tile *t, size_t mt) { \
    oriel_layout_params q = sym##_kind_of(p); \
    return builtin_arrange(s, n, &q, a, t, mt); } \
const oriel_layout_impl sym = { .name = str, .arrange = sym##_arrange };

BUILTIN_IMPL(oriel_layout_master_stack, "master-stack", ORIEL_LAYOUT_MASTER_STACK)
BUILTIN_IMPL(oriel_layout_bsp,           "bsp",           ORIEL_LAYOUT_BSP)
BUILTIN_IMPL(oriel_layout_columns,       "columns",       ORIEL_LAYOUT_COLUMNS)
BUILTIN_IMPL(oriel_layout_rows,          "rows",          ORIEL_LAYOUT_ROWS)
BUILTIN_IMPL(oriel_layout_fibonacci,     "fibonacci",     ORIEL_LAYOUT_FIBONACCI)
BUILTIN_IMPL(oriel_layout_floating,      "floating",      ORIEL_LAYOUT_FLOATING)

const oriel_layout_impl *oriel_layout_builtin(const char *name)
{
    static const oriel_layout_impl *all[] = {
        &oriel_layout_master_stack, &oriel_layout_bsp, &oriel_layout_columns,
        &oriel_layout_rows, &oriel_layout_fibonacci, &oriel_layout_floating,
    };
    if (!name) return NULL;
    for (size_t i = 0; i < ORIEL_ARRAY_LEN(all); i++)
        if (strcmp(all[i]->name, name) == 0)
            return all[i];
    return NULL;
}

/* ---- interactive params ---------------------------------------------------------- */

void oriel_layout_set_mfact(oriel_layout_params *p, float mfact)
{
    if (p) p->mfact = ORIEL_CLAMP(mfact, 0.05f, 0.95f);
}

void oriel_layout_set_nmaster(oriel_layout_params *p, int nmaster)
{
    if (p) p->nmaster = ORIEL_CLAMP(nmaster, 1, 16);
}

void oriel_layout_cycle_kind(oriel_layout_params *p)
{
    if (!p) return;
    /* Skip FLOATING in the cycle: it is usually reachable via a toggle. */
    p->kind = (oriel_layout_kind)((p->kind + 1) % ORIEL_LAYOUT_COUNT);
    if (p->kind == ORIEL_LAYOUT_FLOATING)
        p->kind = ORIEL_LAYOUT_MASTER_STACK;
}
