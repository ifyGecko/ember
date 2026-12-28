/*
 * gl.c - The host's OpenGL functions, and a context without a window through EGL: on no surface at
 * all where the driver can (EGL_MESA_platform_surfaceless), else on a buffer of one pixel of the
 * default display.
 */
#include <stdio.h>
#include <string.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>

#include "gl.h"

gv_gl_table gl;

bool gv_gl_load(void *(*find)(const char *name))
{
    bool ok = true;
#define X(type, name) do {                                                          \
        void *f = find("gl" #name);                                                 \
        memcpy(&gl.name, &f, sizeof f);     /* ISO C has no cast from void * */     \
        if (!f) {                                                                   \
            fprintf(stderr, "uam-gfx-view: the driver has no gl" #name "\n");       \
            ok = false;                                                             \
        }                                                                           \
    } while (0);
    GV_GL_FUNCTIONS(X)
#undef X
    return ok;
}

static EGLDisplay display = EGL_NO_DISPLAY;
static EGLContext context = EGL_NO_CONTEXT;
static EGLSurface surface = EGL_NO_SURFACE;

static void *find_egl(const char *name)
{
    __eglMustCastToProperFunctionPointerType f = eglGetProcAddress(name);
    void *p;
    memcpy(&p, &f, sizeof p);
    return p;
}

static bool has(const char *list, const char *name)
{
    const size_t n = strlen(name);
    for (const char *p = list; p && (p = strstr(p, name)); p += n)
        if ((p == list || p[-1] == ' ') && (!p[n] || p[n] == ' '))
            return true;
    return false;
}

/* A context on `display`, with the reset strategy (a driver that gives up says so) or without. */
static bool make(bool bare, bool robust)
{
    static const EGLint config_attr[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                                          EGL_OPENGL_BIT, EGL_NONE };
    static const EGLint pixel[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
    const EGLint attr[] = {
        EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 5,
        EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT,
        robust ? EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY : EGL_NONE, EGL_LOSE_CONTEXT_ON_RESET,
        EGL_CONTEXT_OPENGL_ROBUST_ACCESS, EGL_TRUE, EGL_NONE };
    EGLConfig config;
    EGLint n = 0;
    if (!eglBindAPI(EGL_OPENGL_API) || !eglChooseConfig(display, config_attr, &config, 1, &n) || !n)
        return false;
    context = eglCreateContext(display, config, EGL_NO_CONTEXT, attr);
    if (context == EGL_NO_CONTEXT)
        return false;
    surface = bare ? EGL_NO_SURFACE : eglCreatePbufferSurface(display, config, pixel);
    return (bare || surface != EGL_NO_SURFACE) && eglMakeCurrent(display, surface, surface, context);
}

bool gv_headless_open(char *why, size_t n)
{
    const char *client = eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);
    for (int bare = 1; bare >= 0; bare--) {
        if (bare && !has(client, "EGL_MESA_platform_surfaceless"))
            continue;
        display = bare ? eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL)
                       : eglGetDisplay(EGL_DEFAULT_DISPLAY);
        if (display == EGL_NO_DISPLAY || !eglInitialize(display, NULL, NULL)) {
            display = EGL_NO_DISPLAY;
            continue;
        }
        for (int robust = 1; robust >= 0; robust--) {
            if (make(bare, robust) && gv_gl_load(find_egl))
                return true;
            if (context != EGL_NO_CONTEXT)
                eglDestroyContext(display, context);
            context = EGL_NO_CONTEXT;
        }
        gv_headless_close();
    }
    snprintf(why, n, "no OpenGL 4.5 core context through EGL (error 0x%x)", (unsigned)eglGetError());
    return false;
}

void gv_headless_close(void)
{
    if (display == EGL_NO_DISPLAY)
        return;
    eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (surface != EGL_NO_SURFACE)
        eglDestroySurface(display, surface);
    if (context != EGL_NO_CONTEXT)
        eglDestroyContext(display, context);
    eglTerminate(display);
    display = EGL_NO_DISPLAY;
    context = EGL_NO_CONTEXT;
    surface = EGL_NO_SURFACE;
}
