#include "font.h"

#include <fontconfig/fontconfig.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int font_find(const char *pattern, char *out, size_t n) {
    int ok = 0;
    if (!FcInit()) return 0;
    FcPattern *p = FcNameParse((const FcChar8 *)pattern);
    FcConfigSubstitute(NULL, p, FcMatchPattern);
    FcDefaultSubstitute(p);
    FcResult res;
    FcPattern *m = FcFontMatch(NULL, p, &res);
    if (m) {
        FcChar8 *file = NULL;
        if (FcPatternGetString(m, FC_FILE, 0, &file) == FcResultMatch) {
            snprintf(out, n, "%s", (const char *)file);
            ok = 1;
        }
        FcPatternDestroy(m);
    }
    FcPatternDestroy(p);
    return ok;
}

static void box_blur(float *img, int w, int h, int r) {
    float *tmp = malloc(sizeof(float) * (w > h ? w : h));
    for (int y = 0; y < h; y++) {
        float *row = img + y * w;
        for (int x = 0; x < w; x++) {
            float s = 0;
            int c = 0;
            for (int k = -r; k <= r; k++) {
                int xx = x + k;
                if (xx >= 0 && xx < w) s += row[xx];
                c++;
            }
            tmp[x] = s / c;
        }
        memcpy(row, tmp, sizeof(float) * w);
    }
    for (int x = 0; x < w; x++) {
        for (int y = 0; y < h; y++) {
            float s = 0;
            int c = 0;
            for (int k = -r; k <= r; k++) {
                int yy = y + k;
                if (yy >= 0 && yy < h) s += img[yy * w + x];
                c++;
            }
            tmp[y] = s / c;
        }
        for (int y = 0; y < h; y++) img[y * w + x] = tmp[y];
    }
    free(tmp);
}

int font_load(font_t *f, SDL_Renderer *r, const char *path, int px) {
    memset(f, 0, sizeof *f);
    FT_Library lib;
    FT_Face face;
    if (FT_Init_FreeType(&lib)) return 0;
    if (FT_New_Face(lib, path, 0, &face)) { FT_Done_FreeType(lib); return 0; }
    FT_Set_Pixel_Sizes(face, 0, px);
    f->px = px;
    f->ascent = face->size->metrics.ascender >> 6;
    f->line_h = face->size->metrics.height >> 6;

    int pad = px / 3 + 2;
    int maxw = 0, maxh = 0;
    for (int c = 32; c < 127; c++) {
        if (FT_Load_Char(face, c, FT_LOAD_RENDER)) continue;
        FT_Bitmap *bm = &face->glyph->bitmap;
        if ((int)bm->width > maxw) maxw = bm->width;
        if ((int)bm->rows > maxh) maxh = bm->rows;
    }
    int cw = maxw + 2 * pad, ch = maxh + 2 * pad;
    int cols = 16, rows = 6;
    int W = cw * cols, H = ch * rows;
    float *core = calloc((size_t)W * H, sizeof(float));
    float *cell = malloc(sizeof(float) * cw * ch);
    float *glow = calloc((size_t)W * H, sizeof(float));

    for (int c = 32; c < 127; c++) {
        glyph_t *g = &f->g[c - 32];
        int i = c - 32;
        g->x = (i % cols) * cw;
        g->y = (i / cols) * ch;
        if (FT_Load_Char(face, c, FT_LOAD_RENDER)) continue;
        FT_GlyphSlot gs = face->glyph;
        FT_Bitmap *bm = &gs->bitmap;
        g->w = bm->width + 2 * pad;
        g->h = bm->rows + 2 * pad;
        g->bx = gs->bitmap_left - pad;
        g->by = gs->bitmap_top + pad;
        g->adv = gs->advance.x >> 6;
        if (c == 'M') f->adv = g->adv;
        for (int y = 0; y < (int)bm->rows; y++)
            for (int x = 0; x < (int)bm->width; x++)
                core[(g->y + pad + y) * W + g->x + pad + x] = bm->buffer[y * bm->pitch + x] / 255.f;
        /* glow: blur this cell in isolation */
        for (int y = 0; y < g->h; y++)
            for (int x = 0; x < g->w; x++) cell[y * g->w + x] = core[(g->y + y) * W + g->x + x];
        int br = pad / 3 > 1 ? pad / 3 : 1;
        for (int k = 0; k < 3; k++) box_blur(cell, g->w, g->h, br);
        for (int y = 0; y < g->h; y++)
            for (int x = 0; x < g->w; x++) {
                float v = cell[y * g->w + x] * 2.2f;
                glow[(g->y + y) * W + g->x + x] = v > 1 ? 1 : v;
            }
    }
    FT_Done_Face(face);
    FT_Done_FreeType(lib);

    SDL_Surface *s1 = SDL_CreateRGBSurfaceWithFormat(0, W, H, 32, SDL_PIXELFORMAT_RGBA32);
    SDL_Surface *s2 = SDL_CreateRGBSurfaceWithFormat(0, W, H, 32, SDL_PIXELFORMAT_RGBA32);
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            ((Uint32 *)s1->pixels)[y * (s1->pitch / 4) + x] =
                SDL_MapRGBA(s1->format, 255, 255, 255, (Uint8)(core[y * W + x] * 255));
            ((Uint32 *)s2->pixels)[y * (s2->pitch / 4) + x] =
                SDL_MapRGBA(s2->format, 255, 255, 255, (Uint8)(glow[y * W + x] * 255));
        }
    f->tex = SDL_CreateTextureFromSurface(r, s1);
    f->glow = SDL_CreateTextureFromSurface(r, s2);
    SDL_SetTextureBlendMode(f->tex, SDL_BLENDMODE_BLEND);
    SDL_SetTextureBlendMode(f->glow, SDL_BLENDMODE_ADD);
    SDL_FreeSurface(s1);
    SDL_FreeSurface(s2);
    free(core);
    free(glow);
    free(cell);
    return 1;
}

void font_free(font_t *f) {
    if (f->tex) SDL_DestroyTexture(f->tex);
    if (f->glow) SDL_DestroyTexture(f->glow);
    f->tex = f->glow = NULL;
}

float text_w(font_t *f, const char *s) {
    float w = 0;
    for (; *s; s++) {
        unsigned c = (unsigned char)*s;
        if (c < 32 || c > 126) c = '?';
        w += f->g[c - 32].adv;
    }
    return w;
}

float text(SDL_Renderer *r, font_t *f, float x, float y, const char *s, rgb_t c, float a, float glow) {
    float base = floorf(y) + f->ascent;
    float x0 = floorf(x);
    Uint8 R = (Uint8)(c.r * 255), G = (Uint8)(c.g * 255), B = (Uint8)(c.b * 255);
    if (a > 1) a = 1;
    if (glow > 0) {
        float ga = a * glow;
        if (ga > 1) ga = 1;
        SDL_SetTextureColorMod(f->glow, R, G, B);
        SDL_SetTextureAlphaMod(f->glow, (Uint8)(ga * 255));
        float px = x0;
        for (const char *p = s; *p; p++) {
            unsigned ch = (unsigned char)*p;
            if (ch < 32 || ch > 126) ch = '?';
            glyph_t *g = &f->g[ch - 32];
            if (ch != ' ') {
                SDL_Rect src = { g->x, g->y, g->w, g->h };
                SDL_FRect dst = { px + g->bx, base - g->by, g->w, g->h };
                SDL_RenderCopyF(r, f->glow, &src, &dst);
            }
            px += g->adv;
        }
    }
    rgb_t hc = glow > 0 ? mix(c, rgb(1, 1, 1), 0.45f) : c;
    SDL_SetTextureColorMod(f->tex, (Uint8)(hc.r * 255), (Uint8)(hc.g * 255), (Uint8)(hc.b * 255));
    SDL_SetTextureAlphaMod(f->tex, (Uint8)(a * 255));
    float px = x0;
    for (const char *p = s; *p; p++) {
        unsigned ch = (unsigned char)*p;
        if (ch < 32 || ch > 126) ch = '?';
        glyph_t *g = &f->g[ch - 32];
        if (ch != ' ') {
            SDL_Rect src = { g->x, g->y, g->w, g->h };
            SDL_FRect dst = { px + g->bx, base - g->by, g->w, g->h };
            SDL_RenderCopyF(r, f->tex, &src, &dst);
        }
        px += g->adv;
    }
    return px - x0;
}

float text_r(SDL_Renderer *r, font_t *f, float x, float y, const char *s, rgb_t c, float a, float glow) {
    float w = text_w(f, s);
    text(r, f, x - w, y, s, c, a, glow);
    return w;
}
