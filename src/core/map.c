/* Open-addressing hash map — see include/oriel/map.h.
 *
 * Power-of-two capacity, linear probing, tombstones on delete.  This
 * shape is chosen over chaining for cache behavior: a lookup touches
 * one contiguous array instead of chasing malloc'ed next-pointers, and
 * the steady state (window table at a few hundred entries) never
 * rehashes.  Deletion uses tombstones rather than backshift so probe
 * sequences of surviving keys never break.
 *
 * Both key domains (u64, string) share one table code; STR keys are
 * owned copies freed with the map, hashed with djb2.
 */
#include "oriel/map.h"

#include <stdlib.h>
#include <string.h>

#include "oriel/util.h"

typedef struct entry {
    uint64_t    key;    /* u64 key, or djb2 hash for STR maps */
    char       *skey;   /* owned copy (STR maps), NULL for U64 */
    void       *val;
    bool        used;
    bool        dead;   /* tombstone: was used, since deleted */
} entry;

struct oriel_map {
    oriel_map_key_t kt;
    entry          *tab;    /* capacity is always a power of two */
    size_t          cap;    /* slots allocated */
    size_t          n;      /* live entries */
    size_t          dead;   /* tombstones (used, deleted) */
};

/* Load factor ceiling; growth rehashes at 2/3 full (live + tombstones). */
#define LOAD_NUM 2
#define LOAD_DEN 3

static uint64_t hash_str(const char *s)
{
    /* djb2: trivially stable across processes (unlike pointer hashes),
     * good enough for config symbol tables and atom-name lookups. */
    uint64_t h = 5381;
    while (*s)
        h = (h << 5) + h + (unsigned char)*s++;
    return h;
}

static uint64_t key_hash(oriel_map_key_t kt, uint64_t ukey, const char *skey)
{
    return kt == ORIEL_MAP_STR ? hash_str(skey) : ukey;
}

oriel_map *oriel_map_new(oriel_map_key_t kt)
{
    oriel_map *m = oriel_xcalloc(1, sizeof(*m));
    m->kt = kt;
    m->cap = 16;
    m->tab = oriel_xcalloc(m->cap, sizeof(entry));
    return m;
}

void oriel_map_free(oriel_map *m)
{
    if (!m) return;
    if (m->kt == ORIEL_MAP_STR) {
        for (size_t i = 0; i < m->cap; i++)
            free(m->tab[i].skey);
    }
    free(m->tab);
    free(m);
}

/* First slot that could hold the key: live match, tombstone reuse or
 * the first never-used hole (insert stops at the hole, lookups stop at
 * the hole because a missing key can't sit past an empty slot). */
static size_t probe_start(const oriel_map *m, uint64_t h)
{
    return (size_t)(h & (m->cap - 1));
}

void oriel_map_set(oriel_map *m, uint64_t ukey, const char *skey, void *val)
{
    if (!m) return;
    uint64_t h = key_hash(m->kt, ukey, skey);

    /* Rehash when pressure (live + tombstones) passes the load ceiling.
     * The check must count tombstones: they occupy slots too, and a table
     * whose every slot is used has no hole for a probe to stop at — the
     * loops in set/get/del then spin forever.  Grow when live entries are
     * the pressure; otherwise rebuild at the same capacity, which simply
     * drops the tombstones. */
    if (m->n + m->dead + 1 > m->cap * LOAD_NUM / LOAD_DEN) {
        size_t ncap = (m->n + 1 > m->cap * LOAD_NUM / LOAD_DEN)
                      ? m->cap * 2 : m->cap;
        entry *nt = oriel_xcalloc(ncap, sizeof(entry));
        for (size_t i = 0; i < m->cap; i++) {
            if (!m->tab[i].used || m->tab[i].dead) continue;
            size_t j = (size_t)(m->tab[i].key & (ncap - 1));
            while (nt[j].used) j = (j + 1) & (ncap - 1);
            nt[j] = m->tab[i];
        }
        free(m->tab);
        m->tab = nt;
        m->cap = ncap;
        m->dead = 0;
    }

    size_t i = probe_start(m, h);
    size_t tomb = SIZE_MAX;
    for (;;) {
        entry *e = &m->tab[i];
        if (!e->used) {
            /* fresh hole: reuse an earlier tombstone if we passed one */
            if (tomb != SIZE_MAX) {
                e = &m->tab[tomb];
                m->dead--;
            }
            e->used = true;
            e->dead = false;
            e->key = h;
            e->skey = (m->kt == ORIEL_MAP_STR) ? oriel_xstrdup(skey) : NULL;
            e->val = val;
            m->n++;
            return;
        }
        if (e->dead) {
            if (tomb == SIZE_MAX) tomb = i;
        } else if (e->key == h &&
                   (m->kt == ORIEL_MAP_U64 || strcmp(e->skey, skey) == 0)) {
            /* replace: keep the original key copy, swap the value */
            e->val = val;
            return;
        }
        i = (i + 1) & (m->cap - 1);
    }
}

void *oriel_map_get(const oriel_map *m, uint64_t ukey, const char *skey)
{
    if (!m) return NULL;
    uint64_t h = key_hash(m->kt, ukey, skey);
    size_t i = probe_start(m, h);
    for (;;) {
        const entry *e = &m->tab[i];
        if (!e->used)
            return NULL;   /* past the last ever-used slot: absent */
        if (!e->dead && e->key == h &&
            (m->kt == ORIEL_MAP_U64 || strcmp(e->skey, skey) == 0))
            return e->val;
        i = (i + 1) & (m->cap - 1);
    }
}

void *oriel_map_del(oriel_map *m, uint64_t ukey, const char *skey)
{
    if (!m) return NULL;
    uint64_t h = key_hash(m->kt, ukey, skey);
    size_t i = probe_start(m, h);
    for (;;) {
        entry *e = &m->tab[i];
        if (!e->used)
            return NULL;
        if (!e->dead && e->key == h &&
            (m->kt == ORIEL_MAP_U64 || strcmp(e->skey, skey) == 0)) {
            void *old = e->val;
            if (m->kt == ORIEL_MAP_STR) {
                free(e->skey);
                e->skey = NULL;
            }
            e->dead = true;   /* tombstone: probe chains stay intact */
            e->val = NULL;
            m->n--;
            m->dead++;
            return old;
        }
        i = (i + 1) & (m->cap - 1);
    }
}

size_t oriel_map_len(const oriel_map *m)
{
    return m ? m->n : 0;
}

void *oriel_map_next(const oriel_map *m, size_t *pos,
                     uint64_t *ukey, const char **skey)
{
    if (!m || !pos) return NULL;
    while (*pos < m->cap) {
        const entry *e = &m->tab[(*pos)++];
        if (e->used && !e->dead) {
            if (ukey) {
                if (m->kt == ORIEL_MAP_STR)
                    *ukey = e->key;   /* the hash, per the header docs */
                else
                    *ukey = e->key;
            }
            if (skey) *skey = e->skey;
            return e->val;
        }
    }
    return NULL;
}
