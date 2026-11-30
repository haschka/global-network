/* Minimal MaxMind DB (.mmdb) reader - enough to geolocate addresses
 * from DB-IP / GeoLite2 "City" style databases. */
#ifndef MMDB_H
#define MMDB_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t *map;
    size_t size;
    const uint8_t *data;   /* start of data section */
    size_t data_size;
    uint32_t node_count;
    int record_size;
    int ip_version;
    uint32_t ipv4_start;
    char db_type[64];
} mmdb_t;

typedef struct {
    int found;
    double lat, lon;
    char cc[4];
    char country[64];
    char city[96];
} geo_t;

int mmdb_open(mmdb_t *db, const char *path);
void mmdb_close(mmdb_t *db);
/* addr: 16 bytes; for IPv4 pass is_v4=1 and the address in addr[12..15] */
int mmdb_lookup(const mmdb_t *db, const uint8_t addr[16], int is_v4, geo_t *out);

#endif
