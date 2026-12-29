// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/dns_relay.h"

#include <string.h>

#include "lwip/dns.h"
#include "lwip/prot/dns.h"
#include "lwip/sys.h"
#include "lwip/udp.h"

#include "net/dns_servers.h"
#include "net/route_out.h"

#define WAITING     16u
#define EACH        6u                      // of one address
#define WAIT_MS     5000u
#define HEADER      12u
#define QUESTION    (255u + 4u)             // the longest name, type and class
#define ANSWER      1232                    // the usual limit

typedef struct {
    ip4_addr_t client, asked[DNS_MAX_SERVERS];
    uint32_t at_ms, question;               // question: a hash of it
    uint16_t port, client_id, id;
    uint8_t left;                           // servers that haven't answered; 0: free
} ask_t;

static ask_t asks[WAITING];
static struct udp_pcb *out;                 // while somebody waits: each time on a port of its own
static struct udp_pcb *in;
static struct netif *clients;

// FNV-1a over the question of a message, letters as they are: a server sends them back so. *end: where it ends.
// 0: it has none, or not about the internet's names.
static uint32_t question_of(const struct pbuf *p, size_t *end) {
    const uint8_t *m = p->payload;
    size_t at = HEADER, len = p->len;
    if (len < HEADER || m[4] || m[5] != 1)
        return 0;
    while (at < len && m[at]) {
        if (m[at] > 63)
            return 0;
        at += 1u + m[at];
    }
    at += 5;
    if (at > len || at > HEADER + QUESTION || m[at - 2] || m[at - 1] != 1)
        return 0;
    uint32_t h = 2166136261u;
    for (size_t i = HEADER; i < at; i++)
        h = (h ^ m[i]) * 16777619u;
    *end = at;
    return h ? h : 1;
}

// How long an answer may be (EDNS): no longer than comes in one piece, as fragments are dropped.
static void limit_answer(uint8_t *m, size_t len, size_t at) {
    static const uint8_t opt[] = {0, 0, 41};
    if (len >= at + 5 && !memcmp(m + 6, "\0\0\0", 4) && !memcmp(m + at, opt, sizeof(opt)) &&
        (m[at + 3] << 8 | m[at + 4]) > ANSWER) {
        m[at + 3] = (uint8_t)(ANSWER >> 8);
        m[at + 4] = (uint8_t)ANSWER;
    }
}

static void end(ask_t *a) {
    a->left = 0;
    for (unsigned i = 0; i < WAITING; i++)
        if (asks[i].left)
            return;
    if (out)
        udp_remove(out);
    out = NULL;
}

static void got(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *from, u16_t port) {
    (void)arg;
    (void)pcb;
    uint8_t *m = p->payload;
    if (p->next || p->len < HEADER || port != DNS_SERVER_PORT || !(m[2] & 0x80)) {
        pbuf_free(p);
        return;
    }
    uint16_t id = (uint16_t)(m[0] << 8 | m[1]);
    ask_t *a = NULL;
    unsigned by = 0;
    for (unsigned i = 0; i < WAITING && !a; i++)
        for (by = 0; asks[i].left && asks[i].id == id && by < DNS_MAX_SERVERS; by++)
            if (!ip4_addr_isany_val(asks[i].asked[by]) && ip4_addr_eq(&asks[i].asked[by], ip_2_ip4(from))) {
                a = &asks[i];
                break;
            }
    size_t at;
    if (!a || sys_now() - a->at_ms >= WAIT_MS || question_of(p, &at) != a->question) {
        pbuf_free(p);
        return;
    }
    unsigned code = m[3] & 15;
    if (code != 0 && code != 3 && a->left > 1) {    // neither an answer nor "no such name": the other may know
        a->left--;
        ip4_addr_set_zero(&a->asked[by]);
        pbuf_free(p);
        return;
    }
    m[0] = (uint8_t)(a->client_id >> 8);
    m[1] = (uint8_t)a->client_id;
    ip_addr_t to;
    ip_addr_copy_from_ip4(to, a->client);
    // In the buffer it came in: its headers left room for the new ones.
    udp_sendto_if(in, p, &to, a->port, clients);
    pbuf_free(p);
    end(a);                                 // may remove pcb: lwIP doesn't touch it after this
}

static bool open_socket(const struct netif *wifi) {
    out = udp_new();
    if (!out)
        return false;
    udp_bind_netif(out, wifi);
    udp_recv(out, got, NULL);
    for (int i = 0; i < 8; i++)
        if (udp_bind(out, IP4_ADDR_ANY, (u16_t)(49152 + LWIP_RAND() % 16384)) == ERR_OK)
            return true;
    udp_remove(out);
    out = NULL;
    return false;
}

void dns_relay_close(void) {
    memset(asks, 0, sizeof(asks));
    if (out)
        udp_remove(out);
    out = NULL;
    in = NULL;
    clients = NULL;
}

// Where a question goes in the table: again from the same client, a free place, or the oldest one's.
static ask_t *place(const ip4_addr_t *client, uint16_t port, uint16_t id, uint32_t question) {
    uint32_t now = sys_now();
    ask_t *free = NULL, *oldest = NULL, *own = NULL;
    unsigned of_it = 0;
    for (unsigned i = 0; i < WAITING; i++) {
        ask_t *a = &asks[i];
        if (!a->left || now - a->at_ms >= WAIT_MS) {
            a->left = 0;
            free = a;
            continue;
        }
        bool its = ip4_addr_eq(&a->client, client);
        if (its && a->port == port && a->client_id == id && a->question == question)
            return a;
        if (!oldest || now - a->at_ms > now - oldest->at_ms)
            oldest = a;
        of_it += its;
        if (its && (!own || now - a->at_ms > now - own->at_ms))
            own = a;
    }
    return of_it >= EACH ? own : free ? free : oldest;
}

static bool id_taken(uint16_t id) {
    for (unsigned i = 0; i < WAITING; i++)
        if (asks[i].left && asks[i].id == id)
            return true;
    return false;
}

bool dns_relay_ask(struct pbuf *p, const ip_addr_t *from, uint16_t port, struct udp_pcb *server, struct netif *on) {
    ip4_addr_t servers[DNS_MAX_SERVERS];
    struct netif *wifi = route_out_wifi();
    size_t at;
    uint32_t question = question_of(p, &at);
    // With the tunnel as the default route the LAN's servers aren't to see what is looked up, and nothing goes
    // from the clients into the tunnel.
    unsigned n = wifi && route_out_default() == FW_WIFI ? dns_servers_wifi(servers) : 0;
    if (!n || !question)
        return false;
    const uint8_t *m = p->payload;
    uint16_t client_id = (uint16_t)(m[0] << 8 | m[1]), id = 0;
    ask_t *a = place(ip_2_ip4(from), port, client_id, question);
    bool again = a->left && a->client_id == client_id && a->port == port && a->question == question &&
                 ip4_addr_eq(&a->client, ip_2_ip4(from));
    if (again)
        id = a->id;                         // the first answer may be on its way
    else
        end(a);                             // nobody else waits: a new port
    if (!out && !open_socket(wifi))
        return false;
    in = server;
    clients = on;
    *a = (ask_t){.client = *ip_2_ip4(from), .port = port, .client_id = client_id,
                 .question = question, .at_ms = sys_now()};
    while (!again && id_taken(id = (uint16_t)LWIP_RAND()))
        ;
    a->id = id;
    // All at once: the first good answer counts, and one that is down costs no time.
    for (unsigned i = 0; i < n; i++) {
        struct pbuf *q = pbuf_alloc(PBUF_TRANSPORT, p->len, PBUF_RAM);
        if (!q)
            break;
        pbuf_take(q, m, p->len);
        ((uint8_t *)q->payload)[0] = (uint8_t)(a->id >> 8);
        ((uint8_t *)q->payload)[1] = (uint8_t)a->id;
        limit_answer(q->payload, q->len, at);
        ip_addr_t to;
        ip_addr_copy_from_ip4(to, servers[i]);
        a->asked[i] = servers[i];
        if (udp_sendto(out, q, &to, DNS_SERVER_PORT) == ERR_OK)
            a->left++;
        else
            ip4_addr_set_zero(&a->asked[i]);
        pbuf_free(q);
    }
    if (!a->left)
        end(a);
    return a->left > 0;
}
