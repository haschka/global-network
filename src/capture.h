/* Packet capture (raw AF_PACKET) with /proc fallback, per-remote-host accounting */
#ifndef CAPTURE_H
#define CAPTURE_H

#include <pthread.h>
#include <stdint.h>
#include "mmdb.h"

#define MAX_HOSTS 16384
#define HASH_SIZE 65536

enum { GEO_PENDING = 0, GEO_OK = 1, GEO_LAN = 2, GEO_UNKNOWN = 3 };
enum { MODE_NONE = 0, MODE_CAPTURE = 1, MODE_PROC = 2 };

typedef struct {
    uint8_t addr[16];      /* IPv4 stored as ::ffff:a.b.c.d */
    uint8_t v4;
    uint8_t proto;         /* 6 tcp, 17 udp, 1/58 icmp ... */
    uint16_t port;         /* remote port of last packet */
    uint16_t lport;        /* local port of last packet */
    uint64_t rx, tx, rxp, txp;
    double first_seen, last_seen;
    /* fields maintained by the UI thread (under lock) */
    uint64_t prev_rx, prev_tx;
    double rate_rx, rate_tx;
    double peak;
    int geo_state;
    geo_t geo;
    int dns_state;         /* 0 pending, 1 in progress, 2 done */
    char name[96];
    char astr[48];
} host_t;

typedef struct {
    pthread_mutex_t lock;
    host_t *hosts;
    int nhosts;
    int *index;
    uint64_t rx, tx, rxp, txp;
    int mode;
    int nifaces;
    char status[160];
    char iface[32];
    volatile int running;
    int dns;
    pthread_t cap_thread, dns_thread;
    int has_dns_thread;
} net_t;

double now_sec(void);
int net_start(net_t *n, const char *iface, int dns, int force_proc);
void net_stop(net_t *n);
/* the following require n->lock to be held */
host_t *net_find(net_t *n, const uint8_t addr[16]);
host_t *net_find_or_add(net_t *n, const uint8_t addr[16], int v4, double now);
void net_prune(net_t *n, double now, double max_idle);
int addr_is_local_scope(const uint8_t addr[16], int v4);

#endif
