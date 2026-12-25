#ifndef FONT_H
#define FONT_H

#include <SDL2/SDL.h>
#include "render.h"

/* The glyphs an atlas holds: printable ASCII, Latin-1 Supplement and Latin Extended-A
 * (U+00A0-U+017F: city names such as München, São Paulo, Kraków), and the punctuation the
 * interface writes (– — … ← ↑ → ↓ ▲ ▼ • quotes €). Anything else is drawn as '?'. */
#define FONT_ASCII   95                       /* U+0020-U+007E */
#define FONT_LATIN   (0x180 - 0xA0)           /* U+00A0-U+017F */
#define FONT_NEXTRA  15
#define FONT_NGLYPH  (FONT_ASCII + FONT_LATIN + FONT_NEXTRA)

typedef struct {
    int x, y, w, h;   /* the glyph's bitmap in the atlas */
    int bx, by;       /* its offset from the pen position / baseline */
    int adv;
    int present;      /* the font has it */
} glyph_t;

typedef struct {
    SDL_Texture *tex;
    int px, ascent, line_h, adv;
    int atlas_w, atlas_h;
    glyph_t g[FONT_NGLYPH];
} font_t;

/* finds a font file through fontconfig */
int font_find(const char *pattern, char *out, size_t n);
/* ascii_only: only U+0020-U+007E (the big numbers need no more) */
int font_load(font_t *f, SDL_Renderer *r, const char *path, int px, int ascii_only);
void font_free(font_t *f);
/* the next code point of UTF-8 text, advancing *s; malformed bytes give U+FFFD */
unsigned utf8_next(const char **s);
/* draws UTF-8 text with its top-left at (x,y), returns the advance */
float text(SDL_Renderer *r, font_t *f, float x, float y, const char *s, rgb_t c, float a);
float text_w(font_t *f, const char *s);
/* right aligned at x */
float text_r(SDL_Renderer *r, font_t *f, float x, float y, const char *s, rgb_t c, float a);

#endif
