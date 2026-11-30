#include "mmdb.h"

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

enum {
    T_EXT = 0, T_PTR = 1, T_STR = 2, T_DBL = 3, T_BYTES = 4, T_U16 = 5,
    T_U32 = 6, T_MAP = 7, T_I32 = 8, T_U64 = 9, T_U128 = 10, T_ARR = 11,
    T_CONT = 12, T_END = 13, T_BOOL = 14, T_FLT = 15
};

typedef struct {
    int type;
    uint32_t size;
    size_t off;       /* payload / first child offset (relative to base) */
    uint64_t u;
    double d;
} dval;

typedef struct {
    const uint8_t *base;
    size_t len;
} section;

static uint64_t be(const uint8_t *p, int n) {
    uint64_t v = 0;
    for (int i = 0; i < n; i++) v = (v << 8) | p[i];
    return v;
}

/* reads control byte(s): type, size, payload start. Returns 0 on error */
static int ctrl(const section *s, size_t off, int *type, uint32_t *size, size_t *payload) {
    if (off >= s->len) return 0;
    uint8_t c = s->base[off++];
    int t = c >> 5;
    if (t == T_PTR) {
        *type = T_PTR;
        *size = (c >> 3) & 3;
        *payload = off;
        return 1;
    }
    if (t == T_EXT) {
        if (off >= s->len) return 0;
        t = 7 + s->base[off++];
    }
    uint32_t sz = c & 0x1f;
    if (sz >= 29) {
        int n = sz - 28;
        if (off + n > s->len) return 0;
        uint32_t e = (uint32_t)be(s->base + off, n);
        off += n;
        if (sz == 29) sz = 29 + e;
        else if (sz == 30) sz = 285 + e;
        else sz = 65821 + e;
    }
    *type = t;
    *size = sz;
    *payload = off;
    return 1;
}

static size_t ptr_target(const section *s, size_t off, uint32_t ss) {
    uint8_t c = s->base[off - 1];
    uint32_t v = c & 7;
    const uint8_t *p = s->base + off;
    switch (ss) {
    case 0: return ((size_t)v << 8) | p[0];
    case 1: return (((size_t)v << 16) | (p[0] << 8) | p[1]) + 2048;
    case 2: return (((size_t)v << 24) | (p[0] << 16) | (p[1] << 8) | p[2]) + 526336;
    default: return (size_t)be(p, 4);
    }
}

/* offset just after the value at off (pointers are not followed) */
static size_t value_end(const section *s, size_t off) {
    int t; uint32_t sz; size_t p;
    if (!ctrl(s, off, &t, &sz, &p)) return s->len;
    switch (t) {
    case T_PTR: return p + sz + 1;
    case T_MAP:
        for (uint32_t i = 0; i < sz * 2; i++) p = value_end(s, p);
        return p;
    case T_ARR:
        for (uint32_t i = 0; i < sz; i++) p = value_end(s, p);
        return p;
    case T_BOOL: return p;
    default: return p + sz;
    }
}

static int decode(const section *s, size_t off, dval *v, int depth) {
    int t; uint32_t sz; size_t p;
    if (depth > 4 || !ctrl(s, off, &t, &sz, &p)) return 0;
    if (t == T_PTR) {
        if (p + sz + 1 > s->len) return 0;
        return decode(s, ptr_target(s, p, sz), v, depth + 1);
    }
    v->type = t; v->size = sz; v->off = p; v->u = 0; v->d = 0;
    switch (t) {
    case T_DBL:
        if (p + 8 > s->len) return 0;
        { uint64_t b = be(s->base + p, 8); memcpy(&v->d, &b, 8); }
        break;
    case T_FLT:
        if (p + 4 > s->len) return 0;
        { uint32_t b = (uint32_t)be(s->base + p, 4); float f; memcpy(&f, &b, 4); v->d = f; }
        break;
    case T_U16: case T_U32: case T_I32: case T_U64:
        if (sz > 8 || p + sz > s->len) return 0;
        v->u = be(s->base + p, sz);
        v->d = (double)v->u;
        break;
    case T_BOOL: v->u = sz; break;
    case T_STR: case T_BYTES:
        if (p + sz > s->len) return 0;
        break;
    default: break;
    }
    return 1;
}

static int get_path(const section *s, size_t off, const char **path, dval *out) {
    dval v;
    if (!decode(s, off, &v, 0)) return 0;
    if (!*path) { *out = v; return 1; }
    if (v.type != T_MAP) return 0;
    size_t p = v.off;
    size_t klen = strlen(path[0]);
    for (uint32_t i = 0; i < v.size; i++) {
        dval k;
        if (!decode(s, p, &k, 0)) return 0;
        p = value_end(s, p);
        if (k.type == T_STR && k.size == klen && memcmp(s->base + k.off, path[0], klen) == 0)
            return get_path(s, p, path + 1, out);
        p = value_end(s, p);
        if (p >= s->len) return 0;
    }
    return 0;
}

static void get_str(const section *s, size_t off, const char **path, char *dst, size_t n) {
    dval v;
    dst[0] = 0;
    if (get_path(s, off, path, &v) && v.type == T_STR) {
        size_t l = v.size < n - 1 ? v.size : n - 1;
        memcpy(dst, s->base + v.off, l);
        dst[l] = 0;
    }
}

static int get_num(const section *s, size_t off, const char **path, double *d) {
    dval v;
    if (!get_path(s, off, path, &v)) return 0;
    if (v.type == T_DBL || v.type == T_FLT || v.type == T_U16 || v.type == T_U32 ||
        v.type == T_U64 || v.type == T_I32) { *d = v.d; return 1; }
    return 0;
}

static uint32_t read_rec(const mmdb_t *db, uint32_t node, int side) {
    const uint8_t *p;
    switch (db->record_size) {
    case 24:
        p = db->map + (size_t)node * 6 + side * 3;
        return (uint32_t)be(p, 3);
    case 28:
        p = db->map + (size_t)node * 7;
        if (side == 0) return ((uint32_t)(p[3] & 0xF0) << 20) | (uint32_t)be(p, 3);
        return ((uint32_t)(p[3] & 0x0F) << 24) | (uint32_t)be(p + 4, 3);
    default:
        p = db->map + (size_t)node * 8 + side * 4;
        return (uint32_t)be(p, 4);
    }
}

int mmdb_open(mmdb_t *db, const char *path) {
    memset(db, 0, sizeof *db);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    struct stat st;
    if (fstat(fd, &st) < 0 || st.st_size < 1024) { close(fd); return 0; }
    db->size = st.st_size;
    db->map = mmap(NULL, db->size, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (db->map == MAP_FAILED) { db->map = NULL; return 0; }

    static const uint8_t marker[] = "\xAB\xCD\xEFMaxMind.com";
    const size_t mlen = 14;
    size_t start = db->size > 131072 ? db->size - 131072 : 0;
    const uint8_t *meta = NULL;
    for (size_t i = db->size - mlen; i >= start && i > 0; i--) {
        if (memcmp(db->map + i, marker, mlen) == 0) { meta = db->map + i + mlen; break; }
    }
    if (!meta) { mmdb_close(db); return 0; }
    section ms = { meta, (size_t)(db->map + db->size - meta) };
    double nc = 0, rs = 0, iv = 0;
    const char *p_nc[] = { "node_count", NULL };
    const char *p_rs[] = { "record_size", NULL };
    const char *p_iv[] = { "ip_version", NULL };
    const char *p_dt[] = { "database_type", NULL };
    if (!get_num(&ms, 0, p_nc, &nc) || !get_num(&ms, 0, p_rs, &rs) || !get_num(&ms, 0, p_iv, &iv)) {
        mmdb_close(db); return 0;
    }
    get_str(&ms, 0, p_dt, db->db_type, sizeof db->db_type);
    db->node_count = (uint32_t)nc;
    db->record_size = (int)rs;
    db->ip_version = (int)iv;
    if (db->record_size != 24 && db->record_size != 28 && db->record_size != 32) { mmdb_close(db); return 0; }
    size_t tree = (size_t)db->record_size * 2 / 8 * db->node_count;
    if (tree + 16 >= db->size) { mmdb_close(db); return 0; }
    db->data = db->map + tree + 16;
    db->data_size = (size_t)(meta - mlen - db->data);

    uint32_t node = 0;
    if (db->ip_version == 6)
        for (int i = 0; i < 96 && node < db->node_count; i++) node = read_rec(db, node, 0);
    db->ipv4_start = node;
    return 1;
}

void mmdb_close(mmdb_t *db) {
    if (db->map) munmap(db->map, db->size);
    db->map = NULL;
}

int mmdb_lookup(const mmdb_t *db, const uint8_t addr[16], int is_v4, geo_t *out) {
    memset(out, 0, sizeof *out);
    if (!db->map) return 0;
    const uint8_t *bytes = addr;
    int bits = 128;
    uint32_t node = 0;
    if (is_v4) {
        bytes = addr + 12;
        bits = 32;
        node = db->ip_version == 6 ? db->ipv4_start : 0;
    } else if (db->ip_version == 4) {
        return 0;
    }
    for (int i = 0; i < bits && node < db->node_count; i++) {
        int bit = (bytes[i >> 3] >> (7 - (i & 7))) & 1;
        node = read_rec(db, node, bit);
    }
    if (node <= db->node_count) return 0;
    size_t off = (size_t)(node - db->node_count) - 16;
    if (off >= db->data_size) return 0;
    section s = { db->data, db->data_size };

    const char *p_lat[] = { "location", "latitude", NULL };
    const char *p_lon[] = { "location", "longitude", NULL };
    const char *p_cc[] = { "country", "iso_code", NULL };
    const char *p_cn[] = { "country", "names", "en", NULL };
    const char *p_ci[] = { "city", "names", "en", NULL };
    if (!get_num(&s, off, p_lat, &out->lat) || !get_num(&s, off, p_lon, &out->lon)) return 0;
    get_str(&s, off, p_cc, out->cc, sizeof out->cc);
    get_str(&s, off, p_cn, out->country, sizeof out->country);
    get_str(&s, off, p_ci, out->city, sizeof out->city);
    out->found = 1;
    return 1;
}
