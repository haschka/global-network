#include "render.h"

#include <math.h>
#include <stdlib.h>

static void reserve(batch_t *b, int nv, int ni) {
    if (b->nv + nv > b->cv) {
        b->cv = (b->nv + nv) * 2 + 1024;
        b->v = realloc(b->v, sizeof(SDL_Vertex) * b->cv);
    }
    if (b->ni + ni > b->ci) {
        b->ci = (b->ni + ni) * 2 + 2048;
        b->idx = realloc(b->idx, sizeof(int) * b->ci);
    }
}

static inline int vtx(batch_t *b, float x, float y, rgb_t c, float a) {
    if (a < 0) a = 0;
    if (a > 1) a = 1;
    SDL_Vertex *v = &b->v[b->nv];
    v->position.x = x;
    v->position.y = y;
    v->color.r = (Uint8)(c.r * 255);
    v->color.g = (Uint8)(c.g * 255);
    v->color.b = (Uint8)(c.b * 255);
    v->color.a = (Uint8)(a * 255);
    v->tex_coord.x = v->tex_coord.y = 0;
    return b->nv++;
}

static inline void tri(batch_t *b, int i0, int i1, int i2) {
    b->idx[b->ni++] = i0;
    b->idx[b->ni++] = i1;
    b->idx[b->ni++] = i2;
}

void batch_flush(SDL_Renderer *r, batch_t *b, SDL_BlendMode mode) {
    if (b->ni > 0) {
        SDL_SetRenderDrawBlendMode(r, mode);
        SDL_RenderGeometry(r, NULL, b->v, b->nv, b->idx, b->ni);
    }
    b->nv = b->ni = 0;
}

void batch_free(batch_t *b) {
    free(b->v);
    free(b->idx);
    b->v = NULL;
    b->idx = NULL;
    b->nv = b->ni = b->cv = b->ci = 0;
}

void glow_line(batch_t *b, float x0, float y0, float x1, float y1, rgb_t c, float a, float core, float glow) {
    float dx = x1 - x0, dy = y1 - y0;
    float len = sqrtf(dx * dx + dy * dy);
    if (len < 1e-3f || a <= 0.004f) return;
    float ux = dx / len, uy = dy / len;
    float nx = -uy, ny = ux;
    /* extend slightly along the line so joints overlap */
    float ex = ux * core * 0.5f, ey = uy * core * 0.5f;
    x0 -= ex; y0 -= ey; x1 += ex; y1 += ey;
    reserve(b, 10, 18);
    if (glow > 0) {
        float ga = a * 0.38f;
        int a0 = vtx(b, x0 + nx * glow, y0 + ny * glow, c, 0);
        int b0 = vtx(b, x0, y0, c, ga);
        int c0 = vtx(b, x0 - nx * glow, y0 - ny * glow, c, 0);
        int a1 = vtx(b, x1 + nx * glow, y1 + ny * glow, c, 0);
        int b1 = vtx(b, x1, y1, c, ga);
        int c1 = vtx(b, x1 - nx * glow, y1 - ny * glow, c, 0);
        tri(b, a0, b0, b1); tri(b, a0, b1, a1);
        tri(b, b0, c0, c1); tri(b, b0, c1, b1);
    }
    rgb_t hc = mix(c, rgb(1, 1, 1), 0.35f);
    int p0 = vtx(b, x0 + nx * core, y0 + ny * core, hc, a);
    int p1 = vtx(b, x0 - nx * core, y0 - ny * core, hc, a);
    int p2 = vtx(b, x1 + nx * core, y1 + ny * core, hc, a);
    int p3 = vtx(b, x1 - nx * core, y1 - ny * core, hc, a);
    tri(b, p0, p1, p3); tri(b, p0, p3, p2);
}

void solid_tri(batch_t *b, float x0, float y0, float x1, float y1, float x2, float y2,
               rgb_t c0, float a0, rgb_t c1, float a1, rgb_t c2, float a2) {
    reserve(b, 3, 3);
    int i0 = vtx(b, x0, y0, c0, a0);
    int i1 = vtx(b, x1, y1, c1, a1);
    int i2 = vtx(b, x2, y2, c2, a2);
    tri(b, i0, i1, i2);
}

void vgrad_quad(batch_t *b, float x, float y, float w, float h, rgb_t c, float at, float ab) {
    reserve(b, 4, 6);
    int i0 = vtx(b, x, y, c, at);
    int i1 = vtx(b, x + w, y, c, at);
    int i2 = vtx(b, x + w, y + h, c, ab);
    int i3 = vtx(b, x, y + h, c, ab);
    tri(b, i0, i1, i2); tri(b, i0, i2, i3);
}

void solid_quad(batch_t *b, float x, float y, float w, float h, rgb_t c, float a) {
    vgrad_quad(b, x, y, w, h, c, a, a);
}

void ring(batch_t *b, float cx, float cy, float r0, float r1, rgb_t c0, float a0, rgb_t c1, float a1, int seg) {
    reserve(b, (seg + 1) * 2, seg * 6);
    int base = b->nv;
    for (int i = 0; i <= seg; i++) {
        float t = (float)i / seg * 6.2831853f;
        float cs = cosf(t), sn = sinf(t);
        vtx(b, cx + cs * r0, cy + sn * r0, c0, a0);
        vtx(b, cx + cs * r1, cy + sn * r1, c1, a1);
    }
    for (int i = 0; i < seg; i++) {
        int k = base + i * 2;
        tri(b, k, k + 1, k + 3);
        tri(b, k, k + 3, k + 2);
    }
}

SDL_Texture *make_dot_texture(SDL_Renderer *r) {
    const int S = 128;
    SDL_Surface *s = SDL_CreateRGBSurfaceWithFormat(0, S, S, 32, SDL_PIXELFORMAT_RGBA32);
    Uint32 *px = s->pixels;
    for (int y = 0; y < S; y++)
        for (int x = 0; x < S; x++) {
            float dx = (x + 0.5f - S / 2.f) / (S / 2.f), dy = (y + 0.5f - S / 2.f) / (S / 2.f);
            float d2 = dx * dx + dy * dy;
            float a = expf(-d2 * 9.f) * 0.75f + expf(-d2 * 60.f) * 0.6f;
            if (d2 >= 1) a = 0;
            else a *= (1 - d2);
            if (a > 1) a = 1;
            Uint8 A = (Uint8)(a * 255);
            px[y * (s->pitch / 4) + x] = SDL_MapRGBA(s->format, 255, 255, 255, A);
        }
    SDL_Texture *t = SDL_CreateTextureFromSurface(r, s);
    SDL_FreeSurface(s);
    SDL_SetTextureBlendMode(t, SDL_BLENDMODE_ADD);
    return t;
}

void draw_dot(SDL_Renderer *r, SDL_Texture *dot, float x, float y, float radius, rgb_t c, float a) {
    if (a <= 0.004f || radius < 0.5f) return;
    if (a > 1) a = 1;
    SDL_SetTextureColorMod(dot, (Uint8)(c.r * 255), (Uint8)(c.g * 255), (Uint8)(c.b * 255));
    SDL_SetTextureAlphaMod(dot, (Uint8)(a * 255));
    SDL_FRect d = { x - radius, y - radius, radius * 2, radius * 2 };
    SDL_RenderCopyF(r, dot, NULL, &d);
}
