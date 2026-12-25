/* netglobe - live network monitor
 *
 * raw packet capture -> per remote host accounting -> local GeoIP lookup
 * -> neon wireframe globe with pulses, arcs and a live host table (SDL2)
 *
 * The interface is the one of nebu, pinsel, veda and xfiles: black, white text, #66ccff,
 * DejaVu Sans Mono 8 at Xft.dpi with every length derived from its line height, a top bar
 * and an echo area / minibuffer at the bottom, emacs keys and M-x.
 */
#define _GNU_SOURCE
#include <SDL2/SDL.h>
#include <SDL2/SDL_syswm.h>
#include <X11/Xlib.h>
#include <X11/Xresource.h>
#include <X11/Xutil.h>
#include <arpa/inet.h>
#include <ctype.h>
#include <getopt.h>
#include <ifaddrs.h>
#include <libgen.h>
#include <limits.h>
#include <math.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "capture.h"
#include "font.h"
#include "geo.h"
#include "mmdb.h"
#include "render.h"

#define HIST 240           /* samples of history (0.5 s each => 2 min) */
#define TICK 0.5
#define MAX_MARKERS 700

#define HEX(h) { ((h) >> 16 & 0xff) / 255.0f, ((h) >> 8 & 0xff) / 255.0f, ((h) & 0xff) / 255.0f }

/* the palette of nebu, pinsel, veda, xfiles and ~/.Xresources */
static const rgb_t
    c_bg      = HEX(0x000000),
    c_fg      = HEX(0xffffff),
    c_text    = HEX(0xe6e6e6),
    c_dim     = HEX(0x7a7a7a),
    c_grid    = HEX(0x1c1c1c),
    c_hdr_sel = HEX(0x0f2a38),
    c_region  = HEX(0x245a75),
    c_accent  = HEX(0x66ccff),
    c_warn    = HEX(0xffff66),
    c_error   = HEX(0xff6666),
    c_ok      = HEX(0x66ff66),
    c_magenta = HEX(0xcc66ff);
#define SEL_FILL_A 0.16f              /* c_sel_fill: c_accent at this alpha */

/* the globe: inbound in the accent, outbound in yellow, as xosview shows net in/out */
#define C_RX    c_accent
#define C_TX    c_warn
#define C_COAST c_accent
#define C_GRID  c_accent
#define C_HUD   c_accent
#define C_WHITE c_fg

#define DEFAULT_FONT "DejaVu Sans Mono"
#define FONT_PT 8.0

typedef struct {
    float cl, sl, cp, sp, cx, cy, R;
} proj_t;

typedef struct {
    host_t h;
    float w[3];
} vhost_t;

typedef struct {
    SDL_Window *win;
    SDL_Renderer *ren;
    int W, H;
    float s;               /* scale of the globe's strokes: line_h / 24 */
    font_t fs, fb;         /* the interface font, and twice its size for the two rates */
    char fontpath[PATH_MAX];
    double dpi, ui_scale;  /* Xft.dpi, and C-x C-= / C-x C-- */
    float line_h, char_w, pad, row_h, bar_h, lw;
    int focused;
    SDL_Texture *dot;
    batch_t add, blend;
    outline_t coast;
    mmdb_t db;
    int have_db;
    net_t net;

    vhost_t *view;
    int nview;
    int *rows;
    int nrows;
    double max_rate;
    int active_hosts, countries;

    double hist_rx[HIST], hist_tx[HIST];
    int hist_pos;
    double rate_rx, rate_tx;
    uint64_t prev_rx, prev_tx;
    uint64_t tot_rx, tot_tx, tot_rxp, tot_txp;
    double last_tick;
    int ticks;

    float lam0, phi0, zoom;
    float vlam, vphi;
    int dragging, drag_moved;
    float drag_x, drag_y;
    double last_interact;
    int autorot;
    int focus;
    float focus_lam, focus_phi;

    int sel_valid;
    uint8_t sel_addr[16];
    int hover_row;

    int scroll;
    SDL_FRect table_rect;
    float row_y0, row_h2;   /* the first row of the host table, and the height of one */
    int rows_visible;
    SDL_FRect globe_rect;
    float gcx, gcy, gR;

    int home_valid;
    float home_w[3];
    double home_lat, home_lon;
    char home_label[96];

    int show_lan, show_arcs;
    int help_open;
    float help_scroll;
    double t0;
    float stars[400][3];
} app_t;

/* ------------------------------------------------------------------ */
/* helpers                                                              */

static void fmt_bytes(double b, char *out, size_t n) {
    static const char *u[] = { "B", "kB", "MB", "GB", "TB", "PB" };
    int i = 0;
    while (b >= 1000 && i < 5) { b /= 1000; i++; }
    if (i == 0) snprintf(out, n, "%.0f %s", b, u[i]);
    else if (b < 10) snprintf(out, n, "%.2f %s", b, u[i]);
    else if (b < 100) snprintf(out, n, "%.1f %s", b, u[i]);
    else snprintf(out, n, "%.0f %s", b, u[i]);
}

static void fmt_rate(double b, char *out, size_t n) {
    char t[32];
    fmt_bytes(b, t, sizeof t);
    snprintf(out, n, "%s/s", t);
}

static void fmt_age(double s, char *out, size_t n) {
    if (s < 60) snprintf(out, n, "%.0fs", s);
    else if (s < 3600) snprintf(out, n, "%.0fm %02.0fs", floor(s / 60), fmod(s, 60));
    else snprintf(out, n, "%.0fh %02.0fm", floor(s / 3600), fmod(s / 60, 60));
}

static const char *proto_name(int p) {
    switch (p) {
    case 6: return "tcp";
    case 17: return "udp";
    case 1: return "icmp";
    case 58: return "icmp6";
    case 0: return "";
    default: return "ip";
    }
}

/* UTF-8: the start of the code point before / after byte i of s */
static size_t u8_prev(const char *s, size_t i) {
    while (i > 0 && ((unsigned char)s[--i] & 0xC0) == 0x80) {}
    return i;
}

static size_t u8_next(const char *s, size_t i) {
    if (!s[i]) return i;
    while (((unsigned char)s[++i] & 0xC0) == 0x80) {}
    return i;
}

/* ellipsize to width, cutting between code points */
static void fit(font_t *f, const char *s, float maxw, char *out, size_t n) {
    snprintf(out, n, "%s", s);
    if (text_w(f, out) <= maxw) return;
    size_t l = strlen(out);
    while (l > 0) {
        out[l = u8_prev(out, l)] = 0;
        char tmp[512];
        snprintf(tmp, sizeof tmp, "%s\u2026", out);
        if (text_w(f, tmp) <= maxw) { snprintf(out, n, "%s", tmp); return; }
    }
}

static float hash01(const uint8_t *a) {
    uint32_t h = 2166136261u;
    for (int i = 0; i < 16; i++) { h ^= a[i]; h *= 16777619u; }
    return (h & 0xffffff) / (float)0x1000000;
}

static float clampf(float v, float a, float b) { return v < a ? a : v > b ? b : v; }

static float intensity(double rate) {
    if (rate <= 1) return 0;
    return clampf((float)(log10(rate) / 7.0), 0.18f, 1.0f);
}

static int g_proc_mode;
/* "active" = moving bytes right now (capture) or connection seen in the last seconds (proc) */
static int host_active(const host_t *h, double now) {
    if (h->rate_rx + h->rate_tx > 0) return 1;
    return g_proc_mode && now - h->last_seen < 3;
}

static rgb_t host_color(const host_t *h) {
    double r = h->rate_rx, t = h->rate_tx;
    if (r + t <= 0) { r = (double)h->rx; t = (double)h->tx; }
    if (r + t <= 0) return C_HUD;
    return mix(C_RX, C_TX, (float)(t / (r + t)));
}

/* ------------------------------------------------------------------ */
/* projection                                                           */

static inline void project(const proj_t *P, const float w[3], float sc, float *ox, float *oy, float *oz, float *od) {
    float x = w[0] * P->cl - w[2] * P->sl;
    float z0 = w[0] * P->sl + w[2] * P->cl;
    float y = w[1] * P->cp - z0 * P->sp;
    float z = w[1] * P->sp + z0 * P->cp;
    *ox = P->cx + P->R * sc * x;
    *oy = P->cy - P->R * sc * y;
    *oz = z;
    if (od) *od = sc * sqrtf(x * x + y * y);
}

static inline int visible(float z, float planar) { return z > 0 || planar > 1.0f; }

static void cross3(const float a[3], const float b[3], float o[3]) {
    o[0] = a[1] * b[2] - a[2] * b[1];
    o[1] = a[2] * b[0] - a[0] * b[2];
    o[2] = a[0] * b[1] - a[1] * b[0];
}

static void norm3(float v[3]) {
    float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (l > 1e-9f) { v[0] /= l; v[1] /= l; v[2] /= l; }
}

static float dot3(const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

/* point on the elevated great circle arc from a to b, t in [0,1] */
static float arc_point(const float a[3], const float b[3], float theta, float t, float o[3]) {
    if (theta < 1e-4f) { memcpy(o, b, sizeof(float) * 3); return 1; }
    float st = sinf(theta);
    float ka = sinf((1 - t) * theta) / st, kb = sinf(t * theta) / st;
    for (int i = 0; i < 3; i++) o[i] = a[i] * ka + b[i] * kb;
    return 1.0f + (0.03f + 0.28f * theta / (float)M_PI) * sinf((float)M_PI * t);
}

/* ------------------------------------------------------------------ */
/* data refresh                                                         */

static int cmp_view(const void *a, const void *b) {
    const vhost_t *x = a, *y = b;
    double rx = x->h.rate_rx + x->h.rate_tx, ry = y->h.rate_rx + y->h.rate_tx;
    if (rx != ry) return rx < ry ? 1 : -1;
    if (fabs(x->h.last_seen - y->h.last_seen) > 1.0) return x->h.last_seen < y->h.last_seen ? 1 : -1;
    uint64_t tx = x->h.rx + x->h.tx, ty = y->h.rx + y->h.tx;
    return tx < ty ? 1 : tx > ty ? -1 : 0;
}

static void rebuild_rows(app_t *A) {
    A->nrows = 0;
    for (int i = 0; i < A->nview; i++) {
        if (!A->show_lan && A->view[i].h.geo_state == GEO_LAN) continue;
        A->rows[A->nrows++] = i;
    }
}

static void tick(app_t *A, double now) {
    net_t *n = &A->net;
    double dt = now - A->last_tick;
    if (dt <= 0) dt = TICK;
    pthread_mutex_lock(&n->lock);
    uint64_t rx = n->rx, tx = n->tx;
    A->tot_rx = rx; A->tot_tx = tx; A->tot_rxp = n->rxp; A->tot_txp = n->txp;
    for (int i = 0; i < n->nhosts; i++) {
        host_t *h = &n->hosts[i];
        double ir = (double)(h->rx - h->prev_rx) / dt;
        double it = (double)(h->tx - h->prev_tx) / dt;
        h->prev_rx = h->rx;
        h->prev_tx = h->tx;
        h->rate_rx = h->rate_rx * 0.4 + ir * 0.6;
        h->rate_tx = h->rate_tx * 0.4 + it * 0.6;
        if (h->rate_rx < 0.5) h->rate_rx = 0;
        if (h->rate_tx < 0.5) h->rate_tx = 0;
        if (h->rate_rx + h->rate_tx > h->peak) h->peak = h->rate_rx + h->rate_tx;
        if (h->geo_state == GEO_PENDING) {
            if (addr_is_local_scope(h->addr, h->v4)) h->geo_state = GEO_LAN;
            else if (A->have_db && mmdb_lookup(&A->db, h->addr, h->v4, &h->geo)) h->geo_state = GEO_OK;
            else h->geo_state = GEO_UNKNOWN;
        }
    }
    net_prune(n, now, 900.0);
    A->nview = n->nhosts;
    for (int i = 0; i < n->nhosts; i++) A->view[i].h = n->hosts[i];
    pthread_mutex_unlock(&n->lock);

    if (A->ticks > 0) {
        double ir = (double)(rx - A->prev_rx) / dt, it = (double)(tx - A->prev_tx) / dt;
        A->rate_rx = A->rate_rx * 0.3 + ir * 0.7;
        A->rate_tx = A->rate_tx * 0.3 + it * 0.7;
    }
    A->prev_rx = rx;
    A->prev_tx = tx;
    A->hist_rx[A->hist_pos] = A->ticks > 0 ? A->rate_rx : 0;
    A->hist_tx[A->hist_pos] = A->ticks > 0 ? A->rate_tx : 0;
    A->hist_pos = (A->hist_pos + 1) % HIST;
    A->ticks++;
    A->last_tick = now;

    A->max_rate = 1;
    A->active_hosts = 0;
    char seen[256][3];
    int nseen = 0;
    for (int i = 0; i < A->nview; i++) {
        vhost_t *v = &A->view[i];
        if (v->h.geo_state == GEO_OK) latlon_to_vec(v->h.geo.lat, v->h.geo.lon, v->w);
        double r = v->h.rate_rx + v->h.rate_tx;
        if (r > A->max_rate) A->max_rate = r;
        if (now - v->h.last_seen < 10) A->active_hosts++;
        if (v->h.geo_state == GEO_OK && v->h.geo.cc[0] && nseen < 256) {
            int k;
            for (k = 0; k < nseen; k++) if (!strncmp(seen[k], v->h.geo.cc, 2)) break;
            if (k == nseen) { memcpy(seen[nseen], v->h.geo.cc, 2); seen[nseen][2] = 0; nseen++; }
        }
    }
    A->countries = nseen;
    qsort(A->view, A->nview, sizeof(vhost_t), cmp_view);
    rebuild_rows(A);
}

static vhost_t *find_view(app_t *A, const uint8_t *addr) {
    for (int i = 0; i < A->nview; i++)
        if (!memcmp(A->view[i].h.addr, addr, 16)) return &A->view[i];
    return NULL;
}

static void select_host(app_t *A, const host_t *h) {
    memcpy(A->sel_addr, h->addr, 16);
    A->sel_valid = 1;
    if (h->geo_state == GEO_OK) {
        A->focus = 1;
        A->focus_lam = (float)(h->geo.lon * M_PI / 180.0);
        A->focus_phi = clampf((float)(h->geo.lat * M_PI / 180.0), -1.2f, 1.2f);
        A->vlam = A->vphi = 0;
    }
}

/* ------------------------------------------------------------------ */
/* drawing: background + panels                                         */

static void draw_background(app_t *A, double t) {
    SDL_SetRenderDrawColor(A->ren, 0, 0, 0, 255);
    SDL_RenderClear(A->ren);
    batch_t *b = &A->add;
    /* faint stars, nothing else: the background is black as everywhere on this desktop */
    for (int i = 0; i < 400; i++) {
        float tw = 0.5f + 0.5f * sinf((float)t * (0.5f + A->stars[i][2] * 2) + i);
        float x = A->stars[i][0] * A->W, y = A->stars[i][1] * A->H;
        float sz = (0.5f + A->stars[i][2]) * A->s;
        solid_quad(b, x, y, sz, sz, c_fg, (0.05f + 0.20f * tw * A->stars[i][2]));
    }
    batch_flush(A->ren, b, SDL_BLENDMODE_ADD);
}

/* ------------------------------------------------------------------ */
/* flat chrome: rectangles, text in a row, chips, section headings       */

static void fill(app_t *A, float x, float y, float w, float h, rgb_t c, float a) {
    if (w <= 0 || h <= 0) return;
    SDL_SetRenderDrawBlendMode(A->ren, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(A->ren, (Uint8)(c.r * 255), (Uint8)(c.g * 255), (Uint8)(c.b * 255), (Uint8)(a * 255));
    SDL_FRect r = { x, y, w, h };
    SDL_RenderFillRectF(A->ren, &r);
}

/* text vertically centred in a band [y, y+h), cut to maxw (0: no limit); align 1: right edge at x.
 * Returns the width drawn. */
static float label(app_t *A, font_t *f, float x, float y, float h, float maxw, int align, const char *s, rgb_t c) {
    char buf[512];
    if (maxw > 0) fit(f, s, maxw, buf, sizeof buf);
    else snprintf(buf, sizeof buf, "%s", s);
    if (maxw > 0 && maxw < f->adv) return 0;
    float ty = roundf(y + (h - f->line_h) / 2);
    return align ? text_r(A->ren, f, x, ty, buf, c, 1) : text(A->ren, f, x, ty, buf, c, 1);
}

/* a label in a box, the way nebu and pinsel mark the program and a state */
static float chip(app_t *A, float x, float y, float h, const char *s, rgb_t fg, rgb_t bg, int filled) {
    float w = text_w(&A->fs, s) + 2 * A->pad;
    if (filled) fill(A, x, y, w, h, bg, 1);
    label(A, &A->fs, x + A->pad, y, h, 0, 0, s, fg);
    return w;
}

/* "throughput ────": the label dim, a hairline to the right edge */
static void heading(app_t *A, float x, float y, float w, const char *s) {
    float tw = label(A, &A->fs, x, y, A->row_h, w, 0, s, c_dim);
    float gx = x + tw + A->pad;
    fill(A, gx, roundf(y + A->row_h / 2 - A->lw / 2), x + w - gx, A->lw, c_grid, 1);
}

/* ------------------------------------------------------------------ */
/* globe                                                                */

static void draw_globe(app_t *A, double t, double now) {
    float s = A->s;
    proj_t P = { cosf(A->lam0), sinf(A->lam0), cosf(A->phi0), sinf(A->phi0), A->gcx, A->gcy, A->gR };
    float R = A->gR, cx = A->gcx, cy = A->gcy;
    batch_t *ad = &A->add, *bl = &A->blend;

    /* dark disc with a fresnel rim */
    int seg = 128;
    rgb_t cin = rgb(0.0f, 0.0f, 0.0f), cout = rgb(0.03f, 0.08f, 0.10f);
    for (int i = 0; i < seg; i++) {
        float a0 = i * 6.2831853f / seg, a1 = (i + 1) * 6.2831853f / seg;
        solid_tri(bl, cx, cy, cx + cosf(a0) * R, cy + sinf(a0) * R, cx + cosf(a1) * R, cy + sinf(a1) * R,
                  cin, 0.92f, cout, 0.92f, cout, 0.92f);
    }
    batch_flush(A->ren, bl, SDL_BLENDMODE_BLEND);

    ring(ad, cx, cy, R * 0.70f, R, C_COAST, 0, C_COAST, 0.16f, seg);
    ring(ad, cx, cy, R, R * 1.20f, C_COAST, 0.22f, C_COAST, 0, seg);

    /* graticule */
    for (int lat = -60; lat <= 60; lat += 30) {
        float prev[3] = { 0 }, px = 0, py = 0, pz = 0;
        for (int lo = -180; lo <= 180; lo += 4) {
            float w[3], x, y, z;
            latlon_to_vec(lat, lo, w);
            project(&P, w, 1, &x, &y, &z, NULL);
            if (lo > -180) {
                if (z > 0 && pz > 0) glow_line(ad, px, py, x, y, C_GRID, (lat == 0 ? 0.30f : 0.16f) * (0.3f + z), 0.6f * s, 2 * s);
                else if (z <= 0 && pz <= 0) glow_line(ad, px, py, x, y, C_GRID, 0.035f, 0.5f * s, 0);
            }
            px = x; py = y; pz = z;
            memcpy(prev, w, sizeof prev);
        }
    }
    for (int lo = -180; lo < 180; lo += 30) {
        float px = 0, py = 0, pz = 0;
        for (int lat = -88; lat <= 88; lat += 4) {
            float w[3], x, y, z;
            latlon_to_vec(lat, lo, w);
            project(&P, w, 1, &x, &y, &z, NULL);
            if (lat > -88) {
                if (z > 0 && pz > 0) glow_line(ad, px, py, x, y, C_GRID, 0.16f * (0.3f + z), 0.6f * s, 2 * s);
                else if (z <= 0 && pz <= 0) glow_line(ad, px, py, x, y, C_GRID, 0.035f, 0.5f * s, 0);
            }
            px = x; py = y; pz = z;
        }
    }

    /* continents */
    outline_t *o = &A->coast;
    for (int l = 0; l < o->nlines; l++) {
        float px = 0, py = 0, pz = 0;
        for (int i = o->start[l]; i < o->start[l + 1]; i++) {
            float x, y, z;
            project(&P, o->pts + 3 * i, 1, &x, &y, &z, NULL);
            if (i > o->start[l]) {
                if (z > 0 && pz > 0) {
                    float zz = z < pz ? z : pz;
                    glow_line(ad, px, py, x, y, C_COAST, 0.45f + 0.55f * sqrtf(zz), 0.75f * s, 4.5f * s);
                } else if (z <= 0 && pz <= 0) {
                    glow_line(ad, px, py, x, y, C_COAST, 0.10f, 0.55f * s, 0);
                }
            }
            px = x; py = y; pz = z;
        }
    }

    /* limb */
    for (int i = 0; i < seg; i++) {
        float a0 = i * 6.2831853f / seg, a1 = (i + 1) * 6.2831853f / seg;
        glow_line(ad, cx + cosf(a0) * R, cy + sinf(a0) * R, cx + cosf(a1) * R, cy + sinf(a1) * R,
                  C_COAST, 0.85f, 1.1f * s, 9 * s);
    }

    /* HUD compass ring with ticks, rotating with the globe longitude */
    float hr = R * 1.13f + 10 * s;
    for (int d = 0; d < 360; d += 5) {
        float a = (float)(d * M_PI / 180.0) + A->lam0;
        float len = (d % 30 == 0) ? 12 * s : 5 * s;
        float al = (d % 30 == 0) ? 0.55f : 0.22f;
        glow_line(ad, cx + cosf(a) * hr, cy + sinf(a) * hr, cx + cosf(a) * (hr + len), cy + sinf(a) * (hr + len),
                  C_HUD, al, 0.6f * s, 2 * s);
    }
    /* rotating arc segments */
    for (int k = 0; k < 3; k++) {
        float base = (float)t * (0.25f + k * 0.12f) * (k % 2 ? -1 : 1) + k * 2.1f;
        float rr = hr + (22 + k * 7) * s;
        int n = 24;
        for (int i = 0; i < n; i++) {
            float a0 = base + i * 0.06f, a1 = base + (i + 1) * 0.06f;
            glow_line(ad, cx + cosf(a0) * rr, cy + sinf(a0) * rr, cx + cosf(a1) * rr, cy + sinf(a1) * rr,
                      k == 1 ? C_TX : C_HUD, 0.35f, 0.8f * s, 3 * s);
        }
    }

    /* orbits */
    float sat_x[2], sat_y[2], sat_vis[2];
    for (int k = 0; k < 2; k++) {
        float inc = k ? 0.9f : -0.45f, rad = k ? 1.42f : 1.28f, node = k ? 1.2f : 0.3f;
        float speed = k ? 0.21f : 0.33f;
        int n = 120;
        float px = 0, py = 0, pv = 0;
        for (int i = 0; i <= n; i++) {
            float a = i * 6.2831853f / n;
            float w[3] = { cosf(a), sinf(a) * sinf(inc), sinf(a) * cosf(inc) };
            float w2[3] = { w[0] * cosf(node) - w[2] * sinf(node), w[1], w[0] * sinf(node) + w[2] * cosf(node) };
            float x, y, z, d;
            project(&P, w2, rad, &x, &y, &z, &d);
            float v = visible(z, d) ? 1 : 0;
            if (i > 0 && v && pv) glow_line(ad, px, py, x, y, C_HUD, 0.22f, 0.5f * s, 2.5f * s);
            px = x; py = y; pv = v;
        }
        float a = (float)t * speed + k * 3;
        float w[3] = { cosf(a), sinf(a) * sinf(inc), sinf(a) * cosf(inc) };
        float w2[3] = { w[0] * cosf(node) - w[2] * sinf(node), w[1], w[0] * sinf(node) + w[2] * cosf(node) };
        float z, d;
        project(&P, w2, rad, &sat_x[k], &sat_y[k], &z, &d);
        sat_vis[k] = visible(z, d);
    }

    /* traffic markers: rings + arcs */
    int nm = 0;
    float hx = 0, hy = 0, hz = 0;
    if (A->home_valid) project(&P, A->home_w, 1, &hx, &hy, &hz, NULL);
    for (int i = 0; i < A->nview && nm < MAX_MARKERS; i++) {
        vhost_t *v = &A->view[i];
        if (v->h.geo_state != GEO_OK) continue;
        nm++;
        double rate = v->h.rate_rx + v->h.rate_tx;
        float age = (float)(now - v->h.last_seen);
        float inten = intensity(rate);
        float idle = clampf(1 - age / 120.f, 0, 1) * (A->net.mode == MODE_PROC ? 0.55f : 0.3f);
        if (inten < idle) inten = idle;
        if (inten <= 0.01f) continue;
        rgb_t c = host_color(&v->h);
        float x, y, z;
        project(&P, v->w, 1, &x, &y, &z, NULL);

        /* pulse rings on the sphere surface */
        if (z > -0.05f && host_active(&v->h, now)) {
            float up[3] = { 0, 1, 0 }, u[3], w2[3];
            cross3(v->w, up, u);
            if (dot3(u, u) < 1e-6f) { u[0] = 1; u[1] = u[2] = 0; }
            norm3(u);
            cross3(v->w, u, w2);
            float period = clampf(2.2f - inten * 1.4f, 0.6f, 2.2f);
            float ph0 = hash01(v->h.addr);
            for (int k = 0; k < 2; k++) {
                float ph = fmodf((float)t / period + ph0 + k * 0.5f, 1.0f);
                float ang = ph * (0.025f + 0.07f * inten) * (1.5f / A->zoom + 0.3f);
                float al = (1 - ph) * (1 - ph) * (0.35f + 0.65f * inten);
                float ca = cosf(ang), sa = sinf(ang);
                int n = 28;
                float px = 0, py = 0, pz = 0;
                for (int j = 0; j <= n; j++) {
                    float th = j * 6.2831853f / n;
                    float q[3];
                    for (int e = 0; e < 3; e++) q[e] = v->w[e] * ca + (u[e] * cosf(th) + w2[e] * sinf(th)) * sa;
                    float qx, qy, qz;
                    project(&P, q, 1, &qx, &qy, &qz, NULL);
                    if (j > 0 && qz > 0 && pz > 0) glow_line(ad, px, py, qx, qy, c, al, 0.8f * s, 4 * s);
                    px = qx; py = qy; pz = qz;
                }
            }
        }

        /* arc from home */
        if (A->show_arcs && A->home_valid && host_active(&v->h, now)) {
            float theta = acosf(clampf(dot3(A->home_w, v->w), -1, 1));
            if (theta > 0.004f) {
                int n = 40;
                float px = 0, py = 0, pv = 0;
                for (int j = 0; j <= n; j++) {
                    float q[3], qx, qy, qz, d;
                    float sc = arc_point(A->home_w, v->w, theta, (float)j / n, q);
                    project(&P, q, sc, &qx, &qy, &qz, &d);
                    float vv = visible(qz, d);
                    if (j > 0 && vv && pv) glow_line(ad, px, py, qx, qy, c, 0.10f + 0.40f * inten, 0.6f * s, 3.5f * s);
                    px = qx; py = qy; pv = vv;
                }
            }
        }
    }

    /* selection reticle (lines) */
    vhost_t *sel = A->sel_valid ? find_view(A, A->sel_addr) : NULL;
    if (sel && sel->h.geo_state == GEO_OK) {
        float x, y, z;
        project(&P, sel->w, 1, &x, &y, &z, NULL);
        if (z > 0) {
            float r = (16 + 3 * sinf((float)t * 4)) * s, L = 7 * s;
            float rot = (float)t * 1.2f;
            for (int k = 0; k < 4; k++) {
                float a = rot + k * (float)M_PI / 2;
                float ca = cosf(a), sa = sinf(a);
                /* corner bracket */
                float bx = x + (ca - sa) * r * 0.7071f, by = y + (sa + ca) * r * 0.7071f;
                glow_line(ad, bx, by, bx - ca * L, by - sa * L, c_fg, 0.95f, 1.0f * s, 5 * s);
                glow_line(ad, bx, by, bx + sa * L, by - ca * L, c_fg, 0.95f, 1.0f * s, 5 * s);
            }
            glow_line(ad, x - 40 * s, y, x - r - 4 * s, y, c_fg, 0.5f, 0.6f * s, 2 * s);
            glow_line(ad, x + r + 4 * s, y, x + 40 * s, y, c_fg, 0.5f, 0.6f * s, 2 * s);
        }
    }
    batch_flush(A->ren, ad, SDL_BLENDMODE_ADD);

    /* dots: markers, particles, home, satellites */
    nm = 0;
    for (int i = 0; i < A->nview && nm < MAX_MARKERS; i++) {
        vhost_t *v = &A->view[i];
        if (v->h.geo_state != GEO_OK) continue;
        nm++;
        double rate = v->h.rate_rx + v->h.rate_tx;
        float age = (float)(now - v->h.last_seen);
        float inten = intensity(rate);
        float idle = clampf(1 - age / 120.f, 0, 1) * (A->net.mode == MODE_PROC ? 0.55f : 0.3f);
        if (inten < idle) inten = idle;
        if (inten <= 0.01f) continue;
        rgb_t c = host_color(&v->h);
        float x, y, z;
        project(&P, v->w, 1, &x, &y, &z, NULL);
        if (z > 0) {
            float beat = rate > 0 ? 0.85f + 0.15f * sinf((float)t * 8 + hash01(v->h.addr) * 6) : 1;
            draw_dot(A->ren, A->dot, x, y, (7 + 16 * inten) * s * beat, c, 0.5f + 0.5f * inten);
            draw_dot(A->ren, A->dot, x, y, 3.5f * s, C_WHITE, 0.6f + 0.4f * inten);
        } else {
            draw_dot(A->ren, A->dot, x, y, 5 * s, c, 0.12f);
        }
        if (A->show_arcs && A->home_valid && rate > 0) {
            float theta = acosf(clampf(dot3(A->home_w, v->w), -1, 1));
            if (theta <= 0.004f) continue;
            float spd = 0.25f + 0.5f * inten;
            for (int dir = 0; dir < 2; dir++) {
                double r = dir ? v->h.rate_tx : v->h.rate_rx;
                if (r <= 0) continue;
                int np = 1 + (int)(intensity(r) * 3);
                rgb_t pc = dir ? C_TX : C_RX;
                for (int k = 0; k < np; k++) {
                    float tt = fmodf((float)t * spd + (float)k / np + hash01(v->h.addr) * (dir + 1), 1.0f);
                    if (!dir) tt = 1 - tt; /* inbound travels towards home */
                    float q[3], qx, qy, qz, d;
                    float sc = arc_point(A->home_w, v->w, theta, tt, q);
                    project(&P, q, sc, &qx, &qy, &qz, &d);
                    if (!visible(qz, d)) continue;
                    draw_dot(A->ren, A->dot, qx, qy, 7 * s, pc, 0.85f);
                    draw_dot(A->ren, A->dot, qx, qy, 2.5f * s, C_WHITE, 0.8f);
                }
            }
        }
    }
    if (A->home_valid && hz > 0) {
        float p = fmodf((float)t * 0.8f, 1.0f);
        draw_dot(A->ren, A->dot, hx, hy, 12 * s, c_fg, 0.9f);
        draw_dot(A->ren, A->dot, hx, hy, (14 + 40 * p) * s, c_fg, 0.5f * (1 - p));
        draw_dot(A->ren, A->dot, hx, hy, 3.5f * s, C_WHITE, 1);
    }
    for (int k = 0; k < 2; k++)
        if (sat_vis[k]) {
            draw_dot(A->ren, A->dot, sat_x[k], sat_y[k], 9 * s, C_HUD, 0.8f);
            draw_dot(A->ren, A->dot, sat_x[k], sat_y[k], 2.5f * s, C_WHITE, 0.9f);
        }

    /* labels for the busiest visible hosts */
    SDL_FRect placed[16];
    int np = 0;
    for (int i = 0; i < A->nview && np < 10; i++) {
        vhost_t *v = &A->view[i];
        if (v->h.geo_state != GEO_OK) continue;
        double rate = v->h.rate_rx + v->h.rate_tx;
        int is_sel = sel == v;
        if (rate <= 0 && !is_sel) continue;
        float x, y, z;
        project(&P, v->w, 1, &x, &y, &z, NULL);
        if (z < 0.15f) continue;
        char lbl[160], rs[32];
        fmt_rate(rate, rs, sizeof rs);
        snprintf(lbl, sizeof lbl, "%s%s%s", v->h.geo.city[0] ? v->h.geo.city : v->h.geo.country,
                 v->h.geo.cc[0] ? " " : "", v->h.geo.cc);
        char *paren = strstr(lbl, " (");
        if (paren) { char tail[8]; snprintf(tail, sizeof tail, " %s", v->h.geo.cc); strcpy(paren, tail); }
        float w = fmaxf(text_w(&A->fs, lbl), text_w(&A->fs, rs));
        float lx = x + 22 * s, ly = y - 34 * s;
        SDL_FRect rc = { lx - 4 * s, ly - 2 * s, w + 8 * s, A->fs.line_h * 2 + 4 * s };
        int clash = 0;
        for (int k = 0; k < np; k++)
            if (SDL_HasIntersectionF(&rc, &placed[k])) { clash = 1; break; }
        if (clash && !is_sel) continue;
        placed[np++] = rc;
        rgb_t c = is_sel ? c_fg : host_color(&v->h);
        solid_quad(&A->blend, rc.x, rc.y, rc.w, rc.h, c_bg, 0.8f);
        batch_flush(A->ren, &A->blend, SDL_BLENDMODE_BLEND);
        glow_line(&A->add, x + 4 * s, y - 4 * s, lx - 4 * s, ly + A->fs.line_h, c, 0.6f, 0.6f * s, 2 * s);
        glow_line(&A->add, lx - 4 * s, ly + A->fs.line_h, lx + w, ly + A->fs.line_h, c, 0.6f, 0.6f * s, 2 * s);
        batch_flush(A->ren, &A->add, SDL_BLENDMODE_ADD);
        text(A->ren, &A->fs, lx, ly, lbl, C_WHITE, 0.95f);
        text(A->ren, &A->fs, lx, ly + A->fs.line_h + 2 * s, rs, c, 0.95f);
    }
}

/* ------------------------------------------------------------------ */
/* right side: throughput, bandwidth, endpoints                         */

static void draw_stats(app_t *A, float x, float y, float w) {
    char b1[48], b2[96], b3[48];
    float half = w / 2;
    for (int k = 0; k < 2; k++) {
        float bx = x + k * half;
        rgb_t c = k ? C_TX : C_RX;
        double rate = k ? A->rate_tx : A->rate_rx;
        uint64_t tot = k ? A->tot_tx : A->tot_rx;
        uint64_t pk = k ? A->tot_txp : A->tot_rxp;
        label(A, &A->fs, bx, y, A->row_h, half - A->pad, 0, k ? "out" : "in", c);
        fmt_rate(rate, b1, sizeof b1);
        text(A->ren, &A->fb, bx, y + A->row_h, b1, c, 1);
        fmt_bytes((double)tot, b3, sizeof b3);
        snprintf(b2, sizeof b2, "total %s - %llu packets", b3, (unsigned long long)pk);
        label(A, &A->fs, bx, y + A->row_h + A->fb.line_h, A->row_h, half - A->pad, 0, b2, c_dim);
    }
}

static float stats_h(app_t *A) { return 2 * A->row_h + A->fb.line_h; }

static void draw_graph(app_t *A, float gx, float gy, float gw, float gh) {
    float s = A->s;
    double mx = 1000;
    for (int i = 0; i < HIST; i++) {
        if (A->hist_rx[i] > mx) mx = A->hist_rx[i];
        if (A->hist_tx[i] > mx) mx = A->hist_tx[i];
    }
    mx *= 1.15;
    for (int i = 0; i <= 4; i++) fill(A, gx, roundf(gy + gh * i / 4), gw, A->lw, c_grid, 1);
    for (int i = 0; i <= 8; i++) fill(A, roundf(gx + gw * i / 8), gy, A->lw, gh, c_grid, 1);
    batch_t *b = &A->add;
    for (int k = 0; k < 2; k++) {
        double *hst = k ? A->hist_tx : A->hist_rx;
        rgb_t c = k ? C_TX : C_RX;
        float px = 0, py = 0;
        for (int i = 0; i < HIST; i++) {
            double v = hst[(A->hist_pos + i) % HIST];
            float xx = gx + gw * i / (HIST - 1);
            float yy = gy + gh - (float)(v / mx) * gh;
            if (i > 0) {
                solid_tri(b, px, py, xx, yy, xx, gy + gh, c, 0.16f, c, 0.16f, c, 0.0f);
                solid_tri(b, px, py, xx, gy + gh, px, gy + gh, c, 0.16f, c, 0.0f, c, 0.0f);
                glow_line(b, px, py, xx, yy, c, 0.9f, 0.7f * s, 3 * s);
            }
            px = xx; py = yy;
        }
    }
    batch_flush(A->ren, b, SDL_BLENDMODE_ADD);
    char lb[48];
    fmt_rate(mx, lb, sizeof lb);
    label(A, &A->fs, gx + A->pad, gy, A->row_h, 0, 0, lb, c_dim);
    label(A, &A->fs, gx + A->pad, gy + gh - A->row_h, A->row_h, 0, 0, "-2 min", c_dim);
}

static void ensure_visible(app_t *A, int row) {
    if (row < A->scroll) A->scroll = row;
    else if (row >= A->scroll + A->rows_visible) A->scroll = row - A->rows_visible + 1;
}

static int sel_row(app_t *A) {
    if (!A->sel_valid) return -1;
    for (int r = 0; r < A->nrows; r++)
        if (!memcmp(A->view[A->rows[r]].h.addr, A->sel_addr, 16)) return r;
    return -1;
}

static void draw_table(app_t *A, float x, float y, float w, float h, double now) {
    float s = A->s, pad = A->pad, lw = A->lw;
    font_t *f = &A->fs;
    float colw = f->adv * 11;
    float c2 = x + w - pad;          /* right edge of the out column */
    float c1 = c2 - colw - pad;      /* right edge of the in column  */
    float ix = x + 2 * pad + f->adv; /* text, after the activity dot  */
    float addr_w = c1 - colw - ix - pad;
    label(A, f, ix, y, A->row_h, addr_w, 0, "host / location", c_dim);
    if (A->net.mode == MODE_CAPTURE) {
        label(A, f, c1, y, A->row_h, 0, 1, "in", c_dim);
        label(A, f, c2, y, A->row_h, 0, 1, "out", c_dim);
    }

    A->row_h2 = 2 * A->line_h + pad;
    A->row_y0 = y + A->row_h;
    A->table_rect = (SDL_FRect){ x, y, w, h };
    A->rows_visible = (int)((y + h - A->row_y0) / A->row_h2);
    if (A->rows_visible < 1) A->rows_visible = 1;
    int maxscroll = A->nrows - A->rows_visible;
    if (maxscroll < 0) maxscroll = 0;
    if (A->scroll > maxscroll) A->scroll = maxscroll;
    if (A->scroll < 0) A->scroll = 0;

    char buf[256], t1[48], t2[48];
    for (int r = 0; r < A->rows_visible && r + A->scroll < A->nrows; r++) {
        vhost_t *v = &A->view[A->rows[r + A->scroll]];
        host_t *hh = &v->h;
        float ry = A->row_y0 + r * A->row_h2;
        int is_sel = A->sel_valid && !memcmp(hh->addr, A->sel_addr, 16);
        int hover = A->hover_row == r + A->scroll;
        rgb_t hc = host_color(hh);
        float age = (float)(now - hh->last_seen);
        float fade = age < 30 ? 1.0f : clampf(1 - (age - 30) / 300, 0.45f, 1);
        if (is_sel) {
            fill(A, x, ry, w, A->row_h2, c_hdr_sel, 1);
            fill(A, x, ry, 2 * lw, A->row_h2, c_accent, 1);
        } else if (hover)
            fill(A, x, ry, w, A->row_h2, c_accent, SEL_FILL_A * 0.5f);
        /* activity bar */
        double rate = hh->rate_rx + hh->rate_tx;
        if (rate > 0) {
            float bw = (float)(log10(1 + rate) / log10(1 + A->max_rate)) * (w - 2 * pad);
            fill(A, x + pad, ry + A->row_h2 - lw, bw, lw, hc, 0.6f);
        }
        draw_dot(A->ren, A->dot, x + pad + f->adv / 2, ry + pad / 2 + A->line_h / 2, (rate > 0 ? 6 : 4) * s, hc,
                 rate > 0 ? 1 : 0.35f);

        float l1 = ry + pad / 2, l2 = l1 + A->line_h;
        fit(f, hh->astr, addr_w, buf, sizeof buf);
        text(A->ren, f, ix, l1, buf, c_fg, fade);
        if (A->net.mode == MODE_CAPTURE) {
            fmt_rate(hh->rate_rx, t1, sizeof t1);
            fmt_rate(hh->rate_tx, t2, sizeof t2);
            text_r(A->ren, f, c1, l1, hh->rate_rx > 0 ? t1 : "-", hh->rate_rx > 0 ? C_RX : c_dim, 1);
            text_r(A->ren, f, c2, l1, hh->rate_tx > 0 ? t2 : "-", hh->rate_tx > 0 ? C_TX : c_dim, 1);
        }
        /* line 2: location, port, hostname | totals */
        char loc[200];
        rgb_t lc = c_text;
        if (hh->geo_state == GEO_OK) {
            char city[96];
            snprintf(city, sizeof city, "%s", hh->geo.city);
            char *paren = strstr(city, " (");
            if (paren) *paren = 0;
            snprintf(loc, sizeof loc, "%s %s", hh->geo.cc[0] ? hh->geo.cc : "??", city[0] ? city : hh->geo.country);
            for (char *p = loc; *p && *p != ' '; p++) *p = (char)tolower((unsigned char)*p);
        } else if (hh->geo_state == GEO_LAN) {
            snprintf(loc, sizeof loc, "lan");
            lc = c_magenta;
        } else {
            snprintf(loc, sizeof loc, "unknown");
            lc = c_dim;
        }
        char port[32] = "";
        if (hh->proto) {
            if (hh->port) snprintf(port, sizeof port, " :%u/%s", hh->port, proto_name(hh->proto));
            else snprintf(port, sizeof port, " %s", proto_name(hh->proto));
        }
        snprintf(buf, sizeof buf, "%s%s%s%s", loc, port, hh->name[0] ? "  " : "", hh->name);
        char fb[256];
        fit(f, buf, A->net.mode == MODE_CAPTURE ? addr_w : c2 - ix, fb, sizeof fb);
        size_t ll = strlen(loc) < strlen(fb) ? strlen(loc) : strlen(fb);
        char part[256];
        memcpy(part, fb, ll);
        part[ll] = 0;
        float adv = text(A->ren, f, ix, l2, part, lc, fade);
        text(A->ren, f, ix + adv, l2, fb + ll, c_dim, fade);
        if (A->net.mode == MODE_CAPTURE) {
            fmt_bytes((double)hh->rx, t1, sizeof t1);
            fmt_bytes((double)hh->tx, t2, sizeof t2);
            text_r(A->ren, f, c1, l2, t1, c_dim, 1);
            text_r(A->ren, f, c2, l2, t2, c_dim, 1);
        }
    }
    /* scroll position: a hairline track and a thumb at the right edge */
    if (A->nrows > A->rows_visible) {
        float th = A->rows_visible * A->row_h2;
        float sh = fmaxf(th * A->rows_visible / A->nrows, A->row_h);
        float sy = A->row_y0 + (th - sh) * A->scroll / (float)(A->nrows - A->rows_visible);
        fill(A, x + w - lw, A->row_y0, lw, th, c_grid, 1);
        fill(A, x + w - 2 * lw, sy, 2 * lw, sh, c_dim, 1);
    }
    if (A->nrows == 0) label(A, f, ix, A->row_y0, A->row_h, 0, 0, "waiting for traffic", c_dim);
}

static void draw_selected_card(app_t *A, double now) {
    vhost_t *v = A->sel_valid ? find_view(A, A->sel_addr) : NULL;
    if (!v) return;
    host_t *h = &v->h;
    font_t *f = &A->fs;
    char lines[12][200];
    rgb_t col[12];
    int n = 0;
    char a[48], b[48], c[48], d[48];
#define LINE(cc, ...) do { snprintf(lines[n], 200, __VA_ARGS__); col[n++] = cc; } while (0)
    LINE(c_fg, "%s", h->astr);
    if (h->name[0]) LINE(c_text, "%s", h->name);
    else if (A->net.dns && h->dns_state < 2) LINE(c_dim, "resolving");
    if (h->geo_state == GEO_OK) {
        LINE(c_text, "%s%s%s (%s)", h->geo.city, h->geo.city[0] ? ", " : "", h->geo.country, h->geo.cc);
        LINE(c_dim, "lat %.3f  lon %.3f", h->geo.lat, h->geo.lon);
        if (A->home_valid) {
            float th = acosf(clampf(dot3(A->home_w, v->w), -1, 1));
            LINE(c_dim, "%.0f km - light needs %.1f ms there and back", th * 6371.0, th * 6371.0 * 2 / 299.792);
        }
    } else if (h->geo_state == GEO_LAN) {
        LINE(c_magenta, "local network address");
    } else {
        LINE(c_dim, "location unknown");
    }
    if (h->proto) LINE(c_dim, "%s  remote :%u  local :%u", proto_name(h->proto), h->port, h->lport);
    if (A->net.mode == MODE_CAPTURE) {
        fmt_bytes((double)h->rx, a, sizeof a);
        fmt_rate(h->rate_rx, b, sizeof b);
        fmt_bytes((double)h->tx, c, sizeof c);
        fmt_rate(h->rate_tx, d, sizeof d);
        LINE(C_RX, "in  %s at %s (%llu packets)", a, b, (unsigned long long)h->rxp);
        LINE(C_TX, "out %s at %s (%llu packets)", c, d, (unsigned long long)h->txp);
        fmt_rate(h->peak, a, sizeof a);
        LINE(c_dim, "peak %s", a);
    }
    fmt_age(now - h->first_seen, a, sizeof a);
    fmt_age(now - h->last_seen, b, sizeof b);
    LINE(c_dim, "first seen %s ago - last %s ago", a, b);
#undef LINE

    float w = 0;
    for (int i = 0; i < n; i++) w = fmaxf(w, text_w(f, lines[i]));
    w = fminf(fmaxf(w, A->char_w * 24) + 2 * A->pad, A->globe_rect.w - 2 * A->pad);
    float hgt = A->row_h + n * A->line_h + 2 * A->pad;
    float x = A->globe_rect.x, y = A->globe_rect.y;
    fill(A, x, y, w, hgt, c_bg, 0.85f);
    heading(A, x + A->pad, y, w - 2 * A->pad, "selected");
    for (int i = 0; i < n; i++)
        label(A, f, x + A->pad, y + A->row_h + i * A->line_h, A->line_h, w - 2 * A->pad, 0, lines[i], col[i]);
}

/* ------------------------------------------------------------------ */
/* keys, commands, the echo area and the minibuffer                     */

typedef void (*cmdfn)(app_t *A);
typedef struct { const char *name; cmdfn fn; int group; const char *doc; } cmd_t;
typedef struct { const char *key; const char *cmd; } bind_t;
enum { G_HOSTS, G_GLOBE, G_HELP };
static const char *group_name[] = { "hosts", "globe", "help and commands" };

static int running = 1;
static char message[256];
static rgb_t message_c;
static double message_t;
static char pending[64];       /* a prefix typed: C-x, C-c, C-h */
static int describing;         /* C-h k: the next key is described, not run */

enum { MB_COMMAND, MB_DESCRIBE, MB_ISEARCH };
static struct {
    int open, kind, dir, failing;
    const char *label;
    char text[256];
    size_t caret;
    long mark;                  /* C-SPC: where the region starts, or -1 */
    int sel, top, moved;
    int had_sel;
    uint8_t origin[16];
    int origin_scroll;
} mb;
static int cand[128], ncand;

static void say(rgb_t c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void say(rgb_t c, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(message, sizeof message, fmt, ap);
    va_end(ap);
    message_c = c;
    message_t = now_sec();
}

static int setup_fonts(app_t *A);

static void select_row(app_t *A, int r) {
    if (A->nrows == 0) return;
    if (r < 0) r = 0;
    if (r >= A->nrows) r = A->nrows - 1;
    select_host(A, &A->view[A->rows[r]].h);
    ensure_visible(A, r);
}

static void move_sel(app_t *A, int d) {
    int r = sel_row(A);
    if (r < 0) r = d > 0 ? A->scroll - 1 : A->scroll + A->rows_visible;
    if (r < -1) r = -1;
    select_row(A, r + d);
}

static void c_next(app_t *A) { move_sel(A, 1); }
static void c_prev(app_t *A) { move_sel(A, -1); }
static void c_page_down(app_t *A) {
    if (A->help_open) A->help_scroll += A->H / 2;
    else move_sel(A, A->rows_visible);
}
static void c_page_up(app_t *A) {
    if (A->help_open) A->help_scroll -= A->H / 2;
    else move_sel(A, -A->rows_visible);
}
static void c_first(app_t *A) {
    if (A->help_open) A->help_scroll = 0;
    else select_row(A, 0);
}
static void c_last(app_t *A) {
    if (A->help_open) A->help_scroll = 1e9f;
    else select_row(A, A->nrows - 1);
}

static void home_view(app_t *A) {
    A->vlam = A->vphi = 0;
    A->focus = 0;
    if (A->home_valid) {
        A->lam0 = (float)(A->home_lon * M_PI / 180);
        A->phi0 = clampf((float)(A->home_lat * M_PI / 180) * 0.6f, -1.0f, 1.0f);
    }
}

static void c_recenter(app_t *A) {
    vhost_t *v = A->sel_valid ? find_view(A, A->sel_addr) : NULL;
    if (v && v->h.geo_state == GEO_OK) {
        select_host(A, &v->h);
        int r = sel_row(A);
        if (r >= 0) ensure_visible(A, r);
    } else {
        home_view(A);
        say(c_dim, A->home_valid ? "home" : "no home location - --home LAT,LON sets one");
    }
}

static void c_reset(app_t *A) {
    A->zoom = 1;
    home_view(A);
    say(c_dim, "view reset");
}

static void c_arcs(app_t *A) {
    A->show_arcs = !A->show_arcs;
    say(c_dim, "arcs %s", A->show_arcs ? "on" : "off");
}

static void c_lan(app_t *A) {
    A->show_lan = !A->show_lan;
    rebuild_rows(A);
    say(c_dim, "local network hosts %s", A->show_lan ? "shown" : "hidden");
}

static void c_spin(app_t *A) {
    A->autorot = !A->autorot;
    A->last_interact = 0;
    say(c_dim, "spin %s", A->autorot ? "on" : "off");
}

static void c_fullscreen(app_t *A) {
    Uint32 fl = SDL_GetWindowFlags(A->win);
    SDL_SetWindowFullscreen(A->win, (fl & SDL_WINDOW_FULLSCREEN_DESKTOP) ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
}

static void c_zoom_in(app_t *A) { A->zoom = clampf(A->zoom * 1.1f, 0.5f, 4); }
static void c_zoom_out(app_t *A) { A->zoom = clampf(A->zoom / 1.1f, 0.5f, 4); }

static void text_scale(app_t *A, double k) {
    double old = A->ui_scale;
    A->ui_scale = k ? clampf((float)(A->ui_scale * k), 0.5f, 4.0f) : 1;
    if (!setup_fonts(A)) {
        A->ui_scale = old;
        setup_fonts(A);
    }
    say(c_dim, "text scale %.0f%%", A->ui_scale * 100);
}
static void c_scale_up(app_t *A) { text_scale(A, 1.1); }
static void c_scale_down(app_t *A) { text_scale(A, 1 / 1.1); }
static void c_scale_reset(app_t *A) { text_scale(A, 0); }

static void c_quit(app_t *A) { running = 0; }

static void c_keyboard_quit(app_t *A) {
    if (A->help_open) A->help_open = 0;
    else if (A->sel_valid) { A->sel_valid = 0; A->focus = 0; }
    say(c_dim, "quit");
}

static void c_help(app_t *A) {
    A->help_open = !A->help_open;
    A->help_scroll = 0;
}

static void c_copy(app_t *A) {
    vhost_t *v = A->sel_valid ? find_view(A, A->sel_addr) : NULL;
    if (!v) { say(c_dim, "no host is selected - C-n selects one"); return; }
    SDL_SetClipboardText(v->h.astr);
    say(c_ok, "copied %s", v->h.astr);
}

static void mb_open(app_t *A, int kind, const char *lab);
static void c_mx(app_t *A) { mb_open(A, MB_COMMAND, "M-x"); }
static void c_describe_function(app_t *A) { mb_open(A, MB_DESCRIBE, "describe function"); }
static void c_describe_key(app_t *A) { describing = 1; }
static void c_isearch_forward(app_t *A) { mb_open(A, MB_ISEARCH, "isearch"); mb.dir = 1; }
static void c_isearch_backward(app_t *A) { mb_open(A, MB_ISEARCH, "isearch backward"); mb.dir = -1; }

static const cmd_t cmds[] = {
    { "next-host", c_next, G_HOSTS, "select the next host of the table" },
    { "previous-host", c_prev, G_HOSTS, "select the previous host of the table" },
    { "scroll-up-command", c_page_down, G_HOSTS, "a page of hosts down (with the help open: scroll the help)" },
    { "scroll-down-command", c_page_up, G_HOSTS, "a page of hosts up (with the help open: scroll the help)" },
    { "first-host", c_first, G_HOSTS, "select the first host" },
    { "last-host", c_last, G_HOSTS, "select the last host" },
    { "isearch-forward", c_isearch_forward, G_HOSTS, "find a host by address, name, city or country as you type" },
    { "isearch-backward", c_isearch_backward, G_HOSTS, "find a host, searching upwards" },
    { "kill-ring-save", c_copy, G_HOSTS, "copy the selected host's address to the clipboard" },
    { "toggle-lan", c_lan, G_HOSTS, "show or hide the hosts of the local network" },
    { "recenter", c_recenter, G_GLOBE, "turn the globe to the selected host, or home" },
    { "reset-view", c_reset, G_GLOBE, "zoom 1 and the globe turned to home" },
    { "toggle-arcs", c_arcs, G_GLOBE, "arcs and particles from home to the hosts" },
    { "toggle-spin", c_spin, G_GLOBE, "the globe turns by itself while nothing is selected" },
    { "zoom-in", c_zoom_in, G_GLOBE, "the globe larger" },
    { "zoom-out", c_zoom_out, G_GLOBE, "the globe smaller" },
    { "toggle-fullscreen", c_fullscreen, G_GLOBE, "fullscreen or a window" },
    { "help", c_help, G_HELP, "show or hide this help" },
    { "describe-key", c_describe_key, G_HELP, "what the next key does" },
    { "describe-function", c_describe_function, G_HELP, "what a command does, and its keys" },
    { "execute-extended-command", c_mx, G_HELP, "run any command by its name" },
    { "keyboard-quit", c_keyboard_quit, G_HELP, "leave a prefix, the minibuffer, the help or the selection" },
    { "text-scale-increase", c_scale_up, G_HELP, "a larger interface" },
    { "text-scale-decrease", c_scale_down, G_HELP, "a smaller interface" },
    { "text-scale-reset", c_scale_reset, G_HELP, "the interface at DejaVu Sans Mono 8 and Xft.dpi" },
    { "quit", c_quit, G_HELP, "quit netglobe" },
};
#define NCMDS ((int)(sizeof cmds / sizeof *cmds))

static const bind_t keys[] = {
    { "C-n", "next-host" }, { "<down>", "next-host" }, { "C-p", "previous-host" }, { "<up>", "previous-host" },
    { "C-v", "scroll-up-command" }, { "<next>", "scroll-up-command" },
    { "M-v", "scroll-down-command" }, { "<prior>", "scroll-down-command" },
    { "M-<", "first-host" }, { "<home>", "first-host" }, { "M->", "last-host" }, { "<end>", "last-host" },
    { "C-s", "isearch-forward" }, { "C-r", "isearch-backward" }, { "M-w", "kill-ring-save" },
    { "C-c l", "toggle-lan" }, { "l", "toggle-lan" },
    { "C-l", "recenter" }, { "RET", "recenter" },
    { "C-c r", "reset-view" }, { "r", "reset-view" },
    { "C-c a", "toggle-arcs" }, { "a", "toggle-arcs" },
    { "C-c SPC", "toggle-spin" }, { "SPC", "toggle-spin" },
    { "+", "zoom-in" }, { "=", "zoom-in" }, { "C-c +", "zoom-in" }, { "-", "zoom-out" }, { "C-c -", "zoom-out" },
    { "C-c f", "toggle-fullscreen" }, { "<f11>", "toggle-fullscreen" }, { "f", "toggle-fullscreen" },
    { "<f1>", "help" }, { "C-h b", "help" }, { "C-h ?", "help" },
    { "C-h k", "describe-key" }, { "C-h f", "describe-function" },
    { "M-x", "execute-extended-command" },
    { "C-g", "keyboard-quit" }, { "ESC", "keyboard-quit" },
    { "C-x C-=", "text-scale-increase" }, { "C-x C-+", "text-scale-increase" },
    { "C-x C--", "text-scale-decrease" }, { "C-x C-0", "text-scale-reset" },
    { "C-x C-c", "quit" }, { "q", "quit" },
};
#define NKEYS ((int)(sizeof keys / sizeof *keys))

static const cmd_t *find_cmd(const char *name) {
    for (int i = 0; i < NCMDS; i++)
        if (!strcmp(cmds[i].name, name)) return &cmds[i];
    return NULL;
}

/* the keys of a command, as the help shows them: "C-n, <down>" */
static void keys_of(const char *name, char *out, size_t n) {
    out[0] = 0;
    for (int i = 0; i < NKEYS; i++) {
        if (strcmp(keys[i].cmd, name)) continue;
        size_t l = strlen(out);
        snprintf(out + l, n - l, "%s%s", l ? ", " : "", keys[i].key);
    }
}

static void describe(const cmd_t *c) {
    char k[160];
    keys_of(c->name, k, sizeof k);
    say(c_accent, "%s (%s): %s", c->name, *k ? k : "M-x only", c->doc);
}

/* ---- the minibuffer */

static void mb_candidates(void) {
    ncand = 0;
    if (mb.kind == MB_ISEARCH) return;
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < NCMDS && ncand < (int)(sizeof cand / sizeof *cand); i++) {
            const char *hit = strstr(cmds[i].name, mb.text);
            if (pass == 0 ? hit == cmds[i].name : hit && hit != cmds[i].name) cand[ncand++] = i;
        }
    if (mb.sel >= ncand) mb.sel = ncand - 1;
}

static int host_matches(const host_t *h, const char *q) {
    if (!*q) return 0;
    return strcasestr(h->astr, q) || strcasestr(h->name, q) ||
           (h->geo_state == GEO_OK && (strcasestr(h->geo.city, q) || strcasestr(h->geo.country, q) ||
                                       !strcasecmp(h->geo.cc, q))) ||
           (h->geo_state == GEO_LAN && strcasestr("lan", q));
}

/* the next host matching the search, from row `from` in mb.dir (inclusive) */
static void isearch_find(app_t *A, int from) {
    mb.failing = 0;
    if (!mb.text[0]) return;
    for (int k = 0; k < A->nrows; k++) {
        int r = from + k * mb.dir;
        if (r < 0 || r >= A->nrows) break;
        if (host_matches(&A->view[A->rows[r]].h, mb.text)) { select_row(A, r); return; }
    }
    mb.failing = 1;
}

static void mb_open(app_t *A, int kind, const char *lab) {
    memset(&mb, 0, sizeof mb);
    mb.open = 1;
    mb.mark = -1;
    mb.kind = kind;
    mb.label = lab;
    mb.sel = -1;
    mb.dir = 1;
    mb.had_sel = A->sel_valid;
    memcpy(mb.origin, A->sel_addr, 16);
    mb.origin_scroll = A->scroll;
    pending[0] = 0;
    mb_candidates();
}

static void mb_changed(app_t *A) {
    mb.moved = 0;
    mb.sel = -1;
    mb.top = 0;
    if (mb.kind == MB_ISEARCH) {
        int r = sel_row(A);
        isearch_find(A, r < 0 ? (mb.dir > 0 ? 0 : A->nrows - 1) : r);
    } else
        mb_candidates();
}

static void mb_insert(app_t *A, const char *s) {
    size_t n = strlen(s), l = strlen(mb.text);
    if (l + n >= sizeof mb.text) return;
    memmove(mb.text + mb.caret + n, mb.text + mb.caret, l - mb.caret + 1);
    memcpy(mb.text + mb.caret, s, n);
    mb.caret += n;
    mb.mark = -1;               /* an edit ends the region */
    mb_changed(A);
}

static void mb_delete(app_t *A, size_t from, size_t to) {
    size_t l = strlen(mb.text);
    if (to > l) to = l;
    if (from >= to) return;
    memmove(mb.text + from, mb.text + to, l - to + 1);
    mb.caret = from;
    mb.mark = -1;
    mb_changed(A);
}

/* the active region of the minibuffer: 1 and [*from, *to) when there is one */
static int mb_region(size_t *from, size_t *to) {
    size_t l = strlen(mb.text);
    if (mb.mark < 0 || (size_t)mb.mark > l || (size_t)mb.mark == mb.caret) return 0;
    *from = (size_t)mb.mark < mb.caret ? (size_t)mb.mark : mb.caret;
    *to = (size_t)mb.mark < mb.caret ? mb.caret : (size_t)mb.mark;
    return 1;
}

/* the text of [from, to) goes to the clipboard, where C-y finds it */
static void mb_copy(size_t from, size_t to) {
    char buf[sizeof mb.text];
    if (to <= from) return;
    snprintf(buf, sizeof buf, "%.*s", (int)(to - from), mb.text + from);
    SDL_SetClipboardText(buf);
}

/* a letter of a word: an ASCII letter or digit, or any byte of a non-ASCII character */
static int wordc(char c) {
    return isalnum((unsigned char)c) || (unsigned char)c >= 0x80;
}

static size_t word_fwd(size_t i) {
    size_t l = strlen(mb.text);
    while (i < l && !wordc(mb.text[i])) i++;
    while (i < l && wordc(mb.text[i])) i++;
    return i;
}

static size_t word_back(size_t i) {
    while (i > 0 && !wordc(mb.text[i - 1])) i--;
    while (i > 0 && wordc(mb.text[i - 1])) i--;
    return i;
}

static void mb_complete(app_t *A) {
    if (ncand == 0) return;
    const char *first = cmds[cand[0]].name;
    size_t n = strlen(first);
    for (int i = 1; i < ncand; i++) {
        size_t k = 0;
        while (k < n && cmds[cand[i]].name[k] == first[k]) k++;
        n = k;
    }
    if (n > strlen(mb.text) || ncand == 1) {
        snprintf(mb.text, sizeof mb.text, "%.*s", (int)(ncand == 1 ? strlen(first) : n), first);
        mb.caret = strlen(mb.text);
        mb_candidates();
    }
}

static void mb_accept(app_t *A) {
    const cmd_t *c = NULL;
    if (mb.kind == MB_ISEARCH) { mb.open = 0; return; }
    if (mb.moved && mb.sel >= 0) c = &cmds[cand[mb.sel]];
    else if (!(c = find_cmd(mb.text)) && ncand == 1) c = &cmds[cand[0]];
    if (!c) {
        say(c_error, ncand ? "%s - more than one command, TAB completes" : "%s - no such command", mb.text);
        return;
    }
    int kind = mb.kind;
    mb.open = 0;
    if (kind == MB_DESCRIBE) describe(c);
    else c->fn(A);
}

/* the minibuffer's keys; 1 if taken */
static int mb_key(app_t *A, const char *kn, const char *txt) {
    size_t l = strlen(mb.text), rf, rt;
    if ((!strcmp(kn, "C-g") || !strcmp(kn, "ESC")) && mb.mark >= 0 && mb.kind != MB_ISEARCH) {
        mb.mark = -1;           /* the first C-g drops an active mark, the next one leaves */
        return 1;
    }
    if (!strcmp(kn, "C-SPC") || !strcmp(kn, "C-@")) {
        mb.mark = (long)mb.caret;
        say(c_dim, "mark set");
        return 1;
    }
    if ((!strcmp(kn, "DEL") || !strcmp(kn, "C-d") || !strcmp(kn, "<delete>")) && mb_region(&rf, &rt)) {
        mb_delete(A, rf, rt);   /* delete-active-region */
        return 1;
    }
    if (!strcmp(kn, "C-w") && mb_region(&rf, &rt)) { mb_copy(rf, rt); mb_delete(A, rf, rt); return 1; }
    if (!strcmp(kn, "M-w")) { if (mb_region(&rf, &rt)) mb_copy(rf, rt); mb.mark = -1; return 1; }
    if (!strcmp(kn, "C-g") || !strcmp(kn, "ESC")) {
        if (mb.kind == MB_ISEARCH) {
            A->sel_valid = mb.had_sel;
            memcpy(A->sel_addr, mb.origin, 16);
            A->scroll = mb.origin_scroll;
        }
        mb.open = 0;
        say(c_dim, "quit");
        return 1;
    }
    if (mb.kind == MB_ISEARCH) {
        if (!strcmp(kn, "C-s") || !strcmp(kn, "C-r")) {
            int d = kn[2] == 's' ? 1 : -1, r = sel_row(A);
            mb.dir = d;
            mb.label = d > 0 ? "isearch" : "isearch backward";
            if (!mb.text[0]) return 1;
            isearch_find(A, r < 0 ? (d > 0 ? 0 : A->nrows - 1) : mb.failing ? (d > 0 ? 0 : A->nrows - 1) : r + d);
            return 1;
        }
        if (txt) { mb_insert(A, txt); return 1; }
        if (!strcmp(kn, "DEL")) { if (mb.caret) mb_delete(A, u8_prev(mb.text, mb.caret), mb.caret); return 1; }
        if (!strcmp(kn, "M-DEL")) { mb_delete(A, word_back(mb.caret), mb.caret); return 1; }
        mb.open = 0;            /* any other key leaves the search where it is, then acts */
        return !strcmp(kn, "RET");
    }
    if (txt) { mb_insert(A, txt); return 1; }
    if (!strcmp(kn, "RET")) { mb_accept(A); return 1; }
    if (!strcmp(kn, "TAB")) { mb_complete(A); return 1; }
    if (!strcmp(kn, "DEL")) { if (mb.caret) mb_delete(A, u8_prev(mb.text, mb.caret), mb.caret); return 1; }
    if (!strcmp(kn, "C-d") || !strcmp(kn, "<delete>")) { mb_delete(A, mb.caret, u8_next(mb.text, mb.caret)); return 1; }
    if (!strcmp(kn, "M-DEL")) { mb_delete(A, word_back(mb.caret), mb.caret); return 1; }
    if (!strcmp(kn, "M-d")) { mb_delete(A, mb.caret, word_fwd(mb.caret)); return 1; }
    if (!strcmp(kn, "C-k")) { mb_delete(A, mb.caret, l); return 1; }
    if (!strcmp(kn, "C-a") || !strcmp(kn, "<home>")) { mb.caret = 0; return 1; }
    if (!strcmp(kn, "C-e") || !strcmp(kn, "<end>")) { mb.caret = l; return 1; }
    if (!strcmp(kn, "C-f") || !strcmp(kn, "<right>")) { mb.caret = u8_next(mb.text, mb.caret); return 1; }
    if (!strcmp(kn, "C-b") || !strcmp(kn, "<left>")) { mb.caret = u8_prev(mb.text, mb.caret); return 1; }
    if (!strcmp(kn, "M-f")) { mb.caret = word_fwd(mb.caret); return 1; }
    if (!strcmp(kn, "M-b")) { mb.caret = word_back(mb.caret); return 1; }
    if (!strcmp(kn, "C-y")) {
        char *t = SDL_GetClipboardText();
        if (t) { char *nl = strpbrk(t, "\r\n"); if (nl) *nl = 0; mb_insert(A, t); SDL_free(t); }
        return 1;
    }
    if (!strcmp(kn, "C-n") || !strcmp(kn, "<down>") || !strcmp(kn, "C-p") || !strcmp(kn, "<up>")) {
        int d = kn[2] == 'n' || !strcmp(kn, "<down>") ? 1 : -1;
        if (ncand) {
            mb.sel = mb.sel < 0 ? (d > 0 ? 0 : ncand - 1) : (mb.sel + d + ncand) % ncand;
            mb.moved = 1;
        }
        return 1;
    }
    return 1;                   /* nothing else gets past an open minibuffer */
}

/* ---- the keymap */

static int is_prefix(const char *seq) {
    size_t n = strlen(seq);
    for (int i = 0; i < NKEYS; i++)
        if (!strncmp(keys[i].key, seq, n) && keys[i].key[n] == ' ') return 1;
    return 0;
}

static const char *binding(const char *seq) {
    for (int i = 0; i < NKEYS; i++)
        if (!strcmp(keys[i].key, seq)) return keys[i].cmd;
    return NULL;
}

/* one key, in emacs notation; txt: the text it types, if it is a plain character */
static void key(app_t *A, const char *kn, const char *txt) {
    char seq[96];
    if (mb.open && mb_key(A, kn, txt)) return;
    if (*pending && (!strcmp(kn, "C-g") || !strcmp(kn, "ESC"))) {
        pending[0] = 0;
        describing = 0;
        say(c_dim, "quit");
        return;
    }
    snprintf(seq, sizeof seq, "%s%s%s", pending, *pending ? " " : "", kn);
    const char *b = binding(seq);
    if (!b && is_prefix(seq)) {
        snprintf(pending, sizeof pending, "%s", seq);
        return;
    }
    pending[0] = 0;
    if (describing) {
        describing = 0;
        if (b) describe(find_cmd(b));
        else say(c_dim, "%s is undefined", seq);
        return;
    }
    if (!b) { say(c_dim, "%s is undefined - F1 lists the keys, M-x the commands", seq); return; }
    find_cmd(b)->fn(A);
}

/* ---- the bars */

static void draw_top(app_t *A) {
    float bh = A->bar_h, lw = A->lw, h = bh - lw;
    fill(A, 0, 0, A->W, bh, c_bg, 1);
    float x = chip(A, 0, 0, h, "netglobe", A->focused ? c_bg : c_fg, c_accent, A->focused) + A->pad;
    char r[192], clk[32], d[160];
    time_t tt = time(NULL);
    struct tm tmv;
    gmtime_r(&tt, &tmv);
    strftime(clk, sizeof clk, "%H:%M:%S utc", &tmv);
    snprintf(r, sizeof r, "%d hosts  %d active  %d countries  %s", A->nview, A->active_hosts, A->countries, clk);
    float rw = label(A, &A->fs, A->W - A->pad, 0, h, 0, 1, r, c_dim) + 3 * A->pad;
    x += label(A, &A->fs, x, 0, h, A->W - rw - x, 0, "live traffic", c_fg) + 3 * A->pad;
    if (A->net.mode == MODE_CAPTURE)
        snprintf(d, sizeof d, "raw capture on %s - %d interface%s", A->net.iface[0] ? A->net.iface : "all",
                 A->net.nifaces, A->net.nifaces == 1 ? "" : "s");
    else
        snprintf(d, sizeof d, "connections from /proc - no byte counts");
    label(A, &A->fs, x, 0, h, A->W - rw - x, 0, d, c_dim);
    fill(A, 0, h, A->W, lw, A->focused ? c_accent : c_fg, 1);
}

static void draw_bottom(app_t *A, double now) {
    float bh = A->bar_h, lw = A->lw, y0 = A->H - bh, h = bh - lw, y = y0 + lw, x;
    fill(A, 0, y0, A->W, bh, c_bg, 1);
    fill(A, 0, y0, A->W, lw, c_grid, 1);
    if (mb.open) {
        const char *hint;
        switch (mb.kind) {
        case MB_ISEARCH: hint = "C-s C-r next   RET stays   C-g goes back"; break;
        case MB_DESCRIBE: hint = "TAB completes   C-n C-p choose   RET describes   C-g quits"; break;
        default: hint = "TAB completes   C-n C-p choose   RET runs   C-g quits";
        }
        const char *lab = mb.kind == MB_ISEARCH && mb.failing ? (mb.dir > 0 ? "failing isearch" : "failing isearch backward")
                                                              : mb.label;
        x = chip(A, 0, y, h, lab, mb.failing ? c_error : c_accent, c_hdr_sel, 1) + A->pad;
        float hw = text_w(&A->fs, hint) + 2 * A->pad;
        {
            size_t rf, rt;
            if (mb_region(&rf, &rt)) {     /* the region, behind the text */
                char a[256], b[256];
                snprintf(a, sizeof a, "%.*s", (int)rf, mb.text);
                snprintf(b, sizeof b, "%.*s", (int)rt, mb.text);
                float ax = text_w(&A->fs, a), bx = text_w(&A->fs, b), lim = A->W - x - hw;
                if (bx > lim) bx = lim;
                if (bx > ax) fill(A, x + ax, y0 + A->pad, bx - ax, bh - 2 * A->pad, c_region, 1);
            }
        }
        label(A, &A->fs, x, y, h, A->W - x - hw, 0, mb.text, c_fg);
        char pre[256];
        snprintf(pre, sizeof pre, "%.*s", (int)mb.caret, mb.text);
        fill(A, x + text_w(&A->fs, pre), y0 + A->pad, lw, bh - 2 * A->pad, c_accent, 1);
        label(A, &A->fs, A->W - A->pad, y, h, hw, 1, hint, c_dim);
        /* the completions, above the bar */
        if (ncand > 0) {
            int maxr = 10, nr = ncand < maxr ? ncand : maxr;
            if (mb.sel >= 0 && mb.sel < mb.top) mb.top = mb.sel;
            if (mb.sel >= mb.top + nr) mb.top = mb.sel - nr + 1;
            float ly = y0 - nr * A->row_h;
            fill(A, 0, ly - lw, A->W, nr * A->row_h + lw, c_bg, 1);
            fill(A, 0, ly - lw, A->W, lw, c_grid, 1);
            for (int i = 0; i < nr && mb.top + i < ncand; i++) {
                int k = mb.top + i;
                const cmd_t *c = &cmds[cand[k]];
                float ry = ly + i * A->row_h;
                char kb[160];
                keys_of(c->name, kb, sizeof kb);
                if (k == mb.sel) fill(A, 0, ry, A->W, A->row_h, c_hdr_sel, 1);
                float kw = label(A, &A->fs, A->W - A->pad, ry, A->row_h, A->W / 3, 1, kb, c_dim);
                float nw = label(A, &A->fs, A->pad, ry, A->row_h, 0, 0, c->name, k == mb.sel ? c_accent : c_fg);
                label(A, &A->fs, A->pad + nw + 3 * A->pad, ry, A->row_h, A->W - kw - nw - 7 * A->pad, 0, c->doc, c_dim);
            }
        }
        return;
    }
    int cap = A->net.mode == MODE_CAPTURE;
    x = chip(A, 0, y, h, cap ? "capture" : "proc", cap ? c_ok : c_warn, c_hdr_sel, 1) + 2 * A->pad;
    float rw = label(A, &A->fs, A->W - A->pad, y, h, A->W / 3, 1, "geolocation db-ip.com (cc by 4.0) - map natural earth",
                     c_dim) + 3 * A->pad;
    float mw = A->W - x - rw;
    if (*pending || describing) {
        char pb[96];
        snprintf(pb, sizeof pb, "%s%s%s", describing ? "describe key: " : "", pending, *pending ? "-" : "");
        label(A, &A->fs, x, y, h, mw, 0, pb, c_accent);
    } else if (*message && now - message_t < 8)
        label(A, &A->fs, x, y, h, mw, 0, message, message_c);
    else if (!cap)
        label(A, &A->fs, x, y, h, mw, 0, "per-host bytes need root or CAP_NET_RAW (make setcap) - F1 help", c_warn);
    else
        label(A, &A->fs, x, y, h, mw, 0, "F1 help   M-x any command   C-n C-p choose a host", c_dim);
}

static float help_w(app_t *A) {
    return A->help_open ? roundf(fminf(fmaxf(A->char_w * 46, A->W * 0.3f), A->W * 0.45f)) : 0;
}

static void draw_help(app_t *A) {
    float w = help_w(A), x0 = A->W - w, top = A->bar_h, bot = A->H - A->bar_h, pad = A->pad;
    float x = x0 + 2 * pad, cw = w - 3 * pad, kw = A->char_w * 18;
    fill(A, x0, top, w, bot - top, c_bg, 1);
    fill(A, x0, top, A->lw, bot - top, c_grid, 1);
    SDL_Rect clip = { (int)x0, (int)top, (int)w, (int)(bot - top) };
    SDL_RenderSetClipRect(A->ren, &clip);
    /* the height of the content, to clamp the scroll */
    int nrow = 3 + 4 + 6 + 3 * 2 + NCMDS;
    float total = nrow * A->row_h;
    if (A->help_scroll > total - (bot - top) + A->row_h) A->help_scroll = total - (bot - top) + A->row_h;
    if (A->help_scroll < 0) A->help_scroll = 0;
    float y = top + pad - A->help_scroll;
    label(A, &A->fs, x, y, A->row_h, cw, 0, "help   F1 closes   M-x any command", c_dim); y += A->row_h;
    label(A, &A->fs, x, y, A->row_h, cw, 0, "C-h k a key   C-h f a command", c_dim); y += A->row_h * 2;
    for (int g = 0; g <= G_HELP; g++) {
        heading(A, x, y, cw, group_name[g]); y += A->row_h;
        for (int i = 0; i < NCMDS; i++) {
            if (cmds[i].group != g) continue;
            char kb[160];
            keys_of(cmds[i].name, kb, sizeof kb);
            label(A, &A->fs, x, y, A->row_h, kw - pad, 0, *kb ? kb : "M-x", *kb ? c_accent : c_dim);
            label(A, &A->fs, x + kw, y, A->row_h, cw - kw, 0, cmds[i].name, c_text);
            y += A->row_h;
        }
        y += A->row_h;
    }
    static const char *mouse[][2] = { { "drag", "turn the globe" }, { "wheel", "zoom, or scroll the table" },
                                      { "click", "select a host" }, { "right click", "deselect" } };
    heading(A, x, y, cw, "mouse"); y += A->row_h;
    for (int i = 0; i < 4; i++) {
        label(A, &A->fs, x, y, A->row_h, kw - pad, 0, mouse[i][0], c_accent);
        label(A, &A->fs, x + kw, y, A->row_h, cw - kw, 0, mouse[i][1], c_text);
        y += A->row_h;
    }
    SDL_RenderSetClipRect(A->ren, NULL);
}

static void draw_ui(app_t *A, double t, double now) {
    float s = A->s, pad = A->pad;
    float top = A->bar_h, bot = A->H - A->bar_h, m = 2 * pad;
    float pw = clampf(A->W * 0.40f, A->char_w * 52, A->char_w * 90);
    if (pw > A->W * 0.6f) pw = A->W * 0.6f;
    float px = A->W - pw - m;

    A->globe_rect = (SDL_FRect){ m, top + pad, px - 2 * m, bot - top - 2 * pad };
    A->gcx = A->globe_rect.x + A->globe_rect.w / 2;
    A->gcy = A->globe_rect.y + A->globe_rect.h / 2;
    A->gR = fminf(A->globe_rect.w, A->globe_rect.h) * 0.36f * A->zoom;
    (void)s;

    draw_background(A, t);
    draw_globe(A, t, now);

    /* right panels */
    float y = top + pad;
    heading(A, px, y, pw, "throughput");
    y += A->row_h;
    draw_stats(A, px, y, pw);
    y += stats_h(A) + pad;
    heading(A, px, y, pw, "bandwidth");
    y += A->row_h;
    float gh = clampf(A->H * 0.18f, A->row_h * 4, A->row_h * 10);
    draw_graph(A, px, y, pw, gh);
    y += gh + pad;
    char tt2[64];
    snprintf(tt2, sizeof tt2, "endpoints  %d", A->nrows);
    heading(A, px, y, pw, tt2);
    y += A->row_h;
    draw_table(A, px, y, pw, bot - pad - y, now);

    draw_selected_card(A, now);

    /* home and view, under the globe */
    float ly = A->globe_rect.y + A->globe_rect.h - A->row_h;
    char vs[96];
    snprintf(vs, sizeof vs, "lon %+07.2f  lat %+06.2f  zoom %.2fx", remainderf(A->lam0, 2 * (float)M_PI) * 180 / M_PI,
             A->phi0 * 180 / M_PI, A->zoom);
    float vw = label(A, &A->fs, A->globe_rect.x + A->globe_rect.w, ly, A->row_h, 0, 1, vs, c_dim);
    if (A->home_valid) {
        char hl[160];
        snprintf(hl, sizeof hl, "home  %s", A->home_label);
        label(A, &A->fs, A->globe_rect.x, ly, A->row_h, A->globe_rect.w - vw - 2 * pad, 0, hl, c_dim);
    }

    if (A->help_open) draw_help(A);
    draw_top(A);
    draw_bottom(A, now);
}

/* ------------------------------------------------------------------ */
/* the desktop: Xft.dpi, fonts, the window's class and icon             */

/* Xft.dpi from the X resource database, as nebu reads it; 96 without one */
static double read_dpi(void) {
    double dpi = 96;
    Display *d = XOpenDisplay(NULL);
    if (!d) return dpi;
    char *rms = XResourceManagerString(d), *type;
    XrmValue v;
    XrmDatabase db;
    XrmInitialize();
    if (rms && (db = XrmGetStringDatabase(rms))) {
        if (XrmGetResource(db, "Xft.dpi", "Xft.Dpi", &type, &v) && v.addr && atof(v.addr) > 0) dpi = atof(v.addr);
        XrmDestroyDatabase(db);
    }
    XCloseDisplay(d);
    return dpi;
}

/* the interface font at Xft.dpi, and nebu's metrics derived from its line height */
static int setup_fonts(app_t *A) {
    int px = (int)lround(FONT_PT * A->dpi * A->ui_scale / 72.0);
    if (px < 6) px = 6;
    font_t fs, fb;
    if (!font_load(&fs, A->ren, A->fontpath, px, 0)) return 0;
    if (!font_load(&fb, A->ren, A->fontpath, 2 * px, 1)) { font_free(&fs); return 0; }
    font_free(&A->fs);
    font_free(&A->fb);
    A->fs = fs;
    A->fb = fb;
    A->line_h = A->fs.line_h > 0 ? A->fs.line_h : 1;
    A->char_w = A->fs.adv > 0 ? A->fs.adv : 1;
    A->pad = roundf(A->line_h / 4);
    A->row_h = A->line_h + A->pad;
    A->bar_h = A->row_h + A->pad;
    A->lw = fmaxf(1, roundf((float)(A->dpi / 96)));
    A->s = A->line_h / 24;
    return 1;
}

/* WM_CLASS ("netglobe", "Netglobe"): SDL gives both halves the same name. Set while the
 * window is still unmapped, so that a window manager matching on the class sees it. */
static void set_wm_class(SDL_Window *w) {
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (!SDL_GetWindowWMInfo(w, &info) || info.subsystem != SDL_SYSWM_X11) return;
    XClassHint ch = { "netglobe", "Netglobe" };
    XSetClassHint(info.info.x11.display, info.info.x11.window, &ch);
    XFlush(info.info.x11.display);
}

/* distance from p to the segment ab */
static float seg_dist(float px, float py, float ax, float ay, float bx, float by) {
    float dx = bx - ax, dy = by - ay, t = ((px - ax) * dx + (py - ay) * dy) / (dx * dx + dy * dy);
    t = clampf(t, 0, 1);
    return hypotf(px - ax - t * dx, py - ay - t * dy);
}

/* The window icon: a globe, drawn as veda draws its neon icons - a 24 unit design space, a halo
 * stroke 5.0 wide at alpha 0.22 under a core stroke 1.8 wide, in the accent, on transparency. */
static void set_icon(SDL_Window *w) {
    enum { N = 128 };
    const float k = N / 24.0f, core = 1.8f / 2, halo = 5.0f / 2;
    SDL_Surface *s = SDL_CreateRGBSurfaceWithFormat(0, N, N, 32, SDL_PIXELFORMAT_RGBA32);
    if (!s) return;
    float ex[97], ey[97];
    for (int i = 0; i <= 96; i++) {          /* the meridian: an ellipse, polygonised */
        float a = i * 6.2831853f / 96;
        ex[i] = 12 + 3.6f * cosf(a);
        ey[i] = 12 + 8.6f * sinf(a);
    }
    for (int y = 0; y < N; y++)
        for (int x = 0; x < N; x++) {
            float ux = (x + 0.5f) / k, uy = (y + 0.5f) / k, d;
            d = fabsf(hypotf(ux - 12, uy - 12) - 8.6f);                 /* the limb */
            d = fminf(d, seg_dist(ux, uy, 3.4f, 12, 20.6f, 12));        /* the equator */
            for (int i = 0; i < 96; i++) d = fminf(d, seg_dist(ux, uy, ex[i], ey[i], ex[i + 1], ey[i + 1]));
            float cov = clampf((core - d) * k + 0.5f, 0, 1);
            float hal = clampf((halo - d) * k + 0.5f, 0, 1) * 0.22f;
            float a = cov + hal * (1 - cov);
            ((Uint32 *)s->pixels)[y * (s->pitch / 4) + x] =
                SDL_MapRGBA(s->format, (Uint8)(c_accent.r * 255), (Uint8)(c_accent.g * 255), (Uint8)(c_accent.b * 255),
                            (Uint8)(a * 255));
        }
    SDL_SetWindowIcon(w, s);
    SDL_FreeSurface(s);
}

/* ---- keys from SDL, in emacs notation */

static int mod_key(SDL_Keycode k) {
    return k == SDLK_LCTRL || k == SDLK_RCTRL || k == SDLK_LSHIFT || k == SDLK_RSHIFT || k == SDLK_LALT ||
           k == SDLK_RALT || k == SDLK_LGUI || k == SDLK_RGUI || k == SDLK_MODE || k == SDLK_CAPSLOCK;
}

static const char *special_name(SDL_Keycode k, int shift) {
    static char fk[8];
    switch (k) {
    case SDLK_RETURN: case SDLK_KP_ENTER: return "RET";
    case SDLK_TAB: return shift ? "<backtab>" : "TAB";
    case SDLK_ESCAPE: return "ESC";
    case SDLK_BACKSPACE: return "DEL";
    case SDLK_DELETE: case SDLK_KP_PERIOD: return "<delete>";
    case SDLK_UP: case SDLK_KP_8: return "<up>";
    case SDLK_DOWN: case SDLK_KP_2: return "<down>";
    case SDLK_LEFT: case SDLK_KP_4: return "<left>";
    case SDLK_RIGHT: case SDLK_KP_6: return "<right>";
    case SDLK_PAGEUP: case SDLK_KP_9: return "<prior>";
    case SDLK_PAGEDOWN: case SDLK_KP_3: return "<next>";
    case SDLK_HOME: case SDLK_KP_7: return "<home>";
    case SDLK_END: case SDLK_KP_1: return "<end>";
    case SDLK_KP_PLUS: return "+";
    case SDLK_KP_MINUS: return "-";
    default: break;
    }
    if (k >= SDLK_F1 && k <= SDLK_F12) {
        snprintf(fk, sizeof fk, "<f%d>", (int)(k - SDLK_F1 + 1));
        return fk;
    }
    return NULL;
}

/* the character a modified key types, when no SDL_TEXTINPUT says it: a US layout. Only the
 * fallback when the X key event is not at hand (see x_key_text). */
static int shifted(int c) {
    static const char from[] = "`1234567890-=[]\\;',./", to[] = "~!@#$%^&*()_+{}|:\"<>?";
    if (c >= 'a' && c <= 'z') return c - 32;
    const char *p = strchr(from, c);
    return p ? to[p - from] : c;
}

/* The character an X key press types under the layout in use, with Shift and AltGr but
 * without Control, Alt and Super: on a German keyboard Alt+Shift+< is M->, which no US table
 * knows. UTF-8 into out (at least 8 bytes); 0 if the key types no character. */
static int x_key_text(const XKeyEvent *xk, char *out) {
    XKeyEvent k = *xk;
    KeySym ks = NoSymbol;
    char latin1[8];
    unsigned cp;
    k.state &= ~(unsigned)(ControlMask | Mod1Mask | Mod4Mask);
    XLookupString(&k, latin1, sizeof latin1, &ks, NULL);
    if (ks >= 0x20 && ks <= 0xff && ks != 0x7f) cp = (unsigned)ks;        /* Latin-1 keysyms */
    else if ((ks & 0xff000000) == 0x01000000) cp = (unsigned)(ks & 0xffffff); /* Unicode keysyms */
    else return 0;
    if (cp < 0x80) out[0] = (char)cp, out[1] = 0;
    else if (cp < 0x800) out[0] = (char)(0xC0 | cp >> 6), out[1] = (char)(0x80 | (cp & 0x3F)), out[2] = 0;
    else if (cp < 0x10000)
        out[0] = (char)(0xE0 | cp >> 12), out[1] = (char)(0x80 | (cp >> 6 & 0x3F)),
        out[2] = (char)(0x80 | (cp & 0x3F)), out[3] = 0;
    else
        out[0] = (char)(0xF0 | cp >> 18), out[1] = (char)(0x80 | (cp >> 12 & 0x3F)),
        out[2] = (char)(0x80 | (cp >> 6 & 0x3F)), out[3] = (char)(0x80 | (cp & 0x3F)), out[4] = 0;
    return 1;
}

static void modded(char *out, size_t n, int ctrl, int meta, int shift, const char *base) {
    snprintf(out, n, "%s%s%s%s", ctrl ? "C-" : "", meta ? "M-" : "", shift ? "S-" : "", base);
}

/* ------------------------------------------------------------------ */
/* setup                                                                */

static int file_exists(const char *p) {
    struct stat st;
    return stat(p, &st) == 0;
}

/* where "make install" puts the data files; set by configure */
#ifndef NETGLOBE_DATADIR
#define NETGLOBE_DATADIR "/usr/local/share/netglobe"
#endif

static int find_data(const char *name, char *out, size_t n) {
    char exe[PATH_MAX];
    ssize_t l = readlink("/proc/self/exe", exe, sizeof exe - 1);
    const char *dirs[4] = { "data", NULL, NULL, NETGLOBE_DATADIR };
    char d1[PATH_MAX + 16], d2[PATH_MAX + 16];
    if (l > 0) {
        exe[l] = 0;
        char *dn = dirname(exe);
        snprintf(d1, sizeof d1, "%s/data", dn);
        snprintf(d2, sizeof d2, "%s/../data", dn);
        dirs[1] = d1;
        dirs[2] = d2;
    }
    for (int i = 0; i < 4; i++) {
        if (!dirs[i]) continue;
        snprintf(out, n, "%s/%s", dirs[i], name);
        if (file_exists(out)) return 1;
    }
    return 0;
}

static void detect_home(app_t *A) {
    if (!A->have_db) return;
    struct ifaddrs *ifa, *p;
    if (getifaddrs(&ifa) < 0) return;
    for (int pass = 0; pass < 2 && !A->home_valid; pass++) {
        for (p = ifa; p; p = p->ifa_next) {
            if (!p->ifa_addr) continue;
            uint8_t a[16] = { 0 };
            int v4;
            if (p->ifa_addr->sa_family == AF_INET && pass == 0) {
                a[10] = a[11] = 0xff;
                memcpy(a + 12, &((struct sockaddr_in *)p->ifa_addr)->sin_addr, 4);
                v4 = 1;
            } else if (p->ifa_addr->sa_family == AF_INET6 && pass == 1) {
                memcpy(a, &((struct sockaddr_in6 *)p->ifa_addr)->sin6_addr, 16);
                v4 = 0;
            } else continue;
            if (addr_is_local_scope(a, v4)) continue;
            geo_t g;
            if (mmdb_lookup(&A->db, a, v4, &g)) {
                A->home_valid = 1;
                A->home_lat = g.lat;
                A->home_lon = g.lon;
                char city[96];
                snprintf(city, sizeof city, "%s", g.city);
                char *paren = strstr(city, " (");
                if (paren) *paren = 0;
                snprintf(A->home_label, sizeof A->home_label, "%s%s%s  (via %s)", city, city[0] ? ", " : "", g.cc, p->ifa_name);
                break;
            }
        }
    }
    freeifaddrs(ifa);
}

static void usage(const char *p) {
    printf("usage: %s [options]\n"
           "  -i, --iface IF      capture only on interface IF (default: all)\n"
           "  -p, --proc          force /proc mode (no packet capture)\n"
           "  -n, --no-dns        disable reverse DNS lookups\n"
           "      --home LAT,LON  set home location (default: geolocate public local address)\n"
           "      --hires         use 1:50m coastlines instead of 1:110m land outlines\n"
           "      --db FILE       GeoIP database (.mmdb)\n"
           "      --map FILE      GeoJSON outline file\n"
           "  -f, --fullscreen    start fullscreen\n"
           "\n"
           "Per-host byte counts need raw packet capture: run as root or give the binary\n"
           "CAP_NET_RAW:  setcap cap_net_raw,cap_net_admin=eip %s\n", p, p);
}

int main(int argc, char **argv) {
    static app_t A;
    const char *iface = NULL, *dbpath = NULL, *mappath = NULL;
    int dns = 1, force_proc = 0, hires = 0, fullscreen = 0;
    double hlat = 0, hlon = 0;
    int home_set = 0;
    const char *shot = NULL;
    static struct option opts[] = {
        { "iface", 1, 0, 'i' }, { "proc", 0, 0, 'p' }, { "no-dns", 0, 0, 'n' }, { "home", 1, 0, 'H' },
        { "hires", 0, 0, 'R' }, { "db", 1, 0, 'D' }, { "map", 1, 0, 'M' }, { "fullscreen", 0, 0, 'f' },
        { "screenshot", 1, 0, 'S' }, { "help", 0, 0, 'h' }, { 0, 0, 0, 0 }
    };
    int o;
    while ((o = getopt_long(argc, argv, "i:pnfh", opts, NULL)) != -1) {
        switch (o) {
        case 'i': iface = optarg; break;
        case 'p': force_proc = 1; break;
        case 'n': dns = 0; break;
        case 'H': if (sscanf(optarg, "%lf,%lf", &hlat, &hlon) == 2) home_set = 1; break;
        case 'R': hires = 1; break;
        case 'D': dbpath = optarg; break;
        case 'M': mappath = optarg; break;
        case 'f': fullscreen = 1; break;
        case 'S': shot = optarg; break;
        default: usage(argv[0]); return o == 'h' ? 0 : 1;
        }
    }

    char path[PATH_MAX + 64];
    if (dbpath) snprintf(path, sizeof path, "%s", dbpath);
    else find_data("dbip-city-lite.mmdb", path, sizeof path);
    A.have_db = mmdb_open(&A.db, path);
    if (!A.have_db) fprintf(stderr, "warning: could not open GeoIP database '%s' - no geolocation\n", path);

    if (mappath) snprintf(path, sizeof path, "%s", mappath);
    else find_data(hires ? "coast-50m.geojson" : "land-110m.geojson", path, sizeof path);
    if (!outline_load(&A.coast, path)) fprintf(stderr, "warning: could not load map outlines '%s'\n", path);

    if (!net_start(&A.net, iface, dns, force_proc)) {
        fprintf(stderr, "error: %s\n", A.net.status);
        return 1;
    }
    if (A.net.mode == MODE_PROC)
        fprintf(stderr, "note: no raw socket access (%s).\n      Run as root or: setcap cap_net_raw,cap_net_admin=eip %s\n",
                A.net.status, argv[0]);

    if (home_set) {
        A.home_valid = 1;
        A.home_lat = hlat;
        A.home_lon = hlon;
        snprintf(A.home_label, sizeof A.home_label, "%.2f, %.2f", hlat, hlon);
    } else {
        detect_home(&A);
    }
    if (A.home_valid) latlon_to_vec(A.home_lat, A.home_lon, A.home_w);

    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1");
    SDL_SetHint(SDL_HINT_VIDEO_X11_NET_WM_BYPASS_COMPOSITOR, "0");
    if (SDL_Init(SDL_INIT_VIDEO) < 0) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    SDL_DisplayMode dm;
    int ww = 1600, wh = 940;
    if (SDL_GetDesktopDisplayMode(0, &dm) == 0) {
        ww = (int)(dm.w * 0.85);
        wh = (int)(dm.h * 0.85);
    }
    A.win = SDL_CreateWindow("netglobe - live traffic", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, ww, wh,
                             SDL_WINDOW_HIDDEN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI |
                                 (fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0));
    if (!A.win) {
        fprintf(stderr, "SDL_CreateWindow: %s\n", SDL_GetError());
        return 1;
    }
    A.ren = SDL_CreateRenderer(A.win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!A.ren) A.ren = SDL_CreateRenderer(A.win, -1, 0);
    if (!A.ren) {
        fprintf(stderr, "SDL_CreateRenderer: %s\n", SDL_GetError());
        return 1;
    }
    /* The class and the icon go on the window before it maps, where fvwm's Style looks. Only
     * now: creating an OpenGL renderer may make SDL destroy the X window and create another. */
    set_wm_class(A.win);
    set_icon(A.win);
    SDL_ShowWindow(A.win);
    SDL_GetRendererOutputSize(A.ren, &A.W, &A.H);

    if (!font_find(DEFAULT_FONT, A.fontpath, sizeof A.fontpath) &&
        !font_find("monospace", A.fontpath, sizeof A.fontpath)) {
        fprintf(stderr, "error: no monospace font found via fontconfig\n");
        return 1;
    }
    A.dpi = read_dpi();
    A.ui_scale = 1;
    if (!setup_fonts(&A)) {
        fprintf(stderr, "error: cannot load font %s\n", A.fontpath);
        return 1;
    }
    A.dot = make_dot_texture(A.ren);

    A.view = calloc(MAX_HOSTS, sizeof(vhost_t));
    A.rows = calloc(MAX_HOSTS, sizeof(int));
    srand(1234);
    for (int i = 0; i < 400; i++) {
        A.stars[i][0] = rand() / (float)RAND_MAX;
        A.stars[i][1] = rand() / (float)RAND_MAX;
        float r = rand() / (float)RAND_MAX;
        A.stars[i][2] = r * r;
    }
    A.zoom = 1;
    A.autorot = 1;
    A.show_arcs = 1;
    A.show_lan = 1;
    A.hover_row = -1;
    if (A.home_valid) home_view(&A);
    else A.phi0 = 0.35f;
    g_proc_mode = A.net.mode == MODE_PROC;
    A.t0 = now_sec();
    A.last_tick = A.t0;
    double last_frame = A.t0;
    SDL_StartTextInput();
    SDL_EventState(SDL_SYSWMEVENT, SDL_ENABLE);   /* the X key events, for x_key_text */

    while (running) {
        SDL_Event e;
        int winw, winh;
        SDL_GetWindowSize(A.win, &winw, &winh);
        float sx = (float)A.W / winw, sy = (float)A.H / winh;
        /* A key with C- or M- on a character. Its character is what the layout types for the
         * key with Shift and AltGr (x_key_text, from the X event SDL hands over just before the
         * SDL_KEYDOWN); an SDL_TEXTINPUT, if one follows, says the same. Without X, a US
         * layout is assumed. */
        int pend = 0, pend_c = 0, pend_m = 0;
        char pend_txt[8] = "", x_txt[8] = "", kn[64];
        while (SDL_PollEvent(&e)) {
            if (pend && e.type != SDL_TEXTINPUT) {
                modded(kn, sizeof kn, pend_c, pend_m, 0, pend_txt);
                key(&A, kn, NULL);
                pend = 0;
            }
            switch (e.type) {
            case SDL_SYSWMEVENT:
                if (e.syswm.msg->subsystem == SDL_SYSWM_X11 && e.syswm.msg->msg.x11.event.type == KeyPress &&
                    !x_key_text(&e.syswm.msg->msg.x11.event.xkey, x_txt))
                    x_txt[0] = 0;
                break;
            case SDL_QUIT: running = 0; break;
            case SDL_WINDOWEVENT:
                if (e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) SDL_GetRendererOutputSize(A.ren, &A.W, &A.H);
                break;
            case SDL_KEYDOWN: {
                SDL_Keycode k = e.key.keysym.sym;
                Uint16 m = e.key.keysym.mod;
                int ctrl = !!(m & KMOD_CTRL), meta = !!(m & (KMOD_ALT | KMOD_GUI)), shift = !!(m & KMOD_SHIFT);
                if (mod_key(k)) break;
                const char *sp = special_name(k, shift);
                if (sp) {
                    modded(kn, sizeof kn, ctrl, meta, shift && k != SDLK_TAB && sp[0] == '<', sp);
                    key(&A, kn, NULL);
                } else if (k == SDLK_SPACE && (ctrl || meta)) {
                    modded(kn, sizeof kn, ctrl, meta, 0, "SPC");
                    key(&A, kn, NULL);
                } else if ((ctrl || meta) && x_txt[0] && (unsigned char)x_txt[0] > 32 && x_txt[0] != 127) {
                    pend = 1, pend_c = ctrl, pend_m = meta;
                    snprintf(pend_txt, sizeof pend_txt, "%s", x_txt);
                } else if ((ctrl || meta) && !x_txt[0] && k > 32 && k < 127) {
                    pend = 1, pend_c = ctrl, pend_m = meta;
                    pend_txt[0] = (char)(shift ? shifted((int)k) : (int)k), pend_txt[1] = 0;
                }
                x_txt[0] = 0;
                break;
            }
            case SDL_TEXTINPUT: {
                const char *t = e.text.text;
                if (pend) {
                    /* the layout's own word for the character wins; a control character
                       (C-a as 0x01) says nothing */
                    if ((unsigned char)t[0] > 32 && t[0] != 127) snprintf(pend_txt, sizeof pend_txt, "%s", t);
                    modded(kn, sizeof kn, pend_c, pend_m, 0, pend_txt);
                    pend = 0;
                    key(&A, kn, NULL);
                } else if (t[0] == ' ' && !t[1])
                    key(&A, "SPC", t);
                else if (t[0])
                    key(&A, t, t);
                break;
            }
            case SDL_MOUSEBUTTONDOWN: {
                float mx = e.button.x * sx, my = e.button.y * sy;
                if (e.button.button == SDL_BUTTON_RIGHT) { A.sel_valid = 0; A.focus = 0; break; }
                if (e.button.button != SDL_BUTTON_LEFT) break;
                SDL_FPoint pt = { mx, my };
                if (A.help_open && mx >= A.W - help_w(&A)) break;
                if (SDL_PointInFRect(&pt, &A.table_rect)) {
                    int r = (int)((my - A.row_y0) / A.row_h2);
                    if (my >= A.row_y0 && r < A.rows_visible && r + A.scroll < A.nrows)
                        select_host(&A, &A.view[A.rows[r + A.scroll]].h);
                } else if (SDL_PointInFRect(&pt, &A.globe_rect)) {
                    A.dragging = 1;
                    A.drag_moved = 0;
                    A.drag_x = mx;
                    A.drag_y = my;
                }
                break;
            }
            case SDL_MOUSEBUTTONUP:
                if (e.button.button == SDL_BUTTON_LEFT && A.dragging) {
                    A.dragging = 0;
                    if (!A.drag_moved) {
                        /* click: pick nearest marker */
                        float mx = e.button.x * sx, my = e.button.y * sy;
                        proj_t P = { cosf(A.lam0), sinf(A.lam0), cosf(A.phi0), sinf(A.phi0), A.gcx, A.gcy, A.gR };
                        float best = A.row_h;
                        host_t *bh = NULL;
                        for (int i = 0; i < A.nview && i < MAX_MARKERS * 2; i++) {
                            if (A.view[i].h.geo_state != GEO_OK) continue;
                            float x, y, z;
                            project(&P, A.view[i].w, 1, &x, &y, &z, NULL);
                            if (z <= 0) continue;
                            float d = hypotf(x - mx, y - my);
                            if (d < best) { best = d; bh = &A.view[i].h; }
                        }
                        if (bh) select_host(&A, bh);
                    }
                }
                break;
            case SDL_MOUSEMOTION: {
                float mx = e.motion.x * sx, my = e.motion.y * sy;
                if (A.dragging) {
                    float dx = mx - A.drag_x, dy = my - A.drag_y;
                    if (fabsf(dx) + fabsf(dy) > 3) A.drag_moved = 1;
                    if (A.drag_moved) {
                        A.focus = 0;
                        float k = 1.0f / A.gR;
                        A.lam0 -= dx * k;
                        A.phi0 = clampf(A.phi0 + dy * k, -1.4f, 1.4f);
                        A.vlam = -dx * k * 60;
                        A.vphi = dy * k * 60;
                        A.drag_x = mx;
                        A.drag_y = my;
                        A.last_interact = now_sec();
                    }
                }
                SDL_FPoint pt = { mx, my };
                A.hover_row = -1;
                if (SDL_PointInFRect(&pt, &A.table_rect) && my >= A.row_y0) {
                    int r = (int)((my - A.row_y0) / A.row_h2);
                    if (r < A.rows_visible && r + A.scroll < A.nrows) A.hover_row = r + A.scroll;
                }
                break;
            }
            case SDL_MOUSEWHEEL: {
                int mxi, myi;
                SDL_GetMouseState(&mxi, &myi);
                SDL_FPoint pt = { mxi * sx, myi * sy };
                if (A.help_open && pt.x >= A.W - help_w(&A)) A.help_scroll -= e.wheel.y * 3 * A.row_h;
                else if (SDL_PointInFRect(&pt, &A.table_rect)) A.scroll -= e.wheel.y * 3;
                else A.zoom = clampf(A.zoom * powf(1.12f, (float)e.wheel.y), 0.5f, 4);
                break;
            }
            }
        }
        if (pend) {
            modded(kn, sizeof kn, pend_c, pend_m, 0, pend_txt);
            key(&A, kn, NULL);
        }

        double now = now_sec();
        float dt = (float)(now - last_frame);
        if (dt > 0.1f) dt = 0.1f;
        last_frame = now;
        if (now - A.last_tick >= TICK) tick(&A, now);

        /* camera */
        if (!A.dragging) {
            if (A.focus) {
                float dl = remainderf(A.focus_lam - A.lam0, 2 * (float)M_PI);
                float k = 1 - expf(-dt * 4);
                A.lam0 += dl * k;
                A.phi0 += (A.focus_phi - A.phi0) * k;
            } else {
                A.lam0 += A.vlam * dt;
                A.phi0 = clampf(A.phi0 + A.vphi * dt, -1.4f, 1.4f);
                float damp = expf(-dt * 3);
                A.vlam *= damp;
                A.vphi *= damp;
                if (A.autorot && !A.sel_valid && now - A.last_interact > 4) A.lam0 += dt * 0.07f;
            }
        }
        A.lam0 = remainderf(A.lam0, 2 * (float)M_PI);

        /* fvwm and emacs: the accent marks the window with the keyboard, white the others */
        A.focused = !!(SDL_GetWindowFlags(A.win) & SDL_WINDOW_INPUT_FOCUS);
        draw_ui(&A, now - A.t0, now);
        if (shot && now - A.t0 > 7) {
            SDL_Surface *ss = SDL_CreateRGBSurfaceWithFormat(0, A.W, A.H, 32, SDL_PIXELFORMAT_ARGB8888);
            SDL_RenderReadPixels(A.ren, NULL, SDL_PIXELFORMAT_ARGB8888, ss->pixels, ss->pitch);
            SDL_SaveBMP(ss, shot);
            SDL_FreeSurface(ss);
            running = 0;
        }
        SDL_RenderPresent(A.ren);
    }

    net_stop(&A.net);
    font_free(&A.fs);
    font_free(&A.fb);
    SDL_DestroyTexture(A.dot);
    batch_free(&A.add);
    batch_free(&A.blend);
    SDL_DestroyRenderer(A.ren);
    SDL_DestroyWindow(A.win);
    SDL_Quit();
    outline_free(&A.coast);
    mmdb_close(&A.db);
    return 0;
}
