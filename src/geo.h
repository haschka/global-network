/* Loads continent outlines (GeoJSON Polygon / LineString / Multi*) */
#ifndef GEO_H
#define GEO_H

typedef struct {
    float *pts;    /* xyz unit vectors, 3 floats per point */
    int npts;
    int *start;    /* polyline i spans [start[i], start[i+1]) */
    int nlines;
} outline_t;

int outline_load(outline_t *o, const char *path);
void outline_free(outline_t *o);
/* lat/lon in degrees -> unit vector in globe world space */
void latlon_to_vec(double lat, double lon, float v[3]);

#endif
