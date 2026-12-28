/*
 * window.h - A window with an OpenGL context, for uam-gfx-view on a machine with a display. Built
 * with SDL2; without it gv_window_open says so.
 */
#ifndef GFX_VIEW_WINDOW_H
#define GFX_VIEW_WINDOW_H

#include <stdbool.h>
#include <stddef.h>

/* Open it, w x h, its context current and `gl` loaded. False, with the reason in `why`. */
bool gv_window_open(const char *title, int w, int h, char *why, size_t n);
void gv_window_close(void);
/* Take the window's events. False: the user closed it (or pressed Escape or q). */
bool gv_window_events(void);
void gv_window_size(int *w, int *h);        /* in pixels */
void gv_window_swap(void);                  /* what was drawn is seen */

#endif /* GFX_VIEW_WINDOW_H */
