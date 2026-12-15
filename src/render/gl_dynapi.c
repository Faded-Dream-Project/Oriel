/* Runtime OpenGL/GLX loader — zero build-time GL dependency.
 *
 * Oriel needs only a sliver of GL: 2D texture upload + textured quads,
 * the "compositor 101" workload.  When GLX/libGL is missing the loader
 * reports unavailable and the WM falls back to the software path; when
 * present, everything is resolved through dlsym.
 *
 * The GL procedure signatures below are declared by Oriel itself (matching
 * the ABI of the classic fixed-function subset) so no GL headers are
 * required at build time.  On X11 the context is a GLX context bound to
 * the X11 backend's window.
 */
#include "oriel/render.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "oriel/log.h"
#include "oriel/util.h"

/* --- Minimal GL/GLX type + constant declarations (ABI-stable subset) --- */

typedef unsigned int  GLenum;
typedef int           GLint;
typedef unsigned int  GLuint;
typedef float         GLfloat;
typedef char          GLboolean;
typedef void          GLvoid;

#define ORI_GL_TEXTURE_2D            0x0DE1
#define ORI_GL_RGB                  0x1907
#define ORI_GL_RGBA                 0x1908
#define ORI_GL_UNSIGNED_BYTE        0x1401
#define ORI_GL_TEXTURE_MIN_FILTER   0x2801
#define ORI_GL_TEXTURE_MAG_FILTER   0x2802
#define ORI_GL_NEAREST              0x2600
#define ORI_GL_LINEAR               0x2601
#define ORI_GL_MODELVIEW            0x1700
#define ORI_GL_PROJECTION           0x1701
#define ORI_GL_COLOR_BUFFER_BIT     0x4000
#define ORI_GL_QUADS                0x0007
#define ORI_GL_BLEND                0x0BE2
#define ORI_GL_SRC_ALPHA            0x0302
#define ORI_GL_ONE_MINUS_SRC_ALPHA  0x0303

/* GL function pointer types. */
typedef void (*glClearColor_t)(GLfloat, GLfloat, GLfloat, GLfloat);
typedef void (*glClear_t)(GLuint);
typedef void (*glEnable_t)(GLenum);
typedef void (*glBlendFunc_t)(GLenum, GLenum);
typedef void (*glViewport_t)(GLint, GLint, GLint, GLint);
typedef void (*glMatrixMode_t)(GLenum);
typedef void (*glLoadIdentity_t)(void);
typedef void (*glOrtho_t)(GLfloat, GLfloat, GLfloat, GLfloat, GLfloat, GLfloat);
typedef void (*glGenTextures_t)(GLint, GLuint *);
typedef void (*glDeleteTextures_t)(GLint, const GLuint *);
typedef void (*glBindTexture_t)(GLenum, GLuint);
typedef void (*glTexParameteri_t)(GLenum, GLenum, GLint);
typedef void (*glTexImage2D_t)(GLenum, GLint, GLint, GLint, GLint, GLint,
                              GLenum, GLenum, const GLvoid *);
typedef void (*glBegin_t)(GLenum);
typedef void (*glEnd_t)(void);
typedef void (*glTexCoord2f_t)(GLfloat, GLfloat);
typedef void (*glVertex2f_t)(GLfloat, GLfloat);
typedef void (*glColor4f_t)(GLfloat, GLfloat, GLfloat, GLfloat);

/* GLX function pointer types (X types declared loosely). */
typedef struct _XDisplay Display;
typedef unsigned long XID;
typedef unsigned long Pixmap;

typedef struct { int visualid, screen; int depth; } oriel_glx_fbconfig_stub;

/* XVisualInfo: only the fields Oriel reads (visual, depth, screen). */
typedef struct {
    void   *visual;
    XID     visualid;
    int     screen;
    int     depth;
} oriel_xvisual_stub;

typedef void *GLXFBConfig;
typedef struct { void *info; } GLXFBConfigStub;
typedef void *GLXContext;
typedef XID GLXDrawable;

typedef GLXContext (*glXCreateContext_t)(Display *, void *vis, GLXContext, int direct);
typedef void (*glXDestroyContext_t)(Display *, GLXContext);
typedef int  (*glXMakeCurrent_t)(Display *, GLXDrawable, GLXContext);
typedef void (*glXSwapBuffers_t)(Display *, GLXDrawable);
typedef int  (*glXQueryExtension_t)(Display *, int *errorBase, int *eventBase);
typedef XID  (*glXCreateWindow_t)(Display *, GLXFBConfig, XID, void *attribs);
typedef GLXContext (*glXCreateNewContext_t)(Display *, GLXFBConfig, int type,
                                            GLXContext share, int direct);
typedef GLXFBConfig *(*glXChooseFBConfig_t)(Display *, int screen, const int *attribs, int *nelements);
typedef XID (*glXCreatePixmap_t)(Display *, GLXFBConfig, Pixmap, const int *attribs);
typedef void (*glXDestroyPixmap_t)(Display *, XID pixmap);
typedef void (*glXBindTexImage_t)(Display *, XID glxPixmap, int buffer, const int *attribs);
typedef void (*glXReleaseTexImage_t)(Display *, XID glxPixmap, int buffer);

/* --- Global loader state ------------------------------------------------- */

static struct {
    bool tried;
    bool available;
    void *gl_handle;     /* libGL.so.1 */
    void *glx_handle;   /* often the same */

    /* GL core-ish functions used by the 2D pipeline. */
    glClearColor_t   ClearColor;
    glClear_t        Clear;
    glEnable_t       Enable;
    glBlendFunc_t    BlendFunc;
    glViewport_t     Viewport;
    glMatrixMode_t   MatrixMode;
    glLoadIdentity_t LoadIdentity;
    glOrtho_t        Ortho;
    glGenTextures_t  GenTextures;
    glDeleteTextures_t DeleteTextures;
    glTexParameteri_t TexParameteri;
    glTexImage2D_t   TexImage2D;
    glBegin_t       Begin;
    glEnd_t         End;
    glTexCoord2f_t  TexCoord2f;
    glVertex2f_t    Vertex2f;
    glColor4f_t     Color4f;
    glBindTexture_t BindTexture;
} G;

static bool load_gl(void)
{
    if (G.tried)
        return G.available;
    G.tried = true;

    const char *cand[] = { "libGL.so.1", "libGL.so", NULL };
    for (int i = 0; cand[i] && !G.gl_handle; i++)
        G.gl_handle = dlopen(cand[i], RTLD_NOW | RTLD_LOCAL);
    if (!G.gl_handle) {
        oriel_debug("oriel-gpu: libGL not available (%s)", dlerror());
        return false;
    }

    static const struct { void **slot; const char *name; } syms[] = {
        { (void **)&G.ClearColor,     "glClearColor" },
        { (void **)&G.Clear,          "glClear" },
        { (void **)&G.Enable,         "glEnable" },
        { (void **)&G.BlendFunc,      "glBlendFunc" },
        { (void **)&G.Viewport,       "glViewport" },
        { (void **)&G.MatrixMode,     "glMatrixMode" },
        { (void **)&G.LoadIdentity,   "glLoadIdentity" },
        { (void **)&G.Ortho,          "glOrtho" },
        { (void **)&G.GenTextures,    "glGenTextures" },
        { (void **)&G.DeleteTextures, "glDeleteTextures" },
        { (void **)&G.BindTexture,    "glBindTexture" },
        { (void **)&G.TexParameteri,  "glTexParameteri" },
        { (void **)&G.TexImage2D,     "glTexImage2D" },
        { (void **)&G.Begin,          "glBegin" },
        { (void **)&G.End,            "glEnd" },
        { (void **)&G.TexCoord2f,     "glTexCoord2f" },
        { (void **)&G.Vertex2f,       "glVertex2f" },
        { (void **)&G.Color4f,        "glColor4f" },
        { NULL, NULL }
    };
    for (int i = 0; syms[i].slot; i++) {
        *syms[i].slot = dlsym(G.gl_handle, syms[i].name);
        if (!*syms[i].slot) {
            oriel_debug("oriel-gpu: missing %s", syms[i].name);
            return false;
        }
    }
    G.available = true;
    oriel_debug("oriel-gpu: OpenGL runtime loaded");
    return true;
}

bool oriel_gpu_available(void)
{
    return load_gl() && false;  /* GL context creation is Roadmap v0.2; the
                                 * texture helpers below land with it. */
}

bool oriel_gpu_begin(oriel_pixel_buffer *target_hint)
{
    /* Full GLX context setup arrives in v0.2 (Roadmap).  Until then the
     * GPU path is inert so WMs deterministically pick software rendering. */
    ORIEL_UNUSED(target_hint);
    return false;
}

void oriel_gpu_end(void)
{
    /* no-op until contexts exist (v0.2). */
}

oriel_gpu_tex oriel_gpu_tex_upload(const oriel_pixel_buffer *b)
{
    if (!b || !G.available)
        return ORIEL_GPU_TEX_NONE;
    GLuint t;
    G.GenTextures(1, &t);
    G.BindTexture(ORI_GL_TEXTURE_2D, t);
    G.TexParameteri(ORI_GL_TEXTURE_2D, ORI_GL_TEXTURE_MIN_FILTER, ORI_GL_NEAREST);
    G.TexParameteri(ORI_GL_TEXTURE_2D, ORI_GL_TEXTURE_MAG_FILTER, ORI_GL_NEAREST);
    G.TexImage2D(ORI_GL_TEXTURE_2D, 0, ORI_GL_RGBA, b->width, b->height,
                 0, ORI_GL_RGBA, ORI_GL_UNSIGNED_BYTE, b->pixels);
    return t;
}

void oriel_gpu_tex_destroy(oriel_gpu_tex t)
{
    if (t && G.available)
        G.DeleteTextures(1, (const GLuint[]){ t });
}

void oriel_gpu_draw_tex(oriel_gpu_tex t, int x, int y, int w, int h)
{
    if (!t || !G.available)
        return;
    G.BindTexture(ORI_GL_TEXTURE_2D, t);
    G.Enable(ORI_GL_TEXTURE_2D);
    G.Begin(ORI_GL_QUADS);
    G.TexCoord2f(0, 0); G.Vertex2f((GLfloat)x, (GLfloat)y);
    G.TexCoord2f(1, 0); G.Vertex2f((GLfloat)(x + w), (GLfloat)y);
    G.TexCoord2f(1, 1); G.Vertex2f((GLfloat)(x + w), (GLfloat)(y + h));
    G.TexCoord2f(0, 1); G.Vertex2f((GLfloat)x, (GLfloat)(y + h));
    G.End();
}

/* Cleanup at process exit is unnecessary (the driver closes with the
 * display); dlclose is intentionally skipped for stability. */
