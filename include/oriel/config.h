/* Configuration — a tiny line-based key=value parser with sections,
 * arrays, colors, hotkeys — enough for a WM/DE config without pulling in
 * any external parser.  Grammar:
 *
 *   # comment
 *   [section]            ; optional grouping, prepended to keys as "section."
 *   key = value          ; scalars
 *   key = a b c          ; arrays (space separated)
 *   key = #rrggbb        ; colors
 *   Mod4+Return = exec alacritty   ; hotkey bindings (value split at first space)
 *
 * Values are strings; typed getters convert on demand.  Unknown keys are
 * kept and can be queried by the application (per-app config semantics).
 */
#ifndef ORIEL_CONFIG_H
#define ORIEL_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "oriel/buffer.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct oriel_config oriel_config;

oriel_config *oriel_config_new(void);
/* Free the config table (entries included; values were copied on set). */
void oriel_config_destroy(oriel_config *c);

/* Load and parse.  Returns true if the file could be read (syntax errors
 * are logged and skipped, never fatal). */
bool oriel_config_load_file(oriel_config *c, const char *path);
/* Merge (without wiping) a second file on top (user over defaults). */
bool oriel_config_load_merge(oriel_config *c, const char *path);

/* Programmatic access.  Returns NULL when the key is absent. */
const char *oriel_config_get(const oriel_config *c, const char *key);
/* With default. */
const char *oriel_config_get_or(const oriel_config *c, const char *key,
                                const char *def);
/* Typed getters (def returned when missing/invalid). */
int32_t      oriel_config_get_int(const oriel_config *c, const char *key, int32_t def);
/* Look up a bool entry; on a miss returns false and sets *ok (when ok != NULL) to false. */
bool         oriel_config_get_bool(const oriel_config *c, const char *key, bool def);
/* Look up a float entry; on a miss returns 0 and sets *ok (when ok != NULL) to false. */
float        oriel_config_get_float(const oriel_config *c, const char *key, float def);
/* Color as 0xRRGGBBAA (parses #rrggbb[aa]). */
uint32_t     oriel_config_get_color(const oriel_config *c, const char *key, uint32_t def);

/* Iterate all keys (including unknown ones).  *pos starts at 0.
 * Returns key pointer (owned by config) and stores value in *val. */
const char *oriel_config_next(const oriel_config *c, size_t *pos, const char **val);

/* Explicit set (for defaults and tests). */
void oriel_config_set(oriel_config *c, const char *key, const char *val);

/* Hotkey bindings: "Mod4+Return" -> "exec alacritty" style entries.
 * The parser stores them as ordinary keys; these helpers split them. */

typedef struct oriel_binding {
    const char *combo;   /* "Mod4+Return" (owned by config) */
    const char *action;  /* "exec alacritty" (owned by config) */
} oriel_binding;

/* Iterate bindings in file order.  *pos starts at 0; returns false
 * when done.  The binding is written to *out -- two configs may be
 * iterated interleaved (there is no shared state). */
bool oriel_config_next_binding(const oriel_config *c, size_t *pos,
                               oriel_binding *out);

/* Modifier-name → ORIEL_MOD_* mask helper (for WM authors). */
uint32_t oriel_mod_mask_from_name(const char *name);

#ifdef __cplusplus
}
#endif

#endif
