#ifndef FONT_H
#define FONT_H

#include <SDL2/SDL.h>
#include "render.h"

typedef struct {
    int x, y, w, h;   /* cell in atlas (includes padding) */
    int bx, by;       /* offset of cell from pen position / baseline */
    int adv;
} glyph_t;

typedef struct {
    SDL_Texture *tex, *glow;
    int px, ascent, line_h, adv;
    glyph_t g[96];
} font_t;

/* finds a font file through fontconfig */
int font_find(const char *pattern, char *out, size_t n);
int font_load(font_t *f, SDL_Renderer *r, const char *path, int px);
void font_free(font_t *f);
/* draws text with its top-left at (x,y), returns the advance */
float text(SDL_Renderer *r, font_t *f, float x, float y, const char *s, rgb_t c, float a, float glow);
float text_w(font_t *f, const char *s);
/* right aligned at x */
float text_r(SDL_Renderer *r, font_t *f, float x, float y, const char *s, rgb_t c, float a, float glow);

#endif
