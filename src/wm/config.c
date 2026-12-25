/* Tiny key=value config parser — see include/oriel/config.h.
 *
 * Deliberately small: sections, scalars, arrays, colors, hotkey entries.
 * A WM config should not need a parser dependency; this covers the dwm/
 * i3-style configuration surface without external libraries.
 */
#include "oriel/config.h"
#include "oriel/event.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#include "oriel/log.h"
#include "oriel/util.h"
#include "oriel/map.h"

typedef struct cfg_ent {
    char *key;
    char *val;
    bool  is_binding;   /* key contains '+' modifiers = hotkey entry */
} cfg_ent;

struct oriel_config {
    cfg_ent *ents;
    size_t   n, cap;
};

oriel_config *oriel_config_new(void)
{
    oriel_config *c = oriel_xcalloc(1, sizeof(*c));
    c->cap = 32;
    c->ents = oriel_xcalloc(c->cap, sizeof(cfg_ent));
    return c;
}

void oriel_config_destroy(oriel_config *c)
{
    if (!c) return;
    for (size_t i = 0; i < c->n; i++) {
        free(c->ents[i].key);
        free(c->ents[i].val);
    }
    free(c->ents);
    free(c);
}

/* Find an entry; returns index or -1. */
static int cfg_find(const oriel_config *c, const char *key)
{
    for (size_t i = 0; i < c->n; i++)
        if (strcmp(c->ents[i].key, key) == 0)
            return (int)i;
    return -1;
}

void oriel_config_set(oriel_config *c, const char *key, const char *val)
{
    if (!c || !key) return;
    int idx = cfg_find(c, key);
    if (idx >= 0) {
        free(c->ents[idx].val);
        c->ents[idx].val = oriel_xstrdup(val ? val : "");
        return;
    }
    if (c->n == c->cap) {
        c->cap *= 2;
        c->ents = oriel_xrealloc(c->ents, c->cap * sizeof(cfg_ent));
    }
    c->ents[c->n].key = oriel_xstrdup(key);
    c->ents[c->n].val = oriel_xstrdup(val ? val : "");
    c->ents[c->n].is_binding = strchr(key, '+') != NULL;
    c->n++;
}

const char *oriel_config_get(const oriel_config *c, const char *key)
{
    if (!c) return NULL;
    int idx = cfg_find(c, key);
    return idx >= 0 ? c->ents[idx].val : NULL;
}

const char *oriel_config_get_or(const oriel_config *c, const char *key,
                                const char *def)
{
    const char *v = oriel_config_get(c, key);
    return v ? v : def;
}

int32_t oriel_config_get_int(const oriel_config *c, const char *key, int32_t def)
{
    const char *v = oriel_config_get(c, key);
    if (!v || !*v) return def;
    char *end = NULL;
    long r = strtol(v, &end, 0);
    if (end == v) return def;
    return (int32_t)r;
}

bool oriel_config_get_bool(const oriel_config *c, const char *key, bool def)
{
    const char *v = oriel_config_get(c, key);
    if (!v || !*v) return def;
    if (oriel_strcasecmp_ascii(v, "true") == 0 || strcmp(v, "1") == 0 ||
        oriel_strcasecmp_ascii(v, "yes") == 0 || oriel_strcasecmp_ascii(v, "on") == 0)
        return true;
    if (oriel_strcasecmp_ascii(v, "false") == 0 || strcmp(v, "0") == 0 ||
        oriel_strcasecmp_ascii(v, "no") == 0 || oriel_strcasecmp_ascii(v, "off") == 0)
        return false;
    return def;
}

float oriel_config_get_float(const oriel_config *c, const char *key, float def)
{
    const char *v = oriel_config_get(c, key);
    if (!v || !*v) return def;
    char *end = NULL;
    float r = strtof(v, &end);
    if (end == v) return def;
    return r;
}

uint32_t oriel_config_get_color(const oriel_config *c, const char *key, uint32_t def)
{
    const char *v = oriel_config_get(c, key);
    if (!v) return def;
    while (*v == ' ' || *v == '\t') v++;
    if (*v == '#') v++;
    if (!*v) return def;
    char *end = NULL;
    unsigned long r = strtoul(v, &end, 16);
    if (end == v) return def;
    return (uint32_t)r;
}

const char *oriel_config_next(const oriel_config *c, size_t *pos, const char **val)
{
    if (!c || !pos) return NULL;
    while (*pos < c->n) {
        size_t i = (*pos)++;
        if (val) *val = c->ents[i].val;
        return c->ents[i].key;
    }
    return NULL;
}

/* ---- parsing --------------------------------------------------------------- */

/* Parse one logical line into (key, value); returns false for blank/comment. */
static bool parse_line(char *line, char **key, char **val)
{
    char *p = line;
    while (*p == ' ' || *p == '\t') p++;
    if (!*p || *p == '#' || *p == ';')
        return false;
    char *eq = strchr(p, '=');
    if (!eq) return false;
    *eq = '\0';
    *key = oriel_trim(p);
    /* Value: everything after '=', trimmed. */
    char *v = eq + 1;
    *val = oriel_trim(v);
    return **key != '\0';
}

bool oriel_config_load_file(oriel_config *c, const char *path)
{
    if (!c || !path) return false;
    FILE *f = fopen(path, "r");
    if (!f) {
        oriel_debug("config: cannot open %s", path);
        return false;
    }
    char linebuf[512];
    char section[64] = "";
    int lineno = 0;
    while (fgets(linebuf, sizeof(linebuf), f)) {
        lineno++;
        char *line = oriel_trim(linebuf);
        if (!*line || *line == '#' || *line == ';')
            continue;
        if (*line == '[') {   /* section header */
            char *close = strchr(line, ']');
            if (!close) {
                oriel_warn("config: %s:%d: unclosed section", path, lineno);
                continue;
            }
            *close = '\0';
            snprintf(section, sizeof(section), "%s", oriel_trim(line + 1));
            continue;
        }
        char *key, *val;
        if (!parse_line(line, &key, &val)) {
            if (strchr(line, '=') == NULL)
                oriel_warn("config: %s:%d: not key=value", path, lineno);
            continue;
        }
        /* Prepend section — except for hotkey bindings ("Mod4+q = close"),
         * which are global by nature. */
        char full[192];
        bool is_binding = strchr(key, '+') != NULL;
        if (*section && !is_binding)
            snprintf(full, sizeof(full), "%s.%s", section, key);
        else
            snprintf(full, sizeof(full), "%s", key);
        oriel_config_set(c, full, val);
    }
    fclose(f);
    return true;
}

bool oriel_config_load_merge(oriel_config *c, const char *path)
{
    return oriel_config_load_file(c, path);   /* set() replaces: merge semantics */
}

/* ---- bindings --------------------------------------------------------------- */

bool oriel_config_next_binding(const oriel_config *c, size_t *pos,
                               oriel_binding *out)
{
    if (!c || !pos || !out) return false;
    while (*pos < c->n) {
        size_t i = (*pos)++;
        if (c->ents[i].is_binding) {
            out->combo = c->ents[i].key;
            out->action = c->ents[i].val;
            return true;
        }
    }
    return false;
}

uint32_t oriel_mod_mask_from_name(const char *name)
{
    if (!name) return 0;
    if (oriel_strcasecmp_ascii(name, "shift") == 0) return ORIEL_MOD_SHIFT;
    if (oriel_strcasecmp_ascii(name, "ctrl") == 0 ||
        oriel_strcasecmp_ascii(name, "control") == 0) return ORIEL_MOD_CTRL;
    if (oriel_strcasecmp_ascii(name, "alt") == 0 ||
        oriel_strcasecmp_ascii(name, "mod1") == 0) return ORIEL_MOD_ALT;
    if (oriel_strcasecmp_ascii(name, "super") == 0 ||
        oriel_strcasecmp_ascii(name, "win") == 0 ||
        oriel_strcasecmp_ascii(name, "logo") == 0 ||
        oriel_strcasecmp_ascii(name, "mod4") == 0) return ORIEL_MOD_LOGO;
    if (oriel_strcasecmp_ascii(name, "mod2") == 0) return ORIEL_MOD_MOD2;
    if (oriel_strcasecmp_ascii(name, "mod3") == 0) return ORIEL_MOD_MOD3;
    if (oriel_strcasecmp_ascii(name, "mod5") == 0) return ORIEL_MOD_MOD5;
    return 0;
}
