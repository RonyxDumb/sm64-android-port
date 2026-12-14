#ifndef DROID_GFX_GL_H
#define DROID_GFX_GL_H

#include <GLES3/gl3.h>
#include <stdbool.h>
#include <stdint.h>

/* Shared GL helpers between the N64 renderer and the 2D overlay. */
GLuint gl_compile_program(const char *vs, const char *fs);

/* Size of the window/surface in pixels. */
extern int gScreenWidth, gScreenHeight;

/* Overlay pass (called by the renderer after the game image is on screen). */
void gfx_overlay_init(void);
void gfx_overlay_begin(void);
void gfx_present_game(void);

#endif
