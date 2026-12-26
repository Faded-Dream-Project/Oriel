/* Oriel GPU path — real OpenGL via GLX, loaded at runtime.
 *
 * Oriel links only libX11 at build time; libGL (and everything else) is
 * dlopen()ed when a GPU backend is actually requested.  This module owns:
 *
 *   - the runtime libGL/GLX handle and symbol table (dlsym),
 *   - GLX context creation bound to the X11 backend's display,
 *   - the tiny 2D "textured quad" pipeline used by compositors and bars.
 *
 * Uses the real <GL/gl.h> / <GL/glx.h> headers — no hand-rolled GL ABI
 * declarations.  When libGL is missing, oriel_gpu_available() reports
 * false and callers fall back to the software rasterizer.
 */
#include "oriel/render.h"
#include "wm/session_priv.h"   /* oriel_object base */
#include "render/gpu_int.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>

#include "oriel/log.h"
#include "oriel/util.h"
#include "oriel/x11.h"

static struct {
    bool tried;
    bool available;
    void *gl_handle;

    /* GL entry points (dlsym, fixed-function 2D subset).
     * Types come straight from the real GL headers. */
    void (*Viewport)(GLint, GLint, GLint, GLint);
    void (*MatrixMode)(GLenum);
    void (*LoadIdentity)(void);
    void (*Ortho)(GLdouble, GLdouble, GLdouble, GLdouble, GLdouble, GLdouble);
    void (*Enable)(GLenum);
    void (*Disable)(GLenum);
    void (*BlendFunc)(GLenum, GLenum);
    void (*GenTextures)(GLsizei, GLuint *);
    void (*DeleteTextures)(GLsizei, const GLuint *);
    void (*BindTexture)(GLenum, GLuint);
    void (*TexParameteri)(GLenum, GLenum, GLint);
    void (*TexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint,
                       GLenum, GLenum, const GLvoid *);
    void (*TexSubImage2D)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei,
                          GLenum, GLenum, const GLvoid *);   /* optional */
    void (*Begin)(GLenum);
    void (*End)(void);
    void (*TexCoord2f)(GLfloat, GLfloat);
    void (*Vertex2f)(GLfloat, GLfloat);
    void (*Clear)(GLbitfield);
    void (*ClearColor)(GLfloat, GLfloat, GLfloat, GLfloat);

    /* GLX entry points (types from GL/glx.h). */
    XVisualInfo *(*ChooseVisual)(Display *, int, int *);
    GLXContext (*CreateContext)(Display *, XVisualInfo *, GLXContext, Bool);
    void (*DestroyContext)(Display *, GLXContext);
    Bool (*MakeCurrent)(Display *, GLXDrawable, GLXContext);
    void (*SwapBuffers)(Display *, GLXDrawable);
    int (*IsDirect)(Display *, GLXContext);
} G;

/* Active context state. */
static struct {
    Display *dpy;
    Window win;
    GLXContext ctx;
    int width, height;
    bool bound;
} C;

/* C99-pedantic dlsym: object pointer -> function pointer via memcpy. */
#define ORIEL_DLSYM(fp, name) do { \
    void *oriel_sym_ptr_ = dlsym(G.gl_handle, (name)); \
    if (oriel_sym_ptr_) \
        memcpy(&(fp), &oriel_sym_ptr_, sizeof((fp))); \
    else \
        (fp) = NULL; \
} while (0)

static bool gl_load(void)
{
    if (G.tried)
        return G.available;
    G.tried = true;

    static const char *cands[] = { "libGL.so.1", "libGL.so", NULL };
    for (int i = 0; cands[i] && !G.gl_handle; i++)
        G.gl_handle = dlopen(cands[i], RTLD_NOW | RTLD_LOCAL);
    if (!G.gl_handle) {
        oriel_debug("oriel-gpu: libGL not available (%s)", dlerror());
        return false;
    }

    ORIEL_DLSYM(G.Viewport, "glViewport");
    ORIEL_DLSYM(G.MatrixMode, "glMatrixMode");
    ORIEL_DLSYM(G.LoadIdentity, "glLoadIdentity");
    ORIEL_DLSYM(G.Ortho, "glOrtho");
    ORIEL_DLSYM(G.Enable, "glEnable");
    ORIEL_DLSYM(G.Disable, "glDisable");
    ORIEL_DLSYM(G.BlendFunc, "glBlendFunc");
    ORIEL_DLSYM(G.GenTextures, "glGenTextures");
    ORIEL_DLSYM(G.DeleteTextures, "glDeleteTextures");
    ORIEL_DLSYM(G.BindTexture, "glBindTexture");
    ORIEL_DLSYM(G.TexParameteri, "glTexParameteri");
    ORIEL_DLSYM(G.TexImage2D, "glTexImage2D");
    ORIEL_DLSYM(G.TexSubImage2D, "glTexSubImage2D");
    ORIEL_DLSYM(G.Begin, "glBegin");
    ORIEL_DLSYM(G.End, "glEnd");
    ORIEL_DLSYM(G.TexCoord2f, "glTexCoord2f");
    ORIEL_DLSYM(G.Vertex2f, "glVertex2f");
    ORIEL_DLSYM(G.Clear, "glClear");
    ORIEL_DLSYM(G.ClearColor, "glClearColor");

    ORIEL_DLSYM(G.ChooseVisual, "glXChooseVisual");
    ORIEL_DLSYM(G.CreateContext, "glXCreateContext");
    ORIEL_DLSYM(G.DestroyContext, "glXDestroyContext");
    ORIEL_DLSYM(G.MakeCurrent, "glXMakeCurrent");
    ORIEL_DLSYM(G.SwapBuffers, "glXSwapBuffers");
    ORIEL_DLSYM(G.IsDirect, "glXIsDirect");

    /* dlsym through libGL.so.1 works under glvnd too (it forwards to the
     * vendor library).  Require the full subset before going live. */
    bool have_gl = G.Viewport && G.Enable && G.Disable && G.BindTexture &&
                   G.TexImage2D && G.Begin && G.End && G.Vertex2f &&
                   G.TexCoord2f && G.Clear && G.ClearColor && G.Ortho;
    bool have_glx = G.ChooseVisual && G.CreateContext && G.DestroyContext &&
                    G.MakeCurrent && G.SwapBuffers && G.IsDirect;
    if (!have_gl || !have_glx) {
        oriel_debug("oriel-gpu: libGL present but missing symbols "
                    "(gl=%d glx=%d)", (int)have_gl, (int)have_glx);
        return false;
    }
    G.available = true;
    oriel_debug("oriel-gpu: OpenGL runtime loaded via dlsym");
    return true;
}

bool oriel_gpu_available(oriel_gpu *g)
{
    /* NULL = the table probe (caps detection); an object = is the GL
     * context live for it. */
    if (!g)
        return gl_load();
    return gl_load() && C.ctx != NULL;
}

/* -- context management ---------------------------------------------------- */

__attribute__((visibility("hidden"))) bool oriel_gl_init(Display *dpy, Window window, int width, int height)
{
    if (!dpy || !window || !gl_load())
        return false;

    if (C.ctx) {
        /* Re-init: tear down the previous context first. */
        if (C.bound)
            G.MakeCurrent(C.dpy, None, NULL);
        G.DestroyContext(C.dpy, C.ctx);
        memset(&C, 0, sizeof(C));
    }

    int attribs[] = { GLX_RGBA, GLX_DOUBLEBUFFER, None };
    XVisualInfo *vi = G.ChooseVisual(dpy, DefaultScreen(dpy), attribs);
    if (!vi) {
        oriel_warn("oriel-gpu: no suitable GLX visual");
        return false;
    }
    C.ctx = G.CreateContext(dpy, vi, NULL, True);
    XFree(vi);
    if (!C.ctx) {
        oriel_warn("oriel-gpu: glXCreateContext failed");
        return false;
    }
    if (!G.MakeCurrent(dpy, window, C.ctx)) {
        oriel_warn("oriel-gpu: glXMakeCurrent failed");
        G.DestroyContext(dpy, C.ctx);
        C.ctx = NULL;
        return false;
    }
    C.dpy = dpy;
    C.win = window;
    C.width = width;
    C.height = height;
    C.bound = true;

    /* 2D pixel-space projection; the fixed-function subset is enough for
     * compositor-style textured quads. */
    G.Viewport(0, 0, width, height);
    G.MatrixMode(GL_PROJECTION);
    G.LoadIdentity();
    G.Ortho(0, width, height, 0, -1, 1);
    G.Enable(GL_BLEND);
    G.BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    oriel_info("oriel-gpu: GLX context ready (%s)",
               G.IsDirect(dpy, C.ctx) ? "direct" : "indirect");
    return true;
}

__attribute__((visibility("hidden"))) void oriel_gl_finish(void)
{
    if (!C.ctx)
        return;
    if (C.bound)
        G.MakeCurrent(C.dpy, None, NULL);
    G.DestroyContext(C.dpy, C.ctx);
    memset(&C, 0, sizeof(C));
}

/* -- frame cycle -------------------------------------------------------------- */

bool oriel_gpu_begin(oriel_gpu *g, oriel_pixel_buffer *target_hint)
{
    if (!g || !C.ctx)
        return false;
    if (!C.bound && !G.MakeCurrent(C.dpy, C.win, C.ctx))
        return false;
    C.bound = true;
    ORIEL_UNUSED(target_hint);
    G.ClearColor(0, 0, 0, 1);
    G.Clear(GL_COLOR_BUFFER_BIT);
    return true;
}

void oriel_gpu_end(oriel_gpu *g)
{
    if (!g) return;
    if (!C.ctx || !C.bound)
        return;
    G.SwapBuffers(C.dpy, C.win);
}

/* -- per-surface texture cache ------------------------------------------------- */

/* One cached texture per surface id: upload once, re-upload only the
 * dirty rows afterwards (TexSubImage2D when present).  Freed when the
 * surface goes away (oriel_gpu_tex_cache_drop) or at finish(). */
typedef struct tex_ent {
    uint64_t            id;     /* surface id, 0 = unkeyed scratch    */
    oriel_gpu_tex       tex;
    int                 w, h;   /* texture size at upload time       */
    bool                live;
    struct tex_ent     *next;
} tex_ent;

#define TEX_BUCKETS 64

/* §2.1/§3.1: the GL object.  The texture cache is per instance (was a
 * file-scope table shared by every backend in the process); the GLX
 * context itself stays in C, process-global per §3.2. */
struct oriel_gpu {
    oriel_object  obj;         /* §2.1 base                     */
    oriel_grave   grave;       /* §2.4 deferred free            */
    tex_ent      *tex[TEX_BUCKETS];
};

static void gpu_obj_free(void *p) { free(p); }
static const oriel_object_type gpu_type = { "oriel_gpu", gpu_obj_free };

__attribute__((visibility("hidden"))) oriel_gpu *oriel_gpu_new(oriel_dispatch_ctx *owner)
{
    oriel_gpu *g = oriel_xcalloc(1, sizeof(*g));
    oriel_object_init(&g->obj, &gpu_type, owner);
    return g;
}

oriel_signal *oriel_gpu_destroy_signal(oriel_gpu *g)
{
    return g ? &g->obj.destroy : NULL;
}

__attribute__((visibility("hidden"))) void oriel_gpu_destroy(oriel_gpu *g)
{
    if (!g || g->obj.tombstoned) return;
    oriel_object_begin_destroy(&g->obj);
    oriel_gpu_tex_drop_all(g);
    oriel_object_release(&g->obj, &g->grave);
}

static unsigned tex_bucket(uint64_t id)
{
    return (unsigned)(id % TEX_BUCKETS);
}

static tex_ent *tex_find(oriel_gpu *g, uint64_t id)
{
    for (tex_ent *e = g->tex[tex_bucket(id)]; e; e = e->next)
        if (e->id == id)
            return e;
    return NULL;
}

static void tex_drop(oriel_gpu *g, uint64_t id)
{
    unsigned b = tex_bucket(id);
    tex_ent **pp = &g->tex[b];
    while (*pp) {
        tex_ent *e = *pp;
        if (e->id == id) {
            *pp = e->next;
            oriel_gpu_tex_destroy(g, e->tex);
            free(e);
            return;
        }
        pp = &e->next;
    }
}

__attribute__((visibility("hidden"))) void oriel_gpu_tex_drop_all(oriel_gpu *g)
{
    if (!g) return;
    for (int b = 0; b < TEX_BUCKETS; b++) {
        tex_ent *e = g->tex[b];
        while (e) {
            tex_ent *n = e->next;
            oriel_gpu_tex_destroy(g, e->tex);
            free(e);
            e = n;
        }
        g->tex[b] = NULL;
    }
}

/* Upload 'b' as the cached texture for 'id', or refresh the existing
 * one.  Damage-aware: when the pixbuf reports a partial dirty box and
 * the texture size still matches, only that region is re-uploaded. */
oriel_gpu_tex oriel_gpu_tex_cache_put(oriel_gpu *g, uint64_t id, const oriel_pixel_buffer *b)
{
    if (!g || !b || !b->pixels || !G.available)
        return ORIEL_GPU_TEX_NONE;
    tex_ent *e = tex_find(g, id);
    if (e && (e->w != b->width || e->h != b->height)) {
        tex_drop(g, id);
        e = NULL;
    }
    if (!e) {
        e = calloc(1, sizeof(*e));
        if (!e) return ORIEL_GPU_TEX_NONE;
        e->id = id;
        e->tex = ORIEL_GPU_TEX_NONE;
        unsigned bucket = tex_bucket(id);
        e->next = g->tex[bucket];
        g->tex[bucket] = e;
    }
    if (e->tex == ORIEL_GPU_TEX_NONE) {
        e->tex = oriel_gpu_tex_upload(g, b);
        e->w = b->width;
        e->h = b->height;
        return e->tex;
    }
    /* Refresh: partial re-upload when damage exists, does not cover the
     * whole buffer, and TexSubImage2D is available; else full upload. */
    int dx, dy, dw, dh;
    bool partial = G.TexSubImage2D &&
                   oriel_pixbuf_get_damage(b, &dx, &dy, &dw, &dh) &&
                   !(dx == 0 && dy == 0 && dw == b->width && dh == b->height);
    if (partial) {
        G.BindTexture(GL_TEXTURE_2D, (GLuint)e->tex);
        G.TexSubImage2D(GL_TEXTURE_2D, 0, dx, dy, (GLsizei)dw, (GLsizei)dh,
                        GL_BGRA, GL_UNSIGNED_BYTE,
                        b->pixels + (size_t)dy * b->stride + (size_t)dx * 4);
    } else {
        G.BindTexture(GL_TEXTURE_2D, (GLuint)e->tex);
        G.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, b->width, b->height, 0,
                     GL_BGRA, GL_UNSIGNED_BYTE, b->pixels);
    }
    e->w = b->width;
    e->h = b->height;
    return e->tex;
}

oriel_gpu_tex oriel_gpu_tex_cache_get(oriel_gpu *g, uint64_t id)
{
    if (!g) return ORIEL_GPU_TEX_NONE;
    tex_ent *e = tex_find(g, id);
    return e ? e->tex : ORIEL_GPU_TEX_NONE;
}

void oriel_gpu_tex_cache_drop(oriel_gpu *g, uint64_t id)
{
    if (!g) return;
    tex_drop(g, id);
}

/* -- textured quads ------------------------------------------------------------- */

oriel_gpu_tex oriel_gpu_tex_upload(oriel_gpu *g, const oriel_pixel_buffer *b)
{
    if (!g || !b || !b->pixels || !G.available)
        return ORIEL_GPU_TEX_NONE;
    GLuint t;
    G.GenTextures(1, &t);
    G.BindTexture(GL_TEXTURE_2D, t);
    G.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    G.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    /* oriel_pixel_buffer is BGRA byte order on little-endian == GL_BGRA. */
    G.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, b->width, b->height, 0,
                 GL_BGRA, GL_UNSIGNED_BYTE, b->pixels);
    return (oriel_gpu_tex)t;
}

void oriel_gpu_tex_destroy(oriel_gpu *g, oriel_gpu_tex t)
{
    if (!g) return;
    if (t != ORIEL_GPU_TEX_NONE && G.available) {
        GLuint tex = (GLuint)t;
        G.DeleteTextures(1, &tex);
    }
}

void oriel_gpu_draw_tex(oriel_gpu *g, oriel_gpu_tex t, int x, int y, int w, int h)
{
    if (!g) return;
    if (t == ORIEL_GPU_TEX_NONE || !C.bound)
        return;
    G.BindTexture(GL_TEXTURE_2D, (GLuint)t);
    G.Enable(GL_TEXTURE_2D);
    G.Begin(GL_QUADS);
    G.TexCoord2f(0, 0); G.Vertex2f((GLfloat)x, (GLfloat)y);
    G.TexCoord2f(1, 0); G.Vertex2f((GLfloat)(x + w), (GLfloat)y);
    G.TexCoord2f(1, 1); G.Vertex2f((GLfloat)(x + w), (GLfloat)(y + h));
    G.TexCoord2f(0, 1); G.Vertex2f((GLfloat)x, (GLfloat)(y + h));
    G.End();
    G.Disable(GL_TEXTURE_2D);
}
