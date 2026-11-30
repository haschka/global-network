#include "geo.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void latlon_to_vec(double lat, double lon, float v[3]) {
    double la = lat * M_PI / 180.0, lo = lon * M_PI / 180.0;
    v[0] = (float)(cos(la) * sin(lo));
    v[1] = (float)sin(la);
    v[2] = (float)(cos(la) * cos(lo));
}

static int cap_pts, cap_lines;

static void add_point(outline_t *o, double lon, double lat) {
    if (o->npts >= cap_pts) {
        cap_pts = cap_pts ? cap_pts * 2 : 8192;
        o->pts = realloc(o->pts, sizeof(float) * 3 * cap_pts);
    }
    latlon_to_vec(lat, lon, o->pts + 3 * o->npts);
    o->npts++;
}

static void end_line(outline_t *o, int *line_begin) {
    if (o->npts - *line_begin >= 2) {
        if (o->nlines + 2 >= cap_lines) {
            cap_lines = cap_lines ? cap_lines * 2 : 1024;
            o->start = realloc(o->start, sizeof(int) * cap_lines);
        }
        o->start[o->nlines++] = *line_begin;
        o->start[o->nlines] = o->npts;
    } else {
        o->npts = *line_begin;
    }
    *line_begin = o->npts;
}

int outline_load(outline_t *o, const char *path) {
    memset(o, 0, sizeof *o);
    cap_pts = cap_lines = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = malloc(n + 1);
    if (fread(buf, 1, n, f) != (size_t)n) { fclose(f); free(buf); return 0; }
    buf[n] = 0;
    fclose(f);

    const char *key = "\"coordinates\"";
    char *p = buf;
    int line_begin = 0;
    while ((p = strstr(p, key))) {
        p += strlen(key);
        while (*p && *p != '[') p++;
        int depth = 0;
        do {
            if (*p == '[') {
                char *q = p + 1;
                while (isspace((unsigned char)*q)) q++;
                if (*q == '-' || isdigit((unsigned char)*q)) {
                    char *e;
                    double lon = strtod(q, &e);
                    while (*e && *e != ',' && *e != ']') e++;
                    double lat = 0;
                    if (*e == ',') lat = strtod(e + 1, &e);
                    add_point(o, lon, lat);
                    while (*e && *e != ']') e++;
                    p = e; /* points at the closing bracket of the point */
                } else {
                    depth++;
                }
            } else if (*p == ']') {
                depth--;
                end_line(o, &line_begin);
            }
            if (*p) p++;
        } while (*p && depth > 0);
    }
    free(buf);
    if (!o->start) {
        o->start = malloc(sizeof(int));
        o->start[0] = 0;
    }
    return o->nlines > 0;
}

void outline_free(outline_t *o) {
    free(o->pts);
    free(o->start);
    memset(o, 0, sizeof *o);
}
