#define _GNU_SOURCE
#include "capture.h"

#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static uint32_t hash16(const uint8_t *a) {
    uint32_t h = 2166136261u;
    for (int i = 0; i < 16; i++) { h ^= a[i]; h *= 16777619u; }
    return h;
}

host_t *net_find(net_t *n, const uint8_t addr[16]) {
    uint32_t h = hash16(addr) & (HASH_SIZE - 1);
    for (;;) {
        int i = n->index[h];
        if (i < 0) return NULL;
        if (memcmp(n->hosts[i].addr, addr, 16) == 0) return &n->hosts[i];
        h = (h + 1) & (HASH_SIZE - 1);
    }
}

static void rebuild_index(net_t *n) {
    for (int i = 0; i < HASH_SIZE; i++) n->index[i] = -1;
    for (int i = 0; i < n->nhosts; i++) {
        uint32_t h = hash16(n->hosts[i].addr) & (HASH_SIZE - 1);
        while (n->index[h] >= 0) h = (h + 1) & (HASH_SIZE - 1);
        n->index[h] = i;
    }
}

host_t *net_find_or_add(net_t *n, const uint8_t addr[16], int v4, double now) {
    uint32_t h = hash16(addr) & (HASH_SIZE - 1);
    for (;;) {
        int i = n->index[h];
        if (i < 0) break;
        if (memcmp(n->hosts[i].addr, addr, 16) == 0) return &n->hosts[i];
        h = (h + 1) & (HASH_SIZE - 1);
    }
    if (n->nhosts >= MAX_HOSTS) {
        net_prune(n, now, 30.0);
        if (n->nhosts >= MAX_HOSTS) return NULL;
        return net_find_or_add(n, addr, v4, now);
    }
    host_t *ho = &n->hosts[n->nhosts];
    memset(ho, 0, sizeof *ho);
    memcpy(ho->addr, addr, 16);
    ho->v4 = v4;
    ho->first_seen = ho->last_seen = now;
    if (v4) inet_ntop(AF_INET, addr + 12, ho->astr, sizeof ho->astr);
    else inet_ntop(AF_INET6, addr, ho->astr, sizeof ho->astr);
    n->index[h] = n->nhosts++;
    return ho;
}

void net_prune(net_t *n, double now, double max_idle) {
    int j = 0;
    for (int i = 0; i < n->nhosts; i++) {
        if (now - n->hosts[i].last_seen <= max_idle) {
            if (i != j) n->hosts[j] = n->hosts[i];
            j++;
        }
    }
    if (j != n->nhosts) {
        n->nhosts = j;
        rebuild_index(n);
    }
}

int addr_is_local_scope(const uint8_t a[16], int v4) {
    if (v4) {
        const uint8_t *b = a + 12;
        if (b[0] == 10 || b[0] == 127 || b[0] == 0) return 1;
        if (b[0] == 172 && (b[1] & 0xF0) == 16) return 1;
        if (b[0] == 192 && b[1] == 168) return 1;
        if (b[0] == 169 && b[1] == 254) return 1;
        if (b[0] == 100 && (b[1] & 0xC0) == 64) return 1;
        if (b[0] >= 224) return 1; /* multicast, reserved, broadcast */
        return 0;
    }
    static const uint8_t zero[16] = { 0 };
    if (memcmp(a, zero, 15) == 0 && (a[15] == 0 || a[15] == 1)) return 1;
    if (a[0] == 0xfe && (a[1] & 0xC0) == 0x80) return 1; /* link local */
    if ((a[0] & 0xFE) == 0xfc) return 1;                  /* ULA */
    if (a[0] == 0xff) return 1;                           /* multicast */
    return 0;
}

static void set_v4(uint8_t out[16], const uint8_t *v4) {
    memset(out, 0, 10);
    out[10] = out[11] = 0xff;
    memcpy(out + 12, v4, 4);
}

/* ------------------------------------------------------------------ */
/* raw capture                                                          */

typedef struct {
    net_t *n;
    int fd;
    int include_lo;
} cap_ctx;

static void account(net_t *n, int outgoing, const uint8_t addr[16], int v4,
                    int proto, uint16_t rport, uint16_t lport, uint32_t bytes) {
    double now = now_sec();
    pthread_mutex_lock(&n->lock);
    if (outgoing) { n->tx += bytes; n->txp++; }
    else { n->rx += bytes; n->rxp++; }
    host_t *h = net_find_or_add(n, addr, v4, now);
    if (h) {
        if (outgoing) { h->tx += bytes; h->txp++; }
        else { h->rx += bytes; h->rxp++; }
        h->last_seen = now;
        if (proto) {
            h->proto = proto;
            h->port = rport;
            h->lport = lport;
        }
    }
    pthread_mutex_unlock(&n->lock);
}

static void *capture_thread(void *arg) {
    cap_ctx *c = arg;
    net_t *n = c->n;
    uint8_t buf[256];
    while (n->running) {
        struct sockaddr_ll sll;
        socklen_t sl = sizeof sll;
        ssize_t r = recvfrom(c->fd, buf, sizeof buf, MSG_TRUNC, (struct sockaddr *)&sll, &sl);
        if (r < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
            snprintf(n->status, sizeof n->status, "capture error: %s", strerror(errno));
            break;
        }
        if (sll.sll_hatype == ARPHRD_LOOPBACK && !c->include_lo) continue;
        if (sll.sll_pkttype == PACKET_OTHERHOST) continue;
        int outgoing = sll.sll_pkttype == PACKET_OUTGOING;
        size_t cap = (size_t)r < sizeof buf ? (size_t)r : sizeof buf;
        size_t off = 0;
        unsigned eth;
        if (sll.sll_hatype == ARPHRD_ETHER || sll.sll_hatype == ARPHRD_LOOPBACK) {
            if (cap < 14) continue;
            eth = (buf[12] << 8) | buf[13];
            off = 14;
            while ((eth == 0x8100 || eth == 0x88a8) && off + 4 <= cap) {
                eth = (buf[off + 2] << 8) | buf[off + 3];
                off += 4;
            }
        } else {
            eth = ntohs(sll.sll_protocol);
        }
        uint8_t addr[16];
        int v4 = 0, proto = 0;
        uint16_t sport = 0, dport = 0;
        size_t l4 = 0;
        if (eth == ETH_P_IP) {
            if (off + 20 > cap) continue;
            const uint8_t *ip = buf + off;
            if ((ip[0] >> 4) != 4) continue;
            int ihl = (ip[0] & 15) * 4;
            proto = ip[9];
            int frag = ((ip[6] & 0x1f) << 8) | ip[7];
            set_v4(addr, outgoing ? ip + 16 : ip + 12);
            v4 = 1;
            if (frag == 0) l4 = off + ihl;
        } else if (eth == ETH_P_IPV6) {
            if (off + 40 > cap) continue;
            const uint8_t *ip = buf + off;
            if ((ip[0] >> 4) != 6) continue;
            proto = ip[6];
            memcpy(addr, outgoing ? ip + 24 : ip + 8, 16);
            l4 = off + 40;
            /* IPv4-mapped would not appear on the wire; keep as v6 */
        } else {
            continue;
        }
        if (l4 && (proto == 6 || proto == 17) && l4 + 4 <= cap) {
            sport = (buf[l4] << 8) | buf[l4 + 1];
            dport = (buf[l4 + 2] << 8) | buf[l4 + 3];
        }
        account(n, outgoing, addr, v4, proto, outgoing ? dport : sport, outgoing ? sport : dport, (uint32_t)r);
    }
    close(c->fd);
    free(c);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* /proc fallback (no root): interface totals + connection endpoints    */

static void proc_dev(net_t *n) {
    FILE *f = fopen("/proc/net/dev", "r");
    if (!f) return;
    char line[512];
    uint64_t rx = 0, tx = 0, rxp = 0, txp = 0;
    int cnt = 0;
    while (fgets(line, sizeof line, f)) {
        char *colon = strchr(line, ':');
        if (!colon) continue;
        *colon = 0;
        char *name = line;
        while (*name == ' ') name++;
        if (strcmp(name, "lo") == 0) continue;
        if (n->iface[0] && strcmp(name, n->iface) != 0) continue;
        unsigned long long v[16];
        if (sscanf(colon + 1, "%llu %llu %llu %llu %llu %llu %llu %llu %llu %llu",
                   &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8], &v[9]) == 10) {
            rx += v[0]; rxp += v[1]; tx += v[8]; txp += v[9];
            if (v[0] || v[8]) cnt++;
        }
    }
    fclose(f);
    pthread_mutex_lock(&n->lock);
    n->rx = rx; n->tx = tx; n->rxp = rxp; n->txp = txp;
    n->nifaces = cnt;
    pthread_mutex_unlock(&n->lock);
}

static void proc_conns(net_t *n, const char *path, int v6, int proto) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[512];
    if (!fgets(line, sizeof line, f)) { fclose(f); return; }
    double now = now_sec();
    while (fgets(line, sizeof line, f)) {
        char la[64], ra[64];
        unsigned lp, rp, st;
        if (sscanf(line, " %*d: %63[0-9A-Fa-f]:%x %63[0-9A-Fa-f]:%x %x", la, &lp, ra, &rp, &st) != 5) continue;
        if (proto == 6 && st == 0x0A) continue; /* LISTEN */
        uint8_t addr[16];
        int v4 = 0;
        if (!v6) {
            uint32_t w = (uint32_t)strtoul(ra, NULL, 16);
            uint8_t b[4];
            memcpy(b, &w, 4);
            set_v4(addr, b);
            v4 = 1;
        } else {
            if (strlen(ra) != 32) continue;
            for (int i = 0; i < 4; i++) {
                char tmp[9];
                memcpy(tmp, ra + i * 8, 8);
                tmp[8] = 0;
                uint32_t w = (uint32_t)strtoul(tmp, NULL, 16);
                memcpy(addr + i * 4, &w, 4);
            }
            static const uint8_t mapped[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff };
            if (memcmp(addr, mapped, 12) == 0) v4 = 1;
        }
        static const uint8_t zero[16] = { 0 };
        if (rp == 0 && (memcmp(addr, zero, 16) == 0 || memcmp(addr + 12, zero, 4) == 0)) continue;
        if (v4 && addr[12] == 127) continue;
        if (!v4 && memcmp(addr, zero, 15) == 0 && addr[15] == 1) continue;
        pthread_mutex_lock(&n->lock);
        host_t *h = net_find_or_add(n, addr, v4, now);
        if (h) {
            h->last_seen = now;
            h->proto = proto;
            h->port = rp;
            h->lport = lp;
        }
        pthread_mutex_unlock(&n->lock);
    }
    fclose(f);
}

static void *proc_thread(void *arg) {
    net_t *n = arg;
    while (n->running) {
        proc_dev(n);
        proc_conns(n, "/proc/net/tcp", 0, 6);
        proc_conns(n, "/proc/net/tcp6", 1, 6);
        proc_conns(n, "/proc/net/udp", 0, 17);
        proc_conns(n, "/proc/net/udp6", 1, 17);
        for (int i = 0; i < 10 && n->running; i++) usleep(100000);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* reverse DNS                                                          */

static void *dns_thread(void *arg) {
    net_t *n = arg;
    while (n->running) {
        uint8_t addr[16];
        int v4 = 0, found = 0;
        pthread_mutex_lock(&n->lock);
        /* prefer the most recently active host without a name */
        double best = -1;
        host_t *bh = NULL;
        for (int i = 0; i < n->nhosts; i++) {
            host_t *h = &n->hosts[i];
            if (h->dns_state == 0 && h->last_seen > best) { best = h->last_seen; bh = h; }
        }
        if (bh) {
            bh->dns_state = 1;
            memcpy(addr, bh->addr, 16);
            v4 = bh->v4;
            found = 1;
        }
        pthread_mutex_unlock(&n->lock);
        if (!found) { usleep(200000); continue; }

        char name[NI_MAXHOST] = "";
        int rc;
        if (v4) {
            struct sockaddr_in sa = { .sin_family = AF_INET };
            memcpy(&sa.sin_addr, addr + 12, 4);
            rc = getnameinfo((struct sockaddr *)&sa, sizeof sa, name, sizeof name, NULL, 0, NI_NAMEREQD);
        } else {
            struct sockaddr_in6 sa = { .sin6_family = AF_INET6 };
            memcpy(&sa.sin6_addr, addr, 16);
            rc = getnameinfo((struct sockaddr *)&sa, sizeof sa, name, sizeof name, NULL, 0, NI_NAMEREQD);
        }
        pthread_mutex_lock(&n->lock);
        host_t *h = net_find(n, addr);
        if (h) {
            h->dns_state = 2;
            if (rc == 0) snprintf(h->name, sizeof h->name, "%s", name);
        }
        pthread_mutex_unlock(&n->lock);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */

static int count_ifaces(const char *only) {
    struct ifaddrs *ifa, *p;
    int c = 0;
    if (getifaddrs(&ifa) < 0) return 0;
    for (p = ifa; p; p = p->ifa_next) {
        if (!p->ifa_addr || p->ifa_addr->sa_family != AF_PACKET) continue;
        if ((p->ifa_flags & IFF_LOOPBACK) || !(p->ifa_flags & IFF_UP)) continue;
        if (only && *only && strcmp(only, p->ifa_name)) continue;
        c++;
    }
    freeifaddrs(ifa);
    return c;
}

int net_start(net_t *n, const char *iface, int dns, int force_proc) {
    memset(n, 0, sizeof *n);
    pthread_mutex_init(&n->lock, NULL);
    n->hosts = calloc(MAX_HOSTS, sizeof(host_t));
    n->index = malloc(sizeof(int) * HASH_SIZE);
    if (!n->hosts || !n->index) return 0;
    for (int i = 0; i < HASH_SIZE; i++) n->index[i] = -1;
    if (iface) snprintf(n->iface, sizeof n->iface, "%s", iface);
    n->running = 1;
    n->dns = dns;

    int fd = force_proc ? -1 : socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
    if (fd >= 0) {
        int sz = 8 << 20;
        if (setsockopt(fd, SOL_SOCKET, SO_RCVBUFFORCE, &sz, sizeof sz) < 0)
            setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof sz);
        struct timeval tv = { 0, 200000 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        if (n->iface[0]) {
            struct sockaddr_ll sll = { .sll_family = AF_PACKET, .sll_protocol = htons(ETH_P_ALL) };
            sll.sll_ifindex = if_nametoindex(n->iface);
            if (!sll.sll_ifindex || bind(fd, (struct sockaddr *)&sll, sizeof sll) < 0) {
                snprintf(n->status, sizeof n->status, "cannot bind to interface %s", n->iface);
                close(fd);
                return 0;
            }
        }
        cap_ctx *c = malloc(sizeof *c);
        c->n = n;
        c->fd = fd;
        c->include_lo = getenv("NETGLOBE_CAPTURE_LO") != NULL;
        n->mode = MODE_CAPTURE;
        n->nifaces = count_ifaces(n->iface);
        snprintf(n->status, sizeof n->status, "RAW CAPTURE");
        pthread_create(&n->cap_thread, NULL, capture_thread, c);
    } else {
        n->mode = MODE_PROC;
        snprintf(n->status, sizeof n->status, "PROC MODE (%s) - per-host bytes need root / CAP_NET_RAW",
                 force_proc ? "forced" : strerror(errno));
        pthread_create(&n->cap_thread, NULL, proc_thread, n);
    }
    if (dns) {
        pthread_create(&n->dns_thread, NULL, dns_thread, n);
        n->has_dns_thread = 1;
    }
    return 1;
}

void net_stop(net_t *n) {
    n->running = 0;
    pthread_join(n->cap_thread, NULL);
    /* the DNS thread may sit in a blocking getnameinfo(); don't wait for it */
    if (n->has_dns_thread) pthread_detach(n->dns_thread);
}
