// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/ap_dns.h"

#include "lwip/ip.h"
#include "lwip/netif.h"
#include "lwip/udp.h"

#include "net/ap_dhcp.h"
#include "net/dns_local.h"
#include "net/dnsd.h"
#include "net/fw_in.h"
#include "net/route_out.h"

#define PORT 53u

static struct udp_pcb *pcb;                 // NULL: closed
static struct netif *on;

// Has the station an address? It keeps it while the chip logs in again by itself.
static bool joined(void) {
    const struct netif *n;
    NETIF_FOREACH(n) {
        if (route_out_number(n) == FW_WIFI && !ip4_addr_isany(netif_ip4_addr(n)))
            return true;
    }
    return false;
}

// A client picks its own name. With another network there, a bare one is that network's to answer, or a
// client could take the place of a host there (docs/design/ap-and-station.md §7).
static uint32_t own_lookup(const char *name, size_t n) {
    uint32_t now;
    const dhcpd_t *d = ap_dhcp_table(&now);
    return d ? dnsd_lookup(d, now, name, n, !joined()) : 0;
}

static void received(void *arg, struct udp_pcb *u, struct pbuf *p, const ip_addr_t *from, u16_t port) {
    (void)arg;
    static uint8_t out[DNSD_ANSWER];
    if (!p)
        return;
    uint32_t now;
    const dhcpd_t *d = ap_dhcp_table(&now);
    size_t n = 0;
    // To the board itself, not to everybody; in one piece, as the driver gives every frame.
    if (d && !p->next && ip_current_input_netif() == on &&
        ip4_addr_eq(ip4_current_dest_addr(), netif_ip4_addr(on)))
        n = dnsd_answer(d, now, p->payload, p->len, out);
    ip_addr_t to = *from;
    pbuf_free(p);
    struct pbuf *a = n ? pbuf_alloc(PBUF_TRANSPORT, (u16_t)n, PBUF_RAM) : NULL;
    if (!a)
        return;                             // it asks again
    pbuf_take(a, out, (u16_t)n);
    udp_sendto_if(u, a, &to, port, on);
    pbuf_free(a);
}

void ap_dns_close(void) {
    dns_local_ask(NULL);
    if (pcb)
        udp_remove(pcb);
    pcb = NULL;
    on = NULL;
}

bool ap_dns_open(struct netif *n) {
    ap_dns_close();
    dns_local_ask(own_lookup);              // these need no socket
    pcb = udp_new();
    if (!pcb)
        return false;
    if (udp_bind(pcb, IP_ANY_TYPE, PORT) != ERR_OK) {
        udp_remove(pcb);
        pcb = NULL;
        return false;
    }
    on = n;
    udp_bind_netif(pcb, n);
    fw_in_serves(pcb);
    udp_recv(pcb, received, NULL);
    return true;
}
