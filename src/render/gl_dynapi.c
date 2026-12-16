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

bool oriel_gpu_available(void)
{
    return gl_load();
}

/* -- context management ---------------------------------------------------- */

bool oriel_x11_gpu_init(oriel_x11 *x, XID window_id, int width, int height)
{
    Window window = (Window)window_id;
    if (!x || !window || !gl_load())
        return false;
    Display *dpy = oriel_x11_display(x);
    if (!dpy)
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

void oriel_x11_gpu_finish(void)
{
    if (!C.ctx)
        return;
    if (C.bound)
        G.MakeCurrent(C.dpy, None, NULL);
    G.DestroyContext(C.dpy, C.ctx);
    memset(&C, 0, sizeof(C));
}

/* -- frame cycle -------------------------------------------------------------- */

bool oriel_gpu_begin(oriel_pixel_buffer *target_hint)
{
    if (!C.ctx)
        return false;
    if (!C.bound && !G.MakeCurrent(C.dpy, C.win, C.ctx))
        return false;
    C.bound = true;
    ORIEL_UNUSED(target_hint);
    G.ClearColor(0, 0, 0, 1);
    G.Clear(GL_COLOR_BUFFER_BIT);
    return true;
}

void oriel_gpu_end(void)
{
    if (!C.ctx || !C.bound)
        return;
    G.SwapBuffers(C.dpy, C.win);
}

/* -- textured quads ------------------------------------------------------------- */

oriel_gpu_tex oriel_gpu_tex_upload(const oriel_pixel_buffer *b)
{
    if (!b || !b->pixels || !G.available)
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

void oriel_gpu_tex_destroy(oriel_gpu_tex t)
{
    if (t != ORIEL_GPU_TEX_NONE && G.available) {
        GLuint tex = (GLuint)t;
        G.DeleteTextures(1, &tex);
    }
}

void oriel_gpu_draw_tex(oriel_gpu_tex t, int x, int y, int w, int h)
{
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
