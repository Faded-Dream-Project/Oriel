/* Oriel version macros. */
#ifndef ORIEL_VERSION_H
#define ORIEL_VERSION_H

#define ORIEL_VERSION_MAJOR 0
#define ORIEL_VERSION_MINOR 2
#define ORIEL_VERSION_PATCH 1
#define ORIEL_VERSION       "0.2.0"

/* SoAPI version of liboriel.so (liboriel.so.0 once 1.0 ships). */
#define ORIEL_SO_VERSION    0

static inline int oriel_version_cmp(int major, int minor, int patch)
{
    int v = ORIEL_VERSION_MAJOR * 10000 + ORIEL_VERSION_MINOR * 100 + ORIEL_VERSION_PATCH;
    int r = major * 10000 + minor * 100 + patch;
    return v >= r ? (v == r ? 0 : 1) : -1;
}

#endif
