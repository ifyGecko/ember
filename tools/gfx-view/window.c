/*
 * window.c - The window of uam-gfx-view, by SDL2 (GFX_VIEW_SDL), or none.
 */
#include <stdio.h>

#include "gl.h"
#include "window.h"

#ifdef GFX_VIEW_SDL
#include <SDL.h>

static SDL_Window *window;
static SDL_GLContext context;

static void *find_sdl(const char *name) { return SDL_GL_GetProcAddress(name); }

bool gv_window_open(const char *title, int w, int h, char *why, size_t n)
{
    if (SDL_Init(SDL_INIT_VIDEO)) {
        snprintf(why, n, "no window: %s", SDL_GetError());
        return false;
    }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 4);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 5);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    window = SDL_CreateWindow(title, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, w, h,
                              SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    /* a driver that gives up says so, where it can */
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_RESET_NOTIFICATION, SDL_GL_CONTEXT_RESET_LOSE_CONTEXT);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_ROBUST_ACCESS_FLAG);
    context = window ? SDL_GL_CreateContext(window) : NULL;
    if (window && !context) {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_RESET_NOTIFICATION, SDL_GL_CONTEXT_RESET_NO_NOTIFICATION);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, 0);
        context = SDL_GL_CreateContext(window);
    }
    if (!context || !gv_gl_load(find_sdl)) {
        snprintf(why, n, "no window with OpenGL 4.5 core: %s", SDL_GetError());
        gv_window_close();
        return false;
    }
    SDL_GL_SetSwapInterval(0);      /* the stream sets the pace, and a run may be waiting for it */
    return true;
}

void gv_window_close(void)
{
    if (context)
        SDL_GL_DeleteContext(context);
    if (window)
        SDL_DestroyWindow(window);
    context = NULL;
    window = NULL;
    SDL_Quit();
}

bool gv_window_events(void)
{
    SDL_Event e;
    while (SDL_PollEvent(&e))
        if (e.type == SDL_QUIT || (e.type == SDL_KEYDOWN && (e.key.keysym.sym == SDLK_ESCAPE ||
                                                             e.key.keysym.sym == SDLK_q)))
            return false;
    return true;
}

void gv_window_size(int *w, int *h) { SDL_GL_GetDrawableSize(window, w, h); }
void gv_window_swap(void) { SDL_GL_SwapWindow(window); }

#else

bool gv_window_open(const char *title, int w, int h, char *why, size_t n)
{
    (void)title;
    (void)w;
    (void)h;
    snprintf(why, n, "built without SDL2, so it has no window: use --headless");
    return false;
}
void gv_window_close(void) { }
bool gv_window_events(void) { return true; }
void gv_window_size(int *w, int *h) { *w = *h = 1; }
void gv_window_swap(void) { }

#endif
