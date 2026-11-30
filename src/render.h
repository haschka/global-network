#ifndef RENDER_H
#define RENDER_H

#include <SDL2/SDL.h>

typedef struct {
    SDL_Vertex *v;
    int nv, cv;
    int *idx;
    int ni, ci;
} batch_t;

typedef struct { float r, g, b; } rgb_t;

void batch_flush(SDL_Renderer *r, batch_t *b, SDL_BlendMode mode);
void batch_free(batch_t *b);

/* additive neon line: a = intensity 0..1, core = core half width, glow = glow half width */
void glow_line(batch_t *b, float x0, float y0, float x1, float y1, rgb_t c, float a, float core, float glow);
void solid_tri(batch_t *b, float x0, float y0, float x1, float y1, float x2, float y2,
               rgb_t c0, float a0, rgb_t c1, float a1, rgb_t c2, float a2);
void solid_quad(batch_t *b, float x, float y, float w, float h, rgb_t c, float a);
void vgrad_quad(batch_t *b, float x, float y, float w, float h, rgb_t c, float atop, float abot);
/* ring between radii r0 and r1, alpha a0 at r0 fading to a1 at r1 */
void ring(batch_t *b, float cx, float cy, float r0, float r1, rgb_t c0, float a0, rgb_t c1, float a1, int seg);

SDL_Texture *make_dot_texture(SDL_Renderer *r);
void draw_dot(SDL_Renderer *r, SDL_Texture *dot, float x, float y, float radius, rgb_t c, float a);

static inline rgb_t rgb(float r, float g, float b) { rgb_t c = { r, g, b }; return c; }
static inline rgb_t mix(rgb_t a, rgb_t b, float t) {
    rgb_t c = { a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t };
    return c;
}

#endif
