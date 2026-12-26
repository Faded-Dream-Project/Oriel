/* Tiny open-addressing hash map (power-of-two, linear probing, tombstones).
 * Used for window-table lookups, keybinding tables, config symbol tables.
 */
#ifndef ORIEL_MAP_H
#define ORIEL_MAP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct oriel_map oriel_map;

/* Create a map; key_type selects the key domain: */
typedef enum {
    ORIEL_MAP_U64 = 0,  /* uint64_t keys  (window ids, atom names hash) */
    ORIEL_MAP_STR,      /* const char* keys (owned copies, djb2 hash) */
} oriel_map_key_t;

oriel_map *oriel_map_new(oriel_map_key_t kt);
/* Free the map itself; key/value lifetimes stay with the caller. */
void       oriel_map_free(oriel_map *m);

/* Insert or replace.  For STR maps the key string is copied. */
void  oriel_map_set(oriel_map *m, uint64_t ukey, const char *skey, void *val);
/* Lookup; returns NULL when absent. */
void *oriel_map_get(const oriel_map *m, uint64_t ukey, const char *skey);
/* Remove; returns the stored value or NULL if absent. */
void *oriel_map_del(oriel_map *m, uint64_t ukey, const char *skey);
/* Number of live entries. */
size_t oriel_map_len(const oriel_map *m);

/* Iterate all live entries.  pos points to a cursor opaque to the caller
 * (start with *pos = 0); returns NULL when iteration is done.
 * For U64 maps *skey is set to the key; for STR maps *ukey is the hash. */
void *oriel_map_next(const oriel_map *m, size_t *pos,
                     uint64_t *ukey, const char **skey);

/* Convenience wrappers. */
#define oriel_map_set_u64(m, k, v)      oriel_map_set((m), (k), NULL, (v))
#define oriel_map_get_u64(m, k)          oriel_map_get((m), (k), NULL)
#define oriel_map_del_u64(m, k)          oriel_map_del((m), (k), NULL)
#define oriel_map_set_str(m, k, v)       oriel_map_set((m), 0, (k), (v))
#define oriel_map_get_str(m, k)          oriel_map_get((m), 0, (k))
#define oriel_map_del_str(m, k)          oriel_map_del((m), 0, (k))

#ifdef __cplusplus
}
#endif

#endif
