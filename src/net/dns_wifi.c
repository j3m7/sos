// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/dns_wifi.h"

#include <stdbool.h>
#include <string.h>

#include "lwip/prot/dns.h"
#include "lwip/timeouts.h"
#include "lwip/udp.h"

#include "net/dns_msg.h"
#include "net/dns_servers.h"
#include "net/route_out.h"

// The tunnel, the time sync's key exchange or query, and one whose asker has given up.
#define WAITING     3u

typedef struct {
    char name[DNS_MSG_NAME_MAX + 1];
    dns_found_callback found;
    void *arg;
} ask_t;

static ask_t asks[WAITING];                 // the first is the one that runs
static unsigned count;

static struct {
    struct udp_pcb *pcb;
    uint16_t id;
    unsigned tries;
} now;

static void next_try(void *arg);

// The first is over: its answer (NULL: none), and on to the next.
static void finish(const ip_addr_t *a) {
    sys_untimeout(next_try, NULL);
    if (now.pcb)
        udp_remove(now.pcb);
    now.pcb = NULL;
    now.tries = 0;
    asks[0].found(asks[0].name, a, asks[0].arg);    // it still holds its place: one asked for from in
    count--;                                        // there comes behind the others
    memmove(&asks[0], &asks[1], count * sizeof(asks[0]));
    if (count)                              // not from in here: it could fail at once, and so on
        sys_timeout(0, next_try, NULL);
}

static void got(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *from, u16_t port) {
    (void)arg;
    (void)pcb;                              // connected: only the server asked gets here
    (void)from;
    (void)port;
    uint32_t address = 0;
    // One piece, as every frame of Wi-Fi's.
    dns_msg_t r = p->len == p->tot_len
                      ? dns_msg_answer(p->payload, p->len, now.id, asks[0].name, &address)
                      : DNS_MSG_OTHER;
    pbuf_free(p);
    switch (r) {
    case DNS_MSG_OTHER:
        break;
    case DNS_MSG_FOUND: {
        ip_addr_t a;
        ip_addr_set_ip4_u32_val(a, lwip_htonl(address));
        finish(&a);
        break;
    }
    case DNS_MSG_NONE:
        finish(NULL);
        break;
    case DNS_MSG_FAILED:
        sys_untimeout(next_try, NULL);
        next_try(NULL);
        break;
    }
}

// Our own port, drawn like the id: with both, a forger who can't see the query has 30 bits to guess.
static bool open_socket(const struct netif *wifi) {
    now.pcb = udp_new();
    if (!now.pcb)
        return false;
    udp_bind_netif(now.pcb, wifi);
    udp_recv(now.pcb, got, NULL);
    for (int i = 0; i < 8; i++)
        if (udp_bind(now.pcb, IP4_ADDR_ANY, (u16_t)(49152 + LWIP_RAND() % 16384)) == ERR_OK)
            return true;
    return false;
}

static void send_query(const ip4_addr_t *server) {
    ip_addr_t to;
    ip_addr_copy_from_ip4(to, *server);
    struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, DNS_MSG_QUERY_MAX, PBUF_RAM);
    if (!p)
        return;                             // as if it was lost: tried again
    pbuf_realloc(p, (u16_t)dns_msg_query(p->payload, now.id, asks[0].name));
    if (udp_connect(now.pcb, &to, DNS_SERVER_PORT) == ERR_OK)
        udp_send(now.pcb, p);
    pbuf_free(p);
}

// The first one's next query. The servers take turns.
static void next_try(void *arg) {
    (void)arg;
    ip4_addr_t servers[DNS_MAX_SERVERS];
    const struct netif *wifi = route_out_wifi();
    unsigned n = dns_servers_wifi(servers);
    if (!wifi || !n || now.tries == DNS_WIFI_TRIES || (!now.pcb && !open_socket(wifi))) {
        finish(NULL);
        return;
    }
    if (!now.tries)
        now.id = (uint16_t)LWIP_RAND();
    sys_timeout(now.tries ? 2000 : 1000, next_try, NULL);
    send_query(&servers[now.tries++ % n]);
}

err_t dns_wifi_ask(const char *name, dns_found_callback found, void *arg) {
    uint8_t query[DNS_MSG_QUERY_MAX];
    ip4_addr_t servers[DNS_MAX_SERVERS];
    if (!dns_msg_query(query, 0, name))
        return ERR_ARG;
    if (!route_out_wifi() || !dns_servers_wifi(servers))
        return ERR_RTE;
    if (count == WAITING)
        return ERR_MEM;
    ask_t *a = &asks[count++];
    strcpy(a->name, name);                  // it fits: dns_msg_query()
    a->found = found;
    a->arg = arg;
    if (count == 1)
        sys_timeout(0, next_try, NULL);     // from lwIP's context, as every answer
    return ERR_INPROGRESS;
}
