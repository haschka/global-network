/* NETGLOBE - futuristic live network monitor
 *
 * raw packet capture -> per remote host accounting -> local GeoIP lookup
 * -> neon wireframe globe with pulses, arcs and a live host table (SDL2)
 */
#define _GNU_SOURCE
#include <SDL2/SDL.h>
#include <arpa/inet.h>
#include <getopt.h>
#include <ifaddrs.h>
#include <libgen.h>
#include <limits.h>
#include <math.h>
#include <netinet/in.h>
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

static const rgb_t C_RX    = { 0.13f, 1.00f, 0.77f };  /* inbound: neon mint   */
static const rgb_t C_TX    = { 1.00f, 0.25f, 0.82f };  /* outbound: magenta    */
static const rgb_t C_COAST = { 0.00f, 0.70f, 1.00f };  /* continent outlines   */
static const rgb_t C_GRID  = { 0.25f, 0.45f, 1.00f };
static const rgb_t C_HUD   = { 0.35f, 0.85f, 1.00f };
static const rgb_t C_AMBER = { 1.00f, 0.72f, 0.22f };
static const rgb_t C_DIM   = { 0.48f, 0.62f, 0.72f };
static const rgb_t C_WHITE = { 1.00f, 1.00f, 1.00f };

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
    float s;               /* ui scale */
    font_t fs, fm, fb, ft;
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
    float row_y0, row_h;
    int rows_visible;
    SDL_FRect globe_rect;
    float gcx, gcy, gR;

    int home_valid;
    float home_w[3];
    double home_lat, home_lon;
    char home_label[96];

    int show_lan, show_arcs;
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

/* ellipsize to width */
static void fit(font_t *f, const char *s, float maxw, char *out, size_t n) {
    snprintf(out, n, "%s", s);
    if (text_w(f, out) <= maxw) return;
    size_t l = strlen(out);
    while (l > 0) {
        out[--l] = 0;
        char tmp[256];
        snprintf(tmp, sizeof tmp, "%s..", out);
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
    SDL_SetRenderDrawColor(A->ren, 2, 5, 11, 255);
    SDL_RenderClear(A->ren);
    batch_t *b = &A->add;
    /* soft vertical gradient glow at the bottom */
    vgrad_quad(b, 0, A->H * 0.55f, A->W, A->H * 0.45f, rgb(0.0f, 0.25f, 0.5f), 0, 0.10f);
    /* fine grid */
    float g = 48 * A->s;
    for (float x = fmodf((float)t * 6 * A->s, g); x < A->W; x += g)
        glow_line(b, x, 0, x, A->H, C_GRID, 0.035f, 0.5f, 0);
    for (float y = 0; y < A->H; y += g)
        glow_line(b, 0, y, A->W, y, C_GRID, 0.035f, 0.5f, 0);
    /* sweep line */
    float sy = fmodf((float)t * 90 * A->s, A->H + 200 * A->s) - 100 * A->s;
    vgrad_quad(b, 0, sy - 60 * A->s, A->W, 60 * A->s, C_HUD, 0, 0.035f);
    glow_line(b, 0, sy, A->W, sy, C_HUD, 0.06f, 0.6f, 3 * A->s);
    /* stars */
    for (int i = 0; i < 400; i++) {
        float tw = 0.5f + 0.5f * sinf((float)t * (0.5f + A->stars[i][2] * 2) + i);
        float x = A->stars[i][0] * A->W, y = A->stars[i][1] * A->H;
        float sz = (0.5f + A->stars[i][2]) * A->s;
        solid_quad(b, x, y, sz, sz, rgb(0.7f, 0.85f, 1), 0.15f + 0.45f * tw * A->stars[i][2]);
    }
    batch_flush(A->ren, b, SDL_BLENDMODE_ADD);
}

/* chamfered translucent panel with neon frame. fills go to blend batch, lines to add batch */
static void panel(app_t *A, float x, float y, float w, float h, const char *title, rgb_t c) {
    float ch = 14 * A->s;
    float px[6] = { x + ch, x + w, x + w, x + w - ch, x, x };
    float py[6] = { y, y, y + h - ch, y + h, y + h, y + ch };
    float mx = x + w / 2, my = y + h / 2;
    rgb_t fill = rgb(0.01f, 0.04f, 0.08f);
    for (int i = 0; i < 6; i++) {
        int j = (i + 1) % 6;
        solid_tri(&A->blend, mx, my, px[i], py[i], px[j], py[j], fill, 0.78f, fill, 0.78f, fill, 0.78f);
        glow_line(&A->add, px[i], py[i], px[j], py[j], c, 0.30f, 0.6f * A->s, 3 * A->s);
    }
    /* bright corner accents */
    float L = 26 * A->s;
    glow_line(&A->add, x + ch, y, x + ch + L, y, c, 0.9f, 0.9f * A->s, 5 * A->s);
    glow_line(&A->add, x, y + ch, x + ch, y, c, 0.9f, 0.9f * A->s, 5 * A->s);
    glow_line(&A->add, x + w, y + h - ch, x + w - ch, y + h, c, 0.9f, 0.9f * A->s, 5 * A->s);
    glow_line(&A->add, x + w - ch - L, y + h, x + w - ch, y + h, c, 0.9f, 0.9f * A->s, 5 * A->s);
    (void)title;
}

static void panel_title(app_t *A, float x, float y, const char *title, rgb_t c) {
    text(A->ren, &A->fs, x + 22 * A->s, y + 6 * A->s, title, c, 0.95f, 0.6f);
}

static void arrow(batch_t *b, float x, float y, float sz, int down, rgb_t c, float a) {
    if (down) solid_tri(b, x, y, x + sz, y, x + sz / 2, y + sz * 0.8f, c, a, c, a, c, a);
    else solid_tri(b, x, y + sz * 0.8f, x + sz, y + sz * 0.8f, x + sz / 2, y, c, a, c, a, c, a);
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
    rgb_t cin = rgb(0.0f, 0.03f, 0.07f), cout = rgb(0.0f, 0.10f, 0.20f);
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
                glow_line(ad, bx, by, bx - ca * L, by - sa * L, C_AMBER, 0.95f, 1.0f * s, 5 * s);
                glow_line(ad, bx, by, bx + sa * L, by - ca * L, C_AMBER, 0.95f, 1.0f * s, 5 * s);
            }
            glow_line(ad, x - 40 * s, y, x - r - 4 * s, y, C_AMBER, 0.5f, 0.6f * s, 2 * s);
            glow_line(ad, x + r + 4 * s, y, x + 40 * s, y, C_AMBER, 0.5f, 0.6f * s, 2 * s);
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
        draw_dot(A->ren, A->dot, hx, hy, 12 * s, C_AMBER, 0.9f);
        draw_dot(A->ren, A->dot, hx, hy, (14 + 40 * p) * s, C_AMBER, 0.5f * (1 - p));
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
        rgb_t c = is_sel ? C_AMBER : host_color(&v->h);
        solid_quad(&A->blend, rc.x, rc.y, rc.w, rc.h, rgb(0.0f, 0.02f, 0.05f), 0.72f);
        batch_flush(A->ren, &A->blend, SDL_BLENDMODE_BLEND);
        glow_line(&A->add, x + 4 * s, y - 4 * s, lx - 4 * s, ly + A->fs.line_h, c, 0.6f, 0.6f * s, 2 * s);
        glow_line(&A->add, lx - 4 * s, ly + A->fs.line_h, lx + w, ly + A->fs.line_h, c, 0.6f, 0.6f * s, 2 * s);
        batch_flush(A->ren, &A->add, SDL_BLENDMODE_ADD);
        text(A->ren, &A->fs, lx, ly, lbl, C_WHITE, 0.95f, 0.0f);
        text(A->ren, &A->fs, lx, ly + A->fs.line_h + 2 * s, rs, c, 0.95f, 0.5f);
    }
}

/* ------------------------------------------------------------------ */
/* right side: stats, graph, table                                      */

static void draw_stats(app_t *A, float x, float y, float w, float h) {
    float s = A->s;
    char b1[48], b2[64], b3[48];
    float half = w / 2;
    for (int k = 0; k < 2; k++) {
        float bx = x + 22 * s + k * half;
        rgb_t c = k ? C_TX : C_RX;
        double rate = k ? A->rate_tx : A->rate_rx;
        uint64_t tot = k ? A->tot_tx : A->tot_rx;
        uint64_t pk = k ? A->tot_txp : A->tot_rxp;
        float ty = y + 30 * s;
        arrow(&A->add, bx, ty + 3 * s, 12 * s, !k, c, 0.95f);
        batch_flush(A->ren, &A->add, SDL_BLENDMODE_ADD);
        text(A->ren, &A->fs, bx + 18 * s, ty, k ? "OUTBOUND" : "INBOUND", c, 0.9f, 0.4f);
        fmt_rate(rate, b1, sizeof b1);
        text(A->ren, &A->fb, bx, ty + A->fs.line_h + 2 * s, b1, c, 1, 0.4f);
        fmt_bytes((double)tot, b3, sizeof b3);
        if (A->net.mode == MODE_CAPTURE || A->net.mode == MODE_PROC)
            snprintf(b2, sizeof b2, "TOTAL %s  |  %llu PKTS", b3, (unsigned long long)pk);
        text(A->ren, &A->fs, bx, ty + A->fs.line_h + A->fb.line_h + 4 * s, b2, C_DIM, 0.9f, 0);
    }
    (void)h;
}

static void draw_graph(app_t *A, float x, float y, float w, float h) {
    float s = A->s;
    float gx = x + 16 * s, gy = y + A->fs.line_h + 14 * s, gw = w - 32 * s, gh = h - (gy - y) - 14 * s;
    double mx = 1000;
    for (int i = 0; i < HIST; i++) {
        if (A->hist_rx[i] > mx) mx = A->hist_rx[i];
        if (A->hist_tx[i] > mx) mx = A->hist_tx[i];
    }
    mx *= 1.15;
    batch_t *b = &A->add;
    for (int i = 0; i <= 4; i++) {
        float yy = gy + gh * i / 4;
        glow_line(b, gx, yy, gx + gw, yy, C_GRID, i == 4 ? 0.35f : 0.12f, 0.5f * s, 0);
    }
    for (int i = 0; i <= 8; i++) {
        float xx = gx + gw * i / 8;
        glow_line(b, xx, gy, xx, gy + gh, C_GRID, 0.08f, 0.5f * s, 0);
    }
    for (int k = 0; k < 2; k++) {
        double *hst = k ? A->hist_tx : A->hist_rx;
        rgb_t c = k ? C_TX : C_RX;
        float px = 0, py = 0;
        for (int i = 0; i < HIST; i++) {
            double v = hst[(A->hist_pos + i) % HIST];
            float xx = gx + gw * i / (HIST - 1);
            float yy = gy + gh - (float)(v / mx) * gh;
            if (i > 0) {
                solid_tri(b, px, py, xx, yy, xx, gy + gh, c, 0.22f, c, 0.22f, c, 0.0f);
                solid_tri(b, px, py, xx, gy + gh, px, gy + gh, c, 0.22f, c, 0.0f, c, 0.0f);
                glow_line(b, px, py, xx, yy, c, 0.95f, 0.9f * s, 5 * s);
            }
            px = xx; py = yy;
        }
        draw_dot(A->ren, A->dot, px, py, 0, c, 0); /* keep state consistent */
    }
    batch_flush(A->ren, b, SDL_BLENDMODE_ADD);
    char lb[48];
    fmt_rate(mx, lb, sizeof lb);
    text(A->ren, &A->fs, gx + 4 * s, gy + 2 * s, lb, C_DIM, 0.8f, 0);
    text_r(A->ren, &A->fs, gx + gw - 4 * s, gy + gh - A->fs.line_h - 2 * s, "-2 MIN", C_DIM, 0.6f, 0);
}

static void draw_table(app_t *A, float x, float y, float w, float h, double now) {
    float s = A->s;
    font_t *f = &A->fs;
    float pad = 18 * s;
    float colw = f->adv * 11;
    float c2 = x + w - pad;          /* right edge of TX column */
    float c1 = c2 - colw;            /* right edge of RX column */
    float addr_w = c1 - colw - (x + pad + 16 * s) - 8 * s;
    float hy = y + 30 * s;
    text(A->ren, f, x + pad + 16 * s, hy, "REMOTE HOST / LOCATION", C_HUD, 0.85f, 0.3f);
    text_r(A->ren, f, c1, hy, "RX/s  TOT", C_RX, 0.85f, 0.3f);
    text_r(A->ren, f, c2, hy, "TX/s  TOT", C_TX, 0.85f, 0.3f);
    glow_line(&A->add, x + pad, hy + f->line_h + 4 * s, x + w - pad, hy + f->line_h + 4 * s, C_HUD, 0.35f, 0.5f * s, 2 * s);

    A->row_h = f->line_h * 2 + 10 * s;
    A->row_y0 = hy + f->line_h + 10 * s;
    A->table_rect = (SDL_FRect){ x, y, w, h };
    A->rows_visible = (int)((y + h - 10 * s - A->row_y0) / A->row_h);
    if (A->rows_visible < 1) A->rows_visible = 1;
    int maxscroll = A->nrows - A->rows_visible;
    if (maxscroll < 0) maxscroll = 0;
    if (A->scroll > maxscroll) A->scroll = maxscroll;
    if (A->scroll < 0) A->scroll = 0;

    char buf[256], t1[48], t2[48];
    for (int r = 0; r < A->rows_visible && r + A->scroll < A->nrows; r++) {
        vhost_t *v = &A->view[A->rows[r + A->scroll]];
        host_t *h = &v->h;
        float ry = A->row_y0 + r * A->row_h;
        int is_sel = A->sel_valid && !memcmp(h->addr, A->sel_addr, 16);
        int hover = A->hover_row == r + A->scroll;
        rgb_t hc = host_color(h);
        float age = (float)(now - h->last_seen);
        float fade = age < 30 ? 1.0f : clampf(1 - (age - 30) / 300, 0.35f, 1);
        if (is_sel || hover) {
            solid_quad(&A->add, x + pad - 6 * s, ry - 3 * s, w - 2 * pad + 12 * s, A->row_h - 2 * s,
                       is_sel ? C_AMBER : C_HUD, is_sel ? 0.12f : 0.06f);
        }
        /* activity bar */
        double rate = h->rate_rx + h->rate_tx;
        if (rate > 0) {
            float bw = (float)(log10(1 + rate) / log10(1 + A->max_rate)) * (w - 2 * pad);
            solid_quad(&A->add, x + pad, ry + A->row_h - 6 * s, bw, 1.6f * s, hc, 0.55f);
        }
        batch_flush(A->ren, &A->add, SDL_BLENDMODE_ADD);
        float act = rate > 0 ? 1 : 0.35f;
        draw_dot(A->ren, A->dot, x + pad + 5 * s, ry + f->line_h * 0.55f, (rate > 0 ? 9 : 5) * s, hc, act);

        /* line 1: address | rates */
        rgb_t ac = is_sel ? C_AMBER : C_WHITE;
        fit(f, h->astr, addr_w, buf, sizeof buf);
        text(A->ren, f, x + pad + 16 * s, ry, buf, ac, 0.95f * fade, is_sel ? 0.5f : 0.15f);
        if (A->net.mode == MODE_CAPTURE) {
            fmt_rate(h->rate_rx, t1, sizeof t1);
            fmt_rate(h->rate_tx, t2, sizeof t2);
            text_r(A->ren, f, c1, ry, h->rate_rx > 0 ? t1 : "-", C_RX, h->rate_rx > 0 ? 1 : 0.4f, h->rate_rx > 0 ? 0.5f : 0);
            text_r(A->ren, f, c2, ry, h->rate_tx > 0 ? t2 : "-", C_TX, h->rate_tx > 0 ? 1 : 0.4f, h->rate_tx > 0 ? 0.5f : 0);
        } else {
            text_r(A->ren, f, c2, ry, "n/a", C_DIM, 0.6f, 0);
        }
        /* line 2: location, port, hostname | totals */
        char loc[200];
        if (h->geo_state == GEO_OK) {
            char city[96];
            snprintf(city, sizeof city, "%s", h->geo.city);
            char *paren = strstr(city, " (");
            if (paren) *paren = 0;
            snprintf(loc, sizeof loc, "[%s] %s", h->geo.cc[0] ? h->geo.cc : "??", city[0] ? city : h->geo.country);
        } else if (h->geo_state == GEO_LAN) snprintf(loc, sizeof loc, "[LAN] local network");
        else snprintf(loc, sizeof loc, "[--] unknown");
        char port[32] = "";
        if (h->proto) {
            if (h->port) snprintf(port, sizeof port, " :%u/%s", h->port, proto_name(h->proto));
            else snprintf(port, sizeof port, " %s", proto_name(h->proto));
        }
        snprintf(buf, sizeof buf, "%s%s%s%s", loc, port, h->name[0] ? "  " : "", h->name);
        char fb[256];
        fit(f, buf, addr_w + colw * 0.4f, fb, sizeof fb);
        float lx = x + pad + 16 * s;
        float ly = ry + f->line_h;
        /* colour the location tag amber, the rest dim */
        size_t ll = strlen(loc) < strlen(fb) ? strlen(loc) : strlen(fb);
        char part[256];
        memcpy(part, fb, ll);
        part[ll] = 0;
        float adv = text(A->ren, f, lx, ly, part, C_AMBER, 0.85f * fade, 0);
        text(A->ren, f, lx + adv, ly, fb + ll, C_DIM, 0.85f * fade, 0);
        if (A->net.mode == MODE_CAPTURE) {
            fmt_bytes((double)h->rx, t1, sizeof t1);
            fmt_bytes((double)h->tx, t2, sizeof t2);
            text_r(A->ren, f, c1, ly, t1, C_DIM, 0.85f, 0);
            text_r(A->ren, f, c2, ly, t2, C_DIM, 0.85f, 0);
        }
    }
    /* scrollbar */
    if (A->nrows > A->rows_visible) {
        float th = h - (A->row_y0 - y) - 14 * s;
        float sh = th * A->rows_visible / A->nrows;
        float sy = A->row_y0 + (th - sh) * A->scroll / (float)(A->nrows - A->rows_visible);
        glow_line(&A->add, x + w - 7 * s, A->row_y0, x + w - 7 * s, A->row_y0 + th, C_HUD, 0.12f, 0.6f * s, 0);
        glow_line(&A->add, x + w - 7 * s, sy, x + w - 7 * s, sy + sh, C_HUD, 0.8f, 1.2f * s, 4 * s);
        batch_flush(A->ren, &A->add, SDL_BLENDMODE_ADD);
    }
    if (A->nrows == 0) {
        text(A->ren, f, x + pad + 16 * s, A->row_y0 + 10 * s, "awaiting traffic ...", C_DIM, 0.7f, 0.3f);
    }
}

static void draw_selected_card(app_t *A, double now) {
    vhost_t *v = A->sel_valid ? find_view(A, A->sel_addr) : NULL;
    if (!v) return;
    host_t *h = &v->h;
    float s = A->s;
    font_t *f = &A->fs;
    char lines[12][200];
    int n = 0;
    char a[48], b[48], c[48], d[48];
    snprintf(lines[n++], 200, "%s", h->astr);
    if (h->name[0]) snprintf(lines[n++], 200, "%s", h->name);
    else if (A->net.dns && h->dns_state < 2) snprintf(lines[n++], 200, "resolving ...");
    if (h->geo_state == GEO_OK) {
        snprintf(lines[n++], 200, "%s%s%s (%s)", h->geo.city, h->geo.city[0] ? ", " : "", h->geo.country, h->geo.cc);
        snprintf(lines[n++], 200, "LAT %.3f  LON %.3f", h->geo.lat, h->geo.lon);
        if (A->home_valid) {
            float th = acosf(clampf(dot3(A->home_w, v->w), -1, 1));
            snprintf(lines[n++], 200, "DIST %.0f km  (light %.1f ms RTT)", th * 6371.0, th * 6371.0 * 2 / 299.792);
        }
    } else if (h->geo_state == GEO_LAN) {
        snprintf(lines[n++], 200, "local network address");
    } else {
        snprintf(lines[n++], 200, "location unknown");
    }
    if (h->proto)
        snprintf(lines[n++], 200, "PROTO %s  REMOTE :%u  LOCAL :%u", proto_name(h->proto), h->port, h->lport);
    if (A->net.mode == MODE_CAPTURE) {
        fmt_bytes((double)h->rx, a, sizeof a);
        fmt_rate(h->rate_rx, b, sizeof b);
        fmt_bytes((double)h->tx, c, sizeof c);
        fmt_rate(h->rate_tx, d, sizeof d);
        snprintf(lines[n++], 200, "RX %s  @ %s  (%llu pkts)", a, b, (unsigned long long)h->rxp);
        snprintf(lines[n++], 200, "TX %s  @ %s  (%llu pkts)", c, d, (unsigned long long)h->txp);
        fmt_rate(h->peak, a, sizeof a);
        snprintf(lines[n++], 200, "PEAK %s", a);
    }
    fmt_age(now - h->first_seen, a, sizeof a);
    fmt_age(now - h->last_seen, b, sizeof b);
    snprintf(lines[n++], 200, "FIRST SEEN %s ago  LAST %s ago", a, b);

    float w = 0;
    for (int i = 0; i < n; i++) w = fmaxf(w, text_w(f, lines[i]));
    w = fmaxf(w, 200 * s) + 40 * s;
    float hgt = n * (f->line_h + 2 * s) + 44 * s;
    float x = A->globe_rect.x + 16 * s, y = A->globe_rect.y + 10 * s;
    panel(A, x, y, w, hgt, NULL, C_AMBER);
    batch_flush(A->ren, &A->blend, SDL_BLENDMODE_BLEND);
    batch_flush(A->ren, &A->add, SDL_BLENDMODE_ADD);
    panel_title(A, x, y, "TARGET LOCK", C_AMBER);
    for (int i = 0; i < n; i++) {
        rgb_t c2 = i == 0 ? C_WHITE : (i == 1 && h->name[0]) ? C_HUD : C_DIM;
        text(A->ren, f, x + 20 * s, y + 34 * s + i * (f->line_h + 2 * s), lines[i], c2, 0.95f, i == 0 ? 0.4f : 0);
    }
}

static void draw_ui(app_t *A, double t, double now) {
    float s = A->s;
    float m = 14 * s;
    float header_h = A->ft.line_h + 26 * s;
    float footer_h = A->fs.line_h + 14 * s;
    float pw = clampf(A->W * 0.40f, 520 * s, 860 * s);
    if (pw > A->W * 0.6f) pw = A->W * 0.6f;
    float px = A->W - pw - m;

    A->globe_rect = (SDL_FRect){ m, header_h, px - 2 * m, A->H - header_h - footer_h };
    A->gcx = A->globe_rect.x + A->globe_rect.w / 2;
    A->gcy = A->globe_rect.y + A->globe_rect.h / 2;
    A->gR = fminf(A->globe_rect.w, A->globe_rect.h) * 0.36f * A->zoom;

    draw_background(A, t);
    draw_globe(A, t, now);

    /* header */
    glow_line(&A->add, m, header_h - 8 * s, A->W - m, header_h - 8 * s, C_HUD, 0.35f, 0.5f * s, 3 * s);
    glow_line(&A->add, m, header_h - 8 * s, m + 220 * s, header_h - 8 * s, C_HUD, 0.9f, 1.0f * s, 5 * s);
    batch_flush(A->ren, &A->add, SDL_BLENDMODE_ADD);
    float tx = m + 4 * s;
    tx += text(A->ren, &A->ft, tx, 10 * s, "NETGLOBE", C_HUD, 1, 0.55f);
    text(A->ren, &A->ft, tx + 10 * s, 10 * s, "// LIVE TRAFFIC MONITOR", C_DIM, 0.9f, 0.3f);
    char hdr[256], clk[32];
    time_t tt = time(NULL);
    struct tm tmv;
    gmtime_r(&tt, &tmv);
    strftime(clk, sizeof clk, "%H:%M:%S UTC", &tmv);
    if (A->net.mode == MODE_CAPTURE)
        snprintf(hdr, sizeof hdr, "RAW CAPTURE [%s]  |  %d IFACE  |  %d HOSTS  %d ACTIVE  %d COUNTRIES  |  %s",
                 A->net.iface[0] ? A->net.iface : "all", A->net.nifaces, A->nview, A->active_hosts, A->countries, clk);
    else
        snprintf(hdr, sizeof hdr, "PROC MODE  |  %d HOSTS  %d COUNTRIES  |  %s", A->nview, A->countries, clk);
    text_r(A->ren, &A->fs, A->W - m - 4 * s, 10 * s + (A->ft.line_h - A->fs.line_h) / 2, hdr, C_HUD, 0.9f, 0.3f);
    if (A->net.mode != MODE_CAPTURE)
        text_r(A->ren, &A->fs, A->W - m - 4 * s, 10 * s + A->ft.line_h - 2 * s, A->net.status, C_AMBER, 0.9f, 0.3f);

    /* right panels */
    float y = header_h;
    float sh = A->fs.line_h * 2 + A->fb.line_h + 48 * s;
    float gh = clampf(A->H * 0.20f, 120 * s, 240 * s);
    float th = A->H - footer_h - y - sh - gh - 2 * m;
    panel(A, px, y, pw, sh, NULL, C_HUD);
    panel(A, px, y + sh + m, pw, gh, NULL, C_HUD);
    panel(A, px, y + sh + gh + 2 * m, pw, th, NULL, C_HUD);
    batch_flush(A->ren, &A->blend, SDL_BLENDMODE_BLEND);
    batch_flush(A->ren, &A->add, SDL_BLENDMODE_ADD);
    panel_title(A, px, y, "THROUGHPUT", C_HUD);
    panel_title(A, px, y + sh + m, "BANDWIDTH HISTORY", C_HUD);
    char tt2[64];
    snprintf(tt2, sizeof tt2, "REMOTE ENDPOINTS  [%d]", A->nrows);
    panel_title(A, px, y + sh + gh + 2 * m, tt2, C_HUD);
    draw_stats(A, px, y, pw, sh);
    draw_graph(A, px, y + sh + m, pw, gh);
    draw_table(A, px, y + sh + gh + 2 * m, pw, th, now);

    draw_selected_card(A, now);

    /* home label */
    if (A->home_valid) {
        char hl[160];
        snprintf(hl, sizeof hl, "HOME  %s", A->home_label);
        text(A->ren, &A->fs, A->globe_rect.x + 16 * s, A->globe_rect.y + A->globe_rect.h - A->fs.line_h - 6 * s,
             hl, C_AMBER, 0.85f, 0.4f);
    }
    char vs[96];
    snprintf(vs, sizeof vs, "LON %+07.2f  LAT %+06.2f  ZOOM %.2fx", remainderf(A->lam0, 2 * (float)M_PI) * 180 / M_PI,
             A->phi0 * 180 / M_PI, A->zoom);
    text_r(A->ren, &A->fs, A->globe_rect.x + A->globe_rect.w - 8 * s,
           A->globe_rect.y + A->globe_rect.h - A->fs.line_h - 6 * s, vs, C_DIM, 0.8f, 0);

    /* footer */
    float fy = A->H - footer_h + 4 * s;
    text(A->ren, &A->fs, m + 4 * s, fy,
         "DRAG rotate  WHEEL zoom/scroll  CLICK select  SPACE spin  A arcs  L lan  F fullscreen  R reset  Q quit",
         C_DIM, 0.6f, 0);
    text_r(A->ren, &A->fs, A->W - m - 4 * s, fy, "IP Geolocation by DB-IP.com (CC BY 4.0)  |  Map: Natural Earth",
           C_DIM, 0.6f, 0);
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
    A.win = SDL_CreateWindow("NETGLOBE // live traffic", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, ww, wh,
                             SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI |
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
    SDL_GetRendererOutputSize(A.ren, &A.W, &A.H);
    A.s = clampf(A.H / 1000.0f, 0.8f, 3.0f);

    char fontpath[PATH_MAX];
    if (!font_find("JetBrains Mono:style=Medium", fontpath, sizeof fontpath) &&
        !font_find("monospace", fontpath, sizeof fontpath)) {
        fprintf(stderr, "error: no monospace font found via fontconfig\n");
        return 1;
    }
    char boldpath[PATH_MAX];
    if (!font_find("JetBrains Mono:style=ExtraBold", boldpath, sizeof boldpath))
        snprintf(boldpath, sizeof boldpath, "%s", fontpath);
    if (!font_load(&A.fs, A.ren, fontpath, (int)(14 * A.s + 0.5f)) ||
        !font_load(&A.fb, A.ren, boldpath, (int)(34 * A.s + 0.5f)) ||
        !font_load(&A.ft, A.ren, boldpath, (int)(24 * A.s + 0.5f))) {
        fprintf(stderr, "error: cannot load font %s\n", fontpath);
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
    if (A.home_valid) {
        A.lam0 = (float)(A.home_lon * M_PI / 180);
        A.phi0 = clampf((float)(A.home_lat * M_PI / 180) * 0.6f, -1.0f, 1.0f);
    } else {
        A.phi0 = 0.35f;
    }
    g_proc_mode = A.net.mode == MODE_PROC;
    A.t0 = now_sec();
    A.last_tick = A.t0;
    double last_frame = A.t0;

    int running = 1;
    while (running) {
        SDL_Event e;
        int winw, winh;
        SDL_GetWindowSize(A.win, &winw, &winh);
        float sx = (float)A.W / winw, sy = (float)A.H / winh;
        while (SDL_PollEvent(&e)) {
            switch (e.type) {
            case SDL_QUIT: running = 0; break;
            case SDL_WINDOWEVENT:
                if (e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) SDL_GetRendererOutputSize(A.ren, &A.W, &A.H);
                break;
            case SDL_KEYDOWN:
                switch (e.key.keysym.sym) {
                case SDLK_ESCAPE:
                    if (A.sel_valid) { A.sel_valid = 0; A.focus = 0; }
                    else running = 0;
                    break;
                case SDLK_q: running = 0; break;
                case SDLK_SPACE: A.autorot = !A.autorot; A.last_interact = 0; break;
                case SDLK_a: A.show_arcs = !A.show_arcs; break;
                case SDLK_l: A.show_lan = !A.show_lan; rebuild_rows(&A); break;
                case SDLK_r:
                    A.zoom = 1; A.vlam = A.vphi = 0; A.focus = 0;
                    if (A.home_valid) { A.lam0 = (float)(A.home_lon * M_PI / 180); A.phi0 = (float)(A.home_lat * M_PI / 180) * 0.6f; }
                    break;
                case SDLK_f:
                case SDLK_F11: {
                    Uint32 fl = SDL_GetWindowFlags(A.win);
                    SDL_SetWindowFullscreen(A.win, (fl & SDL_WINDOW_FULLSCREEN_DESKTOP) ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
                    break;
                }
                case SDLK_PLUS: case SDLK_EQUALS: case SDLK_KP_PLUS: A.zoom = clampf(A.zoom * 1.1f, 0.5f, 4); break;
                case SDLK_MINUS: case SDLK_KP_MINUS: A.zoom = clampf(A.zoom / 1.1f, 0.5f, 4); break;
                case SDLK_DOWN: A.scroll++; break;
                case SDLK_UP: A.scroll--; break;
                case SDLK_PAGEDOWN: A.scroll += A.rows_visible; break;
                case SDLK_PAGEUP: A.scroll -= A.rows_visible; break;
                }
                break;
            case SDL_MOUSEBUTTONDOWN: {
                float mx = e.button.x * sx, my = e.button.y * sy;
                if (e.button.button == SDL_BUTTON_RIGHT) { A.sel_valid = 0; A.focus = 0; break; }
                if (e.button.button != SDL_BUTTON_LEFT) break;
                SDL_FPoint pt = { mx, my };
                if (SDL_PointInFRect(&pt, &A.table_rect)) {
                    int r = (int)((my - A.row_y0) / A.row_h);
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
                        float best = 22 * A.s;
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
                    int r = (int)((my - A.row_y0) / A.row_h);
                    if (r < A.rows_visible && r + A.scroll < A.nrows) A.hover_row = r + A.scroll;
                }
                break;
            }
            case SDL_MOUSEWHEEL: {
                int mxi, myi;
                SDL_GetMouseState(&mxi, &myi);
                SDL_FPoint pt = { mxi * sx, myi * sy };
                if (SDL_PointInFRect(&pt, &A.table_rect)) A.scroll -= e.wheel.y * 3;
                else A.zoom = clampf(A.zoom * powf(1.12f, (float)e.wheel.y), 0.5f, 4);
                break;
            }
            }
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
    font_free(&A.ft);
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
