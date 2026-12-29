// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/dhcpd.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "core/config.h"
#include "net/prefix.h"

// The message (RFC 2131 §2) and its options (RFC 2132).
#define M_OP        0u
#define M_HTYPE     1u
#define M_HLEN      2u
#define M_XID       4u
#define M_FLAGS     10u
#define M_CIADDR    12u
#define M_YIADDR    16u
#define M_GIADDR    24u
#define M_CHADDR    28u
#define M_COOKIE    236u
#define M_OPTIONS   240u
static const uint8_t cookie[4] = {99, 130, 83, 99};

enum {
    O_PAD = 0, O_MASK = 1, O_ROUTER = 3, O_DNS = 6, O_NAME = 12, O_DOMAIN = 15, O_ADDRESS = 50, O_LEASE = 51,
    O_TYPE = 53, O_SERVER = 54, O_END = 255,
};
enum { DISCOVER = 1, OFFER, REQUEST, DECLINE, ACK, NAK, RELEASE, INFORM };

typedef struct {
    uint8_t type;
    uint32_t address, server;               // 0: not in it
    char name[DHCPD_NAME_MAX + 1];
} asked_t;

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24), p[1] = (uint8_t)(v >> 16), p[2] = (uint8_t)(v >> 8), p[3] = (uint8_t)v;
}

// False: not a message, or one whose options don't fit into it.
static bool parse(const uint8_t *m, size_t len, asked_t *q) {
    memset(q, 0, sizeof(*q));
    size_t at = M_OPTIONS;
    while (at < len && m[at] != O_END) {
        if (m[at] == O_PAD) {
            at++;
            continue;
        }
        if (len - at < 2 || len - at - 2 < m[at + 1])
            return false;
        unsigned n = m[at + 1];
        const uint8_t *v = m + at + 2;
        switch (m[at]) {
        case O_TYPE:
            if (n == 1)
                q->type = v[0];
            break;
        case O_ADDRESS:
            if (n == 4)
                q->address = get32(v);
            break;
        case O_SERVER:
            if (n == 4)
                q->server = get32(v);
            break;
        case O_NAME:
            while (n && !v[n - 1])          // some end it as a C string
                n--;
            if (n <= DHCPD_NAME_MAX && !memchr(v, 0, n)) {
                memcpy(q->name, v, n);
                q->name[n] = '\0';
            }
            break;
        }
        at += 2u + m[at + 1];
    }
    if (config_check_hostname(q->name))
        q->name[0] = '\0';
    return q->type != 0;
}

// --- who has what --------------------------------------------------------------------------------

static bool over(uint32_t until_s, uint32_t now_s) {
    return (int32_t)(now_s - until_s) >= 0;
}

static bool held(const dhcpd_lease_t *l, uint32_t now_s) {
    return l->state != DHCPD_FREE && !over(l->until_s, now_s);
}

static void end(dhcpd_lease_t *l) {         // the mac stays, to give it the same address again
    l->state = DHCPD_FREE;
    l->name[0] = '\0';
    l->gone_s = 0;
}

static void expire(dhcpd_t *d, uint32_t now_s) {
    for (unsigned i = 0; i < DHCPD_LEASES; i++)
        if (d->lease[i].state != DHCPD_FREE && over(d->lease[i].until_s, now_s))
            end(&d->lease[i]);
}

// At most one: a client that takes another gives up its old one.
static dhcpd_lease_t *lease_of(dhcpd_t *d, const uint8_t mac[6]) {
    for (unsigned i = 0; i < DHCPD_LEASES; i++) {
        dhcpd_lease_t *l = &d->lease[i];
        if ((l->state == DHCPD_OFFERED || l->state == DHCPD_BOUND) && !memcmp(l->mac, mac, 6))
            return l;
    }
    return NULL;
}

static dhcpd_lease_t *lease_at(dhcpd_t *d, uint32_t address) {
    for (unsigned i = 0; i < DHCPD_LEASES; i++)
        if (address && d->lease[i].address == address)
            return &d->lease[i];
    return NULL;
}

// For a client without a lease: what it had, what it asks for, what nobody had, what was free longest.
static dhcpd_lease_t *choose(dhcpd_t *d, uint32_t now_s, const uint8_t mac[6], uint32_t wanted) {
    static const uint8_t nobody[6];
    dhcpd_lease_t *asked = NULL, *fresh = NULL, *oldest = NULL;
    for (unsigned i = 0; i < DHCPD_LEASES; i++) {
        dhcpd_lease_t *l = &d->lease[i];
        if (!l->address || l->state != DHCPD_FREE)
            continue;
        if (!memcmp(l->mac, mac, 6))
            return l;
        if (l->address == wanted)
            asked = l;
        if (!memcmp(l->mac, nobody, 6)) {
            if (!fresh)
                fresh = l;
        } else if (!oldest || now_s - l->until_s > now_s - oldest->until_s) {
            oldest = l;
        }
    }
    return asked ? asked : fresh ? fresh : oldest;
}

// First come, first served: a name that another lease has, or the board, isn't given.
static void give_name(dhcpd_t *d, dhcpd_lease_t *l, const char *name) {
    if (!name[0])
        return;                             // the one it had stays
    // The last two: Windows looks for a proxy and a router by them.
    static const char *const never[] = {"localhost", "wpad", "isatap"};
    bool taken = !strcasecmp(name, d->own_name);
    for (unsigned i = 0; i < sizeof(never) / sizeof(never[0]); i++)
        taken |= !strcasecmp(name, never[i]);
    for (unsigned i = 0; i < DHCPD_LEASES; i++)
        taken |= &d->lease[i] != l && !strcasecmp(d->lease[i].name, name);
    snprintf(l->name, sizeof(l->name), "%s", taken ? "" : name);
}

static void take(dhcpd_t *d, dhcpd_lease_t *l, uint32_t now_s, const uint8_t mac[6], uint8_t state) {
    dhcpd_lease_t *old = lease_of(d, mac);
    if (old && old != l)
        end(old);
    for (unsigned i = 0; i < DHCPD_LEASES; i++)     // only one place remembers it
        if (&d->lease[i] != l && !memcmp(d->lease[i].mac, mac, 6))
            memset(d->lease[i].mac, 0, 6);
    memcpy(l->mac, mac, 6);
    l->state = state;
    l->until_s = now_s + (state == DHCPD_BOUND ? DHCPD_LEASE_S : DHCPD_OFFER_S);
    l->gone_s = 0;
}

void dhcpd_rename(dhcpd_t *d, const char *own_name) {
    snprintf(d->own_name, sizeof(d->own_name), "%s", own_name);
    for (unsigned i = 0; i < DHCPD_LEASES; i++)
        if (!strcasecmp(d->lease[i].name, d->own_name))
            d->lease[i].name[0] = '\0';
}

void dhcpd_start(dhcpd_t *d, uint32_t address, uint8_t prefix, unsigned clients, const char *own_name,
                 const char *zone) {
    memset(d, 0, sizeof(*d));
    d->self = address;
    d->prefix = prefix;
    snprintf(d->own_name, sizeof(d->own_name), "%s", own_name);
    snprintf(d->zone, sizeof(d->zone), "%s", zone);
    uint32_t net = address & prefix_mask(prefix), last = (net | ~prefix_mask(prefix)) - 1;
    if (clients > DHCPD_LEASES)
        clients = DHCPD_LEASES;
    // The upper end, from .10 where that leaves enough, so that some are free for addresses set by hand.
    // One more than the clients, as the board's own may be among them.
    uint32_t a = net + 10 + clients <= last ? net + 10 : last - net > clients ? last - clients : net + 1;
    for (unsigned i = 0; i < clients && a <= last; a++)
        if (a != address)
            d->lease[i++].address = a;
}

// --- the answers ---------------------------------------------------------------------------------

static uint8_t *option(uint8_t *p, uint8_t code, const void *v, uint8_t n) {
    *p++ = code;
    *p++ = n;
    memcpy(p, v, n);
    return p + n;
}

static uint8_t *option32(uint8_t *p, uint8_t code, uint32_t v) {
    uint8_t b[4];
    put32(b, v);
    return option(p, code, b, 4);
}

// The most there is: the type, five of 4 bytes, the zone, and the end.
_Static_assert(M_OPTIONS + 3 + 5 * 6 + 2 + DHCPD_ZONE_MAX + 1 <= DHCPD_ANSWER, "every option fits");

static void answer(const dhcpd_t *d, const uint8_t *m, uint8_t type, uint32_t yours, uint8_t *out) {
    memset(out, 0, DHCPD_ANSWER);
    out[M_OP] = 2;
    out[M_HTYPE] = 1;
    out[M_HLEN] = 6;
    memcpy(out + M_XID, m + M_XID, 4);
    memcpy(out + M_FLAGS, m + M_FLAGS, 2);
    if (type == ACK)
        memcpy(out + M_CIADDR, m + M_CIADDR, 4);
    put32(out + M_YIADDR, yours);
    memcpy(out + M_CHADDR, m + M_CHADDR, 6);
    memcpy(out + M_COOKIE, cookie, sizeof(cookie));
    uint8_t *p = option(out + M_OPTIONS, O_TYPE, &type, 1);
    p = option32(p, O_SERVER, d->self);
    if (type != NAK) {
        if (yours)                          // none for INFORM, which has its address
            p = option32(p, O_LEASE, DHCPD_LEASE_S);
        p = option32(p, O_MASK, prefix_mask(d->prefix));
        if (d->routes)
            p = option32(p, O_ROUTER, d->self);
        p = option32(p, O_DNS, d->self);
        p = option(p, O_DOMAIN, d->zone, (uint8_t)strlen(d->zone));
    }
    *p = O_END;
}

static dhcpd_what_t request(dhcpd_t *d, uint32_t now_s, const uint8_t *m, const asked_t *q,
                            uint8_t *out, const dhcpd_lease_t **who) {
    const uint8_t *mac = m + M_CHADDR;
    dhcpd_lease_t *l = lease_of(d, mac);
    if (q->server && q->server != d->self) {        // it takes another server's offer
        if (l && l->state == DHCPD_OFFERED)
            end(l);
        return DHCPD_NOTHING;
    }
    // After an offer or a restart of the client the address is an option; to keep one it is in ciaddr.
    dhcpd_lease_t *want = lease_at(d, q->address ? q->address : get32(m + M_CIADDR));
    if (!want || (want != l && (q->server || held(want, now_s)))) {
        answer(d, m, NAK, 0, out);
        return DHCPD_ANSWERED;
    }
    bool is_new = want != l || l->state != DHCPD_BOUND;
    take(d, want, now_s, mac, DHCPD_BOUND);
    give_name(d, want, q->name);
    answer(d, m, ACK, want->address, out);
    *who = want;
    return is_new ? DHCPD_NEW : DHCPD_ANSWERED;
}

static dhcpd_what_t decline(dhcpd_t *d, uint32_t now_s, const uint8_t *mac, const asked_t *q,
                            const dhcpd_lease_t **who) {
    dhcpd_lease_t *l = lease_of(d, mac);
    if (!l || q->server != d->self || l->address != q->address)
        return DHCPD_NOTHING;
    unsigned out_of_use = 0;
    for (unsigned i = 0; i < DHCPD_LEASES; i++)
        out_of_use += d->lease[i].state == DHCPD_DECLINED;
    end(l);
    // Neither a client's (it is a group's) nor nobody's: choose() then takes it last, not first.
    memcpy(l->mac, "\1\0\0\0\0\0", 6);
    l->until_s = now_s;
    if (out_of_use < 2) {                   // or one client could take them all
        l->state = DHCPD_DECLINED;
        l->until_s = now_s + DHCPD_DECLINED_S;
    }
    *who = l;
    return DHCPD_IN_USE;
}

dhcpd_what_t dhcpd_message(dhcpd_t *d, uint32_t now_s, const uint8_t *m, size_t len, const uint8_t src[6],
                           uint8_t out[DHCPD_ANSWER], const dhcpd_lease_t **who) {
    static const uint8_t nobody[6];
    asked_t q;
    *who = NULL;
    // From the client itself: no relay (giaddr), and in nobody else's name (chaddr).
    if (len < M_OPTIONS || m[M_OP] != 1 || m[M_HTYPE] != 1 || m[M_HLEN] != 6 || get32(m + M_GIADDR) ||
        memcmp(m + M_CHADDR, src, 6) || (src[0] & 1) || !memcmp(src, nobody, 6) ||
        memcmp(m + M_COOKIE, cookie, sizeof(cookie)) || !parse(m, len, &q))
        return DHCPD_NOTHING;
    expire(d, now_s);
    dhcpd_lease_t *l = lease_of(d, src);
    switch (q.type) {
    case DISCOVER:
        if (!l) {
            l = choose(d, now_s, src, q.address);
            if (!l)
                return DHCPD_FULL;
            take(d, l, now_s, src, DHCPD_OFFERED);
        }
        answer(d, m, OFFER, l->address, out);
        *who = l;
        return DHCPD_ANSWERED;
    case REQUEST:
        return request(d, now_s, m, &q, out, who);
    case DECLINE:
        return decline(d, now_s, src, &q, who);
    case RELEASE:
        if (l && l->address == get32(m + M_CIADDR)) {
            end(l);
            l->until_s = now_s;             // free since now: choose() takes the oldest
        }
        return DHCPD_NOTHING;
    case INFORM:                            // it has an address, set by hand
        answer(d, m, ACK, 0, out);
        return DHCPD_ANSWERED;
    default:
        return DHCPD_NOTHING;
    }
}

uint32_t dhcpd_to(const dhcpd_t *d, const uint8_t out[DHCPD_ANSWER]) {
    uint32_t has = get32(out + M_CIADDR), yours = get32(out + M_YIADDR), mask = prefix_mask(d->prefix);
    if (!has || (yours && yours != has) || has == d->self || ((has ^ d->self) & mask) || !(has & ~mask) ||
        !(~has & ~mask))
        return 0;
    return has;
}

void dhcpd_clients(dhcpd_t *d, uint32_t now_s, const uint8_t (*macs)[6], unsigned n) {
    expire(d, now_s);
    for (unsigned i = 0; i < DHCPD_LEASES; i++) {
        dhcpd_lease_t *l = &d->lease[i];
        if (l->state != DHCPD_OFFERED && l->state != DHCPD_BOUND)
            continue;
        bool here = false;
        for (unsigned k = 0; k < n; k++)
            here |= !memcmp(l->mac, macs[k], 6);
        if (here) {
            l->gone_s = 0;
        } else if (!l->gone_s) {
            l->gone_s = now_s;
        } else if (now_s - l->gone_s >= DHCPD_GONE_S) {
            end(l);
            l->until_s = now_s;
        }
    }
}

const dhcpd_lease_t *dhcpd_of(const dhcpd_t *d, uint32_t now_s, const uint8_t mac[6]) {
    for (unsigned i = 0; i < DHCPD_LEASES; i++) {
        const dhcpd_lease_t *l = &d->lease[i];
        if (l->state == DHCPD_BOUND && held(l, now_s) && !memcmp(l->mac, mac, 6))
            return l;
    }
    return NULL;
}

static bool same(const char *name, const char *asked, size_t n) {
    return n && strlen(name) == n && !strncasecmp(name, asked, n);
}

uint32_t dhcpd_address(const dhcpd_t *d, uint32_t now_s, const char *name, size_t n) {
    if (same(d->own_name, name, n))
        return d->self;
    for (unsigned i = 0; i < DHCPD_LEASES; i++) {
        const dhcpd_lease_t *l = &d->lease[i];
        if (l->state == DHCPD_BOUND && held(l, now_s) && same(l->name, name, n))
            return l->address;
    }
    return 0;
}

const char *dhcpd_name(const dhcpd_t *d, uint32_t now_s, uint32_t address) {
    if (address == d->self)
        return d->own_name[0] ? d->own_name : NULL;
    for (unsigned i = 0; i < DHCPD_LEASES; i++) {
        const dhcpd_lease_t *l = &d->lease[i];
        if (l->state == DHCPD_BOUND && held(l, now_s) && l->address == address && l->name[0])
            return l->name;
    }
    return NULL;
}
