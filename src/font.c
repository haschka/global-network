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

static const unsigned extra[FONT_NEXTRA] = {
    0x2013, 0x2014, 0x2026, 0x2022, 0x2018, 0x2019, 0x201C, 0x201D,
    0x2190, 0x2191, 0x2192, 0x2193, 0x25B2, 0x25BC, 0x20AC,
};
/* U+FFFD is not in the table: a code point without a glyph is drawn as '?' */

static unsigned slot_cp(int i) {
    if (i < FONT_ASCII) return 0x20 + (unsigned)i;
    if (i < FONT_ASCII + FONT_LATIN) return 0xA0 + (unsigned)(i - FONT_ASCII);
    return extra[i - FONT_ASCII - FONT_LATIN];
}

static int slot_of(unsigned cp) {
    if (cp >= 0x20 && cp < 0x7F) return (int)cp - 0x20;
    if (cp >= 0xA0 && cp < 0x180) return FONT_ASCII + (int)(cp - 0xA0);
    for (int i = 0; i < FONT_NEXTRA; i++)
        if (extra[i] == cp) return FONT_ASCII + FONT_LATIN + i;
    return -1;
}

static const glyph_t *glyph(const font_t *f, unsigned cp) {
    int i = slot_of(cp);
    if (i < 0 || !f->g[i].present) i = '?' - 0x20;
    return &f->g[i];
}

unsigned utf8_next(const char **sp) {
    const unsigned char *s = (const unsigned char *)*sp;
    unsigned c = s[0], cp;
    int n;
    if (c < 0x80) { *sp += 1; return c; }
    if ((c & 0xE0) == 0xC0) cp = c & 0x1F, n = 1;
    else if ((c & 0xF0) == 0xE0) cp = c & 0x0F, n = 2;
    else if ((c & 0xF8) == 0xF0) cp = c & 0x07, n = 3;
    else { *sp += 1; return 0xFFFD; }
    for (int k = 1; k <= n; k++) {
        if ((s[k] & 0xC0) != 0x80) { *sp += k; return 0xFFFD; }
        cp = cp << 6 | (s[k] & 0x3F);
    }
    *sp += n + 1;
    return cp;
}

/* The atlas: every glyph's bitmap packed on shelves, one alpha texture tinted at draw time.
 * Packed tight, it is about a megabyte at DejaVu Sans Mono 8 and 290 dpi, and a few at the
 * largest text scale. */
int font_load(font_t *f, SDL_Renderer *r, const char *path, int px, int ascii_only) {
    memset(f, 0, sizeof *f);
    FT_Library lib;
    FT_Face face;
    if (FT_Init_FreeType(&lib)) return 0;
    if (FT_New_Face(lib, path, 0, &face)) { FT_Done_FreeType(lib); return 0; }
    FT_Set_Pixel_Sizes(face, 0, px);
    f->px = px;
    f->ascent = face->size->metrics.ascender >> 6;
    f->line_h = face->size->metrics.height >> 6;

    const int ng = ascii_only ? FONT_ASCII : FONT_NGLYPH, gap = 1;
    long area = 0;
    int maxw = 1;
    /* pass 1: metrics, and a width for the atlas near the square of the area */
    for (int i = 0; i < ng; i++) {
        unsigned cp = slot_cp(i);
        glyph_t *g = &f->g[i];
        if (cp != ' ' && !FT_Get_Char_Index(face, cp)) continue;
        if (FT_Load_Char(face, cp, FT_LOAD_DEFAULT)) continue;
        FT_GlyphSlot gs = face->glyph;
        g->present = 1;
        g->adv = (int)(gs->advance.x >> 6);
        g->w = (int)((gs->metrics.width >> 6) + 2);   /* rendering may round up a pixel */
        g->h = (int)((gs->metrics.height >> 6) + 2);
        area += (long)(g->w + gap) * (g->h + gap);
        if (g->w > maxw) maxw = g->w;
        if (cp == 'M') f->adv = g->adv;
    }
    int W = (int)ceil(sqrt((double)area) * 1.1);
    if (W < maxw + gap) W = maxw + gap;
    /* pass 2: render, packing left to right on shelves */
    int sx = 0, sy = 0, shelf = 0, cap = 0;
    unsigned char *pix = NULL;
    for (int i = 0; i < ng; i++) {
        glyph_t *g = &f->g[i];
        if (!g->present) continue;
        if (FT_Load_Char(face, slot_cp(i), FT_LOAD_RENDER)) { g->present = 0; continue; }
        FT_GlyphSlot gs = face->glyph;
        FT_Bitmap *bm = &gs->bitmap;
        g->w = (int)bm->width;
        g->h = (int)bm->rows;
        g->bx = gs->bitmap_left;
        g->by = gs->bitmap_top;
        if (sx + g->w + gap > W) sx = 0, sy += shelf, shelf = 0;
        g->x = sx, g->y = sy;
        if (sy + g->h + gap > cap) {
            int ncap = (sy + g->h + gap) * 2;
            unsigned char *np = realloc(pix, (size_t)W * ncap);
            if (!np) { free(pix); FT_Done_Face(face); FT_Done_FreeType(lib); return 0; }
            memset(np + (size_t)W * cap, 0, (size_t)W * (ncap - cap));
            pix = np, cap = ncap;
        }
        for (int y = 0; y < g->h; y++)
            memcpy(pix + (size_t)(sy + y) * W + sx, bm->buffer + y * bm->pitch, (size_t)g->w);
        sx += g->w + gap;
        if (g->h + gap > shelf) shelf = g->h + gap;
    }
    FT_Done_Face(face);
    FT_Done_FreeType(lib);
    int H = sy + shelf;
    if (H < 1) H = 1;
    if (!f->g['?' - 0x20].present) { free(pix); return 0; }

    SDL_Surface *s1 = SDL_CreateRGBSurfaceWithFormat(0, W, H, 32, SDL_PIXELFORMAT_RGBA32);
    if (!s1) { free(pix); return 0; }
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++)
            ((Uint32 *)s1->pixels)[y * (s1->pitch / 4) + x] =
                SDL_MapRGBA(s1->format, 255, 255, 255, pix && y < cap ? pix[(size_t)y * W + x] : 0);
    free(pix);
    f->tex = SDL_CreateTextureFromSurface(r, s1);
    SDL_FreeSurface(s1);
    if (!f->tex) return 0;
    SDL_SetTextureBlendMode(f->tex, SDL_BLENDMODE_BLEND);
    f->atlas_w = W, f->atlas_h = H;
    return 1;
}

void font_free(font_t *f) {
    if (f->tex) SDL_DestroyTexture(f->tex);
    f->tex = NULL;
}

float text_w(font_t *f, const char *s) {
    float w = 0;
    while (*s) w += glyph(f, utf8_next(&s))->adv;
    return w;
}

float text(SDL_Renderer *r, font_t *f, float x, float y, const char *s, rgb_t c, float a) {
    float base = floorf(y) + f->ascent, x0 = floorf(x), px = x0;
    if (a > 1) a = 1;
    SDL_SetTextureColorMod(f->tex, (Uint8)(c.r * 255), (Uint8)(c.g * 255), (Uint8)(c.b * 255));
    SDL_SetTextureAlphaMod(f->tex, (Uint8)(a * 255));
    while (*s) {
        unsigned cp = utf8_next(&s);
        const glyph_t *g = glyph(f, cp);
        if (cp != ' ' && g->w > 0) {
            SDL_Rect src = { g->x, g->y, g->w, g->h };
            SDL_FRect dst = { px + g->bx, base - g->by, (float)g->w, (float)g->h };
            SDL_RenderCopyF(r, f->tex, &src, &dst);
        }
        px += g->adv;
    }
    return px - x0;
}

float text_r(SDL_Renderer *r, font_t *f, float x, float y, const char *s, rgb_t c, float a) {
    float w = text_w(f, s);
    text(r, f, x - w, y, s, c, a);
    return w;
}
