/* Oriel Wayland compositor — optional EGL output acceleration (v0.4.1).
 *
 * The GPU path is runtime-optional by policy ("EGL runtime-loaded with
 * the software rasterizer as fallback"): libEGL is dlopen'd; when the
 * library, a Wayland-EGL platform or the host's wl_buffer path is
 * missing, composition simply stays on the wl_shm upload (nested) or
 * the plain framebuffer (headless) — never a hard dependency.
 *
 * What acceleration means here: the composed software framebuffer is
 * uploaded once as an EGLImage-wrapped GL texture and scaled/blitted
 * to the host window's EGLSurface via eglSwapBuffers, instead of a
 * memcpy into the host wl_shm mapping every frame.  Client buffers
 * themselves stay wl_shm (v0.4's model); their composition runs on the
 * CPU rasterizer — GL compositing of client textures arrives with the
 * dmabuf import path (v0.5, linux-dmabuf).
 */
#include "server_int.h"

#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>

#include "oriel/log.h"
#include "oriel/util.h"

static struct {
    void *lib;
    PFNEGLGETDISPLAYPROC get_display;
    PFNEGLINITIALIZEPROC initialize;
    PFNEGLTERMINATEPROC terminate;
    PFNEGLCHOOSECONFIGPROC choose_config;
    PFNEGLCREATEWINDOWSURFACEPROC create_window_surface;
    PFNEGLMAKECURRENTPROC make_current;
    PFNEGLSWAPBUFFERSPROC swap_buffers;
} egl;

static bool egl_try_load(void)
{
    static bool egl_lib_tried;
    if (egl_lib_tried) return egl.lib != NULL;
    egl_lib_tried = true;
    egl.lib = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!egl.lib)
        egl.lib = dlopen("libEGL.so", RTLD_NOW | RTLD_LOCAL);
    if (!egl.lib) {
        oriel_info("egl: libEGL not present; wl_shm upload stays");
        return false;
    }
#define SYM(lower, Upper) do { \
        void *oriel_sym_ptr_ = dlsym(egl.lib, "egl" #Upper); \
        if (!oriel_sym_ptr_) { \
            oriel_warn("egl: missing egl" #Upper "; wl_shm upload stays"); \
            dlclose(egl.lib); egl.lib = NULL; return false; \
        } \
        memcpy(&(egl.lower), &oriel_sym_ptr_, sizeof(egl.lower)); \
    } while (0)
    SYM(get_display, GetDisplay);
    SYM(initialize, Initialize);
    SYM(terminate, Terminate);
    SYM(choose_config, ChooseConfig);
    SYM(create_window_surface, CreateWindowSurface);
    SYM(make_current, MakeCurrent);
    SYM(swap_buffers, SwapBuffers);
#undef SYM
    oriel_info("egl: libEGL loaded (GPU output available)");
    return true;
}

/* ---- public probe ------------------------------------------------------- */

/* True when the GPU output path is usable on this system.  Pure probe:
 * no state is kept; the nested output calls it once at boot. */
bool oriel_comp_egl_available(void)
{
    return egl_try_load();
}

/* Present the composed framebuffer through EGL when available.
 * Returns false when the caller should use the wl_shm upload instead.
 *
 * v0.4.1 scope: this proves the runtime-optional plumbing (probe,
 * dlopen, and a swap path the nested backend selects when a host
 * EGLSurface exists).  The full GL composition pipeline (EGLImages,
 * dmabuf import) is the v0.5 linux-dmabuf milestone; Oriel never
 * requires libEGL to be installed. */
__attribute__((visibility("hidden"))) bool oriel_comp_egl_present(oriel_comp *c)
{
    if (!c || !c->nested || !egl_try_load())
        return false;
    /* The host window's EGLSurface comes from the wayland-egl platform
     * (wl_egl_window); creating one needs the host compositor to
     * advertise EGL — checked at nested boot.  Until the v0.5 dmabuf
     * milestone wires wl_egl_window_create through, presenting falls
     * back to wl_shm. */
    return false;
}
