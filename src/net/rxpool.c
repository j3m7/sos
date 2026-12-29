// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "rxpool.h"

#include <stdbool.h>

#include "lwip/etharp.h"
#include "lwip/ip4.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/priv/tcp_priv.h"
#include "lwip/prot/icmp.h"
#include "lwip/prot/ip.h"
#include "lwip/tcp.h"
#include "net/fw_in.h"
#include "net/route_out.h"

_Static_assert(RXPOOL_CONN == TCP_OOSEQ_MAX_PBUFS, "config/lwipopts.h checks the pool by it");
_Static_assert(RXPOOL_IN_TOTAL < RXPOOL_TOTAL && RXPOOL_TOTAL + 4 <= PBUF_POOL_SIZE,
               "buffers stay free for the frames that come next");

static bool incoming(const struct tcp_pcb *pcb) {
    return pcb->listener != NULL && pcb->prio <= TCP_PRIO_NORMAL;
}

static unsigned held(const struct tcp_pcb *pcb) {
    unsigned n = pcb->refused_data ? pbuf_clen(pcb->refused_data) : 0;
    for (const struct tcp_seg *s = pcb->ooseq; s; s = s->next)
        n += pbuf_clen(s->p);
    return n;
}

static unsigned left(unsigned limit, unsigned used) {
    return used < limit ? limit - used : 0;
}

unsigned short sos_ooseq_limit(const struct tcp_pcb *pcb) {
    unsigned all = 0, in = 0;
    for (const struct tcp_pcb *p = tcp_active_pcbs; p; p = p->next) {
        if (p == pcb)
            continue;
        unsigned n = held(p);
        all += n;
        if (incoming(p))
            in += n;
    }
    unsigned limit = incoming(pcb) ? RXPOOL_IN_CONN : RXPOOL_CONN;
    if (incoming(pcb) && left(RXPOOL_IN_TOTAL, in) < limit)
        limit = left(RXPOOL_IN_TOTAL, in);
    if (left(RXPOOL_TOTAL, all) < limit)
        limit = left(RXPOOL_TOTAL, all);
    return (unsigned short)limit;
}

#if SOS_HAVE_FORWARD
// lwIP keeps a packet whose next hop's hardware address isn't known yet, one for each it asks for: copied out of
// the receive pool (PBUF_NEEDS_COPY, config/lwipopts.h), but only a small one, as the opening of a connection,
// a question or a ping is. A larger one is dropped, and comes again when the address is there.
static bool may_wait(const struct pbuf *p) {
    if (p->len < IP_HLEN)
        return true;                        // lwIP drops it
    const struct ip_hdr *ip = p->payload;
    ip4_addr_t to;
    ip4_addr_copy(to, ip->dest);
    struct netif *n = sos_ip4_route(NULL, &to);
    if (!(n->flags & NETIF_FLAG_ETHARP) || p->tot_len <= RXPOOL_WAITS)
        return true;
    const ip4_addr_t *next = sos_ip4_gateway(n, &to), *found;
    struct eth_addr *mac;
    if (!next)
        next = &to;
    if (etharp_find_addr(n, next, &mac, &found) >= 0)
        return true;
    etharp_request(n, next);
    return false;
}

int sos_ip4_canforward(struct pbuf *p) {
    return fw_in_passes(p) ? -1 : 0;        // -1: lwIP's own checks too
}
#endif

int sos_ip4_input(struct pbuf *p, struct netif *inp) {
    if (!fw_in(p, inp))
        return 1;
#if SOS_HAVE_FORWARD
    if (fw_in_passes(p)) {
        if (may_wait(p))
            return 0;
        pbuf_free(p);
        return 1;
    }
#endif
    // It is whole, and has no options (net/fw.h).
    if (!(inp->flags & NETIF_FLAG_ETHARP) || p->len <= IP_HLEN)
        return 0;
    const struct ip_hdr *ip = p->payload;
    if (IPH_PROTO(ip) != IP_PROTO_ICMP || ((const u8_t *)p->payload)[IP_HLEN] != ICMP_ECHO)
        return 0;
    ip4_addr_t src, dest;
    ip4_addr_copy(src, ip->src);
    ip4_addr_copy(dest, ip->dest);
    if (!ip4_addr_cmp(&dest, netif_ip4_addr(inp)))
        return 0;           // lwIP answers none of the others
    // Where lwIP would send the reply (etharp_output()): the sender, or the gateway to it. A
    // link-local sender is on the link whatever the netmask.
    const ip4_addr_t *next = &src;
    if (!ip4_addr_netcmp(&src, netif_ip4_addr(inp), netif_ip4_netmask(inp)) &&
        !ip4_addr_islinklocal(&src))
        next = sos_ip4_gateway(inp, &src);
    struct eth_addr *mac;
    const ip4_addr_t *found;
    if (!next || etharp_find_addr(inp, next, &mac, &found) >= 0)
        return 0;
    etharp_request(inp, next);
    pbuf_free(p);
    return 1;
}
