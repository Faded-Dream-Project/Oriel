/*
 * Oriel — core public header.
 *
 * Oriel is a fast, dependency-light C library for building desktop
 * environments, tiling and stacking window managers.  It is X11-first,
 * Wayland-second, and deliberately has almost no build-time dependencies:
 * the only hard link dependency of the X11 path is libX11 itself; every
 * other X extension (RandR, Xinerama, SHM, GL/GLX, Xcursor) is dlopen()ed
 * at runtime and degrades gracefully when missing.
 *
 * Part of the Faded Dream Project.
 * SPDX-License-Identifier: MIT
 */
#ifndef ORIEL_H
#define ORIEL_H

#include "oriel/version.h"
#include "oriel/util.h"
#include "oriel/list.h"
#include "oriel/signal.h"
#include "oriel/object.h"
#include "oriel/buffer.h"
#include "oriel/map.h"
#include "oriel/log.h"
#include "oriel/loop.h"
#include "oriel/event.h"
#include "oriel/render.h"
#include "oriel/session.h"
#include "oriel/layout.h"
#include "oriel/drag.h"
#include "oriel/ipc.h"
#include "oriel/notify.h"
#include "oriel/seat.h"
#include "oriel/config.h"

#ifdef ORIEL_WITHOUT_X11
#  define ORIEL_HAS_X11 0
#else
#  define ORIEL_HAS_X11 1
#  include "oriel/x11.h"
#endif

#define ORIEL_HAS_WAYLAND 1
#include "oriel/wayland.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Library-wide init/teardown.  oriel_init() sets up the logger; call it
 * once before anything else, oriel_fini() tears everything down. */
int  oriel_init(void);
/* Release library-global state; the counterpart of oriel_init() (ref-counted). */
void oriel_fini(void);

#ifdef __cplusplus
}
#endif

#endif /* ORIEL_H */
