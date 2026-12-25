/* Oriel internal: the GL object's lifecycle, shared by the render core
 * and the backends that own an oriel_gpu.  NEVER installed. */
#ifndef ORIEL_GPU_INT_H
#define ORIEL_GPU_INT_H

#include "oriel/render.h"

struct oriel_dispatch_ctx;

/* Create an empty GL object (§2.1 base, §3.1 texture cache). */
oriel_gpu *oriel_gpu_new(struct oriel_dispatch_ctx *owner);
/* Emit the destroy signal, drop every cached texture, free. */
void oriel_gpu_destroy(oriel_gpu *g);
/* Drop every cached texture (used by gpu teardown). */
void oriel_gpu_tex_drop_all(oriel_gpu *g);

/* The process-global GLX context (§3.2: GL handles stay global until
 * the multi-GPU work; the CACHE is per oriel_gpu). */
struct _XDisplay;
bool oriel_gl_init(struct _XDisplay *dpy, unsigned long window,
                   int width, int height);
void oriel_gl_finish(void);

#endif
