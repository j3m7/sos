// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What stays in lwIP's pool of receive buffers (src/net/rxpool.h), on the real lwIP from the SDK
// built with config/lwipopts.h. Frames go in as the Wi-Fi driver's do, each in a pool buffer,
// through ethernet_input().

#include <stdbool.h>
#include <string.h>

#include "lwip/etharp.h"
#include "lwip/inet_chksum.h"
#include "lwip/init.h"
#include "lwip/ip4.h"
#include "lwip/memp.h"
#include "lwip/netif.h"
#include "lwip/priv/tcp_priv.h"
#include "lwip/prot/etharp.h"
#include "lwip/prot/icmp.h"
#include "lwip/prot/ip4.h"
#include "lwip/prot/tcp.h"
#include "lwip/stats.h"
#include "lwip/sys.h"
#include "lwip/tcp.h"
#include "netif/ethernet.h"
#include "net/rxpool.h"
#include "test.h"
#include "fw_open.h"

// What lwIP needs from the port and from SOS (NO_SYS: no threads, so no locking).
static u32_t now_ms;
u32_t sys_now(void) {
    return now_ms;
}
sys_prot_t sys_arch_protect(void) {
    return 0;
}
void sys_arch_unprotect(sys_prot_t p) {
    (void)p;
}
void sos_sntp_set_time(unsigned int sec, unsigned int us) {
    (void)sec;
    (void)us;
}
void sos_sntp_get_time(unsigned int *sec, unsigned int *us) {
    *sec = *us = 0;
}
unsigned int sos_net_rand(void) {
    return (unsigned int)rand();
}
unsigned int sos_tcp_isn(unsigned int local_ip, unsigned short local_port, unsigned int remote_ip,
                         unsigned short remote_port) {
    return local_ip ^ remote_ip ^ ((unsigned int)local_port << 16) ^ remote_port;
}

static struct netif nif;
static ip4_addr_t me, peer, mask;
static const struct eth_addr my_mac = {{2, 0, 0, 0, 0, 1}}, peer_mac = {{2, 0, 0, 0, 0, 2}};
static u32_t syn_seq;           // of the last SYN or SYN-ACK lwIP sent, and its local port
static u16_t syn_port;
static int echo_replies, arp_requests;

static err_t linkoutput(struct netif *n, struct pbuf *p) {
    (void)n;
    u8_t b[80] = {0};
    pbuf_copy_partial(p, b, sizeof b, 0);
    if (b[12] == 8 && b[13] == 6 && b[21] == ARP_REQUEST)
        arp_requests++;
    if (b[12] != 8 || b[13] != 0)
        return ERR_OK;
    const u8_t *l4 = b + 14 + 20;
    if (b[14 + 9] == IP_PROTO_ICMP && l4[0] == ICMP_ER)
        echo_replies++;
    if (b[14 + 9] == IP_PROTO_TCP && (l4[13] & TCP_SYN)) {
        syn_port = (u16_t)(l4[0] << 8 | l4[1]);
        syn_seq = (u32_t)l4[4] << 24 | (u32_t)l4[5] << 16 | (u32_t)l4[6] << 8 | l4[7];
    }
    return ERR_OK;
}

static err_t nif_init(struct netif *n) {
    n->output = etharp_output;
    n->linkoutput = linkoutput;
    n->mtu = 1500;
    n->hwaddr_len = 6;
    memcpy(n->hwaddr, my_mac.addr, 6);
    n->flags = NETIF_FLAG_UP | NETIF_FLAG_LINK_UP | NETIF_FLAG_ETHARP | NETIF_FLAG_BROADCAST;
    return ERR_OK;
}

static unsigned pool_used(void) {
    return (unsigned)memp_pools[MEMP_PBUF_POOL]->stats->used;
}

static void frame(u16_t type, const u8_t *payload, u16_t len) {
    static u8_t f[1600];
    memcpy(f, my_mac.addr, 6);
    memcpy(f + 6, peer_mac.addr, 6);
    f[12] = (u8_t)(type >> 8);
    f[13] = (u8_t)type;
    memcpy(f + 14, payload, len);
    struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)(14 + len), PBUF_POOL);
    CHECK(p != NULL);
    if (!p)
        return;
    pbuf_take(p, f, (u16_t)(14 + len));
    if (nif.input(p, &nif) != ERR_OK)
        pbuf_free(p);
}

static void ip_packet(u8_t proto, ip4_addr_t from, const u8_t *l4, u16_t len) {
    static u8_t pkt[1500];
    memset(pkt, 0, 20);
    struct ip_hdr *ih = (struct ip_hdr *)pkt;
    IPH_VHL_SET(ih, 4, 5);
    IPH_LEN_SET(ih, lwip_htons((u16_t)(20 + len)));
    IPH_TTL_SET(ih, 64);
    IPH_PROTO_SET(ih, proto);
    ih->src.addr = from.addr;
    ih->dest.addr = me.addr;
    IPH_CHKSUM_SET(ih, inet_chksum(ih, 20));
    memcpy(pkt + 20, l4, len);
    frame(0x0800, pkt, (u16_t)(20 + len));
}

// A TCP connection with the peer: `port` its port, `local` the board's.
typedef struct {
    u16_t port, local;
    u32_t isn, my_isn, sent;
    struct tcp_pcb *pcb;
} conn_t;

static void segment(conn_t *c, u8_t flags, u32_t offset, u16_t len) {
    static u8_t seg[1480];
    memset(seg, 0, sizeof seg);
    struct tcp_hdr *th = (struct tcp_hdr *)seg;
    th->src = lwip_htons(c->port);
    th->dest = lwip_htons(c->local);
    th->seqno = lwip_htonl(c->isn + ((flags & TCP_SYN) ? 0 : 1 + offset));
    th->ackno = lwip_htonl((flags == TCP_SYN) ? 0 : c->my_isn + 1);
    TCPH_HDRLEN_FLAGS_SET(th, 5, flags);
    th->wnd = lwip_htons(65535);
    struct pbuf *s = pbuf_alloc(PBUF_RAW, (u16_t)(20 + len), PBUF_RAM);
    pbuf_take(s, seg, (u16_t)(20 + len));
    th->chksum = ip_chksum_pseudo(s, IP_PROTO_TCP, (u16_t)(20 + len), &peer, &me);
    pbuf_free(s);
    ip_packet(IP_PROTO_TCP, peer, seg, (u16_t)(20 + len));
}

// `n` segments of 100 bytes, each leaving a gap before the first.
static void out_of_order(conn_t *c, unsigned n) {
    for (unsigned i = 0; i < n; i++)
        segment(c, TCP_ACK, c->sent + 1 + i * 100, 100);
}

static unsigned queued(const conn_t *c) {
    unsigned n = 0;
    for (const struct tcp_seg *s = c->pcb->ooseq; s; s = s->next)
        n += pbuf_clen(s->p);
    return n;
}

static conn_t conns[12];
static unsigned n_conns;
static struct tcp_pcb *accepted;

static bool refuse;             // the receive callback takes nothing

static err_t on_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err) {
    (void)arg;
    (void)err;
    if (refuse)
        return ERR_MEM;
    if (p) {
        tcp_recved(pcb, p->tot_len);
        pbuf_free(p);
    }
    return ERR_OK;
}

static err_t on_accept(void *arg, struct tcp_pcb *pcb, err_t err) {
    (void)arg;
    (void)err;
    accepted = pcb;
    tcp_recv(pcb, on_recv);
    return ERR_OK;
}

// A connection others open to the board.
static conn_t *incoming(void) {
    static struct tcp_pcb *listener;
    if (!listener) {
        struct tcp_pcb *l = tcp_new();
        CHECK_EQ(tcp_bind(l, IP_ADDR_ANY, 22), ERR_OK);
        listener = tcp_listen(l);
        tcp_accept(listener, on_accept);
    }
    conn_t *c = &conns[n_conns];
    *c = (conn_t){.port = (u16_t)(20000 + n_conns), .local = 22, .isn = 1000 * (n_conns + 1)};
    n_conns++;
    accepted = NULL;
    segment(c, TCP_SYN, 0, 0);
    c->my_isn = syn_seq;
    segment(c, TCP_ACK, 0, 0);
    CHECK(accepted != NULL);
    c->pcb = accepted;
    return c;
}

static err_t on_connected(void *arg, struct tcp_pcb *pcb, err_t err) {
    (void)arg;
    (void)err;
    accepted = pcb;
    return ERR_OK;
}

// A connection the board opens.
static conn_t *outgoing(void) {
    conn_t *c = &conns[n_conns];
    *c = (conn_t){.port = (u16_t)(30000 + n_conns), .isn = 5000 * (n_conns + 1)};
    n_conns++;
    struct tcp_pcb *pcb = tcp_new();
    tcp_recv(pcb, on_recv);
    ip_addr_t to = peer;
    CHECK_EQ(tcp_connect(pcb, &to, c->port, on_connected), ERR_OK);
    c->local = syn_port;
    c->my_isn = syn_seq;
    segment(c, TCP_SYN | TCP_ACK, 0, 0);
    c->pcb = pcb;
    return c;
}

static void take_down(void) {
    for (unsigned i = 0; i < n_conns; i++)
        tcp_abort(conns[i].pcb);
    n_conns = 0;
    refuse = false;
    CHECK_EQ(pool_used(), 0u);
}

TEST(one_incoming_connection_holds_two) {
    conn_t *c = incoming();
    out_of_order(c, 8);
    CHECK_EQ(queued(c), (unsigned)RXPOOL_IN_CONN);
    CHECK_EQ(pool_used(), (unsigned)RXPOOL_IN_CONN);
    take_down();
}

TEST(incoming_connections_share_a_bound) {
    for (unsigned i = 0; i < 8; i++)
        out_of_order(incoming(), 8);
    CHECK_EQ(pool_used(), (unsigned)RXPOOL_IN_TOTAL);
    take_down();
}

TEST(outgoing_and_logged_in_connections_hold_more) {
    conn_t *a = outgoing();
    out_of_order(a, 10);
    CHECK_EQ(queued(a), (unsigned)RXPOOL_CONN);
    conn_t *b = outgoing();                             // what is left of the total
    out_of_order(b, 10);
    CHECK_EQ(queued(b), (unsigned)(RXPOOL_TOTAL - RXPOOL_CONN));
    CHECK_EQ(pool_used(), (unsigned)RXPOOL_TOTAL);
    conn_t *c = incoming();
    out_of_order(c, 8);
    CHECK_EQ(queued(c), 0u);
    take_down();

    c = incoming();
    tcp_setprio(c->pcb, TCP_PRIO_NORMAL + 1);           // as sshd does at the login
    out_of_order(c, 10);
    CHECK_EQ(queued(c), (unsigned)RXPOOL_CONN);
    take_down();
}

TEST(incoming_connections_leave_an_outgoing_one_room) {
    for (unsigned i = 0; i < 4; i++)
        out_of_order(incoming(), 8);
    conn_t *a = outgoing();
    out_of_order(a, 10);
    CHECK_EQ(queued(a), (unsigned)(RXPOOL_TOTAL - RXPOOL_IN_TOTAL));
    take_down();
}

TEST(refused_data_counts) {
    conn_t *a = incoming(), *b = incoming();
    refuse = true;
    segment(a, TCP_ACK, 0, 100);
    segment(b, TCP_ACK, 0, 100);
    CHECK_EQ(pool_used(), 2u);
    out_of_order(incoming(), 8);
    CHECK_EQ(pool_used(), (unsigned)RXPOOL_IN_TOTAL);
    take_down();
}

static void ping(ip4_addr_t from) {
    u8_t echo[64] = {ICMP_ECHO};
    u16_t sum = inet_chksum(echo, sizeof echo);
    memcpy(echo + 2, &sum, 2);
    ip_packet(IP_PROTO_ICMP, from, echo, sizeof echo);
}

TEST(ping_from_an_unknown_host_is_not_kept) {
    int asked = arp_requests;
    for (unsigned i = 0; i < 16; i++) {
        ip4_addr_t from;
        IP4_ADDR(&from, 10, 0, 0, 100 + i);
        ping(from);
    }
    CHECK_EQ(pool_used(), 0u);
    CHECK_EQ(echo_replies, 0);
    CHECK_EQ(arp_requests - asked, 16);
    ping(peer);                                         // a known one is answered
    CHECK_EQ(echo_replies, 1);
    CHECK_EQ(pool_used(), 0u);
}

// `who`, at a link address of its own, asks for the board's: known from then on.
static void known(ip4_addr_t who, const u8_t mac[6]) {
    u8_t arp[28] = {0, 1, 8, 0, 6, 4, 0, ARP_REQUEST};
    memcpy(arp + 8, mac, 6);
    memcpy(arp + 14, &who.addr, 4);
    memcpy(arp + 24, &me.addr, 4);
    frame(0x0806, arp, sizeof arp);
}

// From another network: the gateway's address is what counts, and the next ping after it is
// learned is answered.
TEST(ping_through_the_gateway) {
    int replies = echo_replies, asked = arp_requests;
    ip4_addr_t far, gw = *netif_ip4_gw(&nif);
    IP4_ADDR(&far, 192, 168, 9, 9);
    ping(far);
    CHECK_EQ(pool_used(), 0u);
    CHECK_EQ(echo_replies, replies);
    CHECK_EQ(arp_requests - asked, 1);
    known(gw, (const u8_t[6]){2, 0, 0, 0, 0, 0xfe});
    ping(far);
    CHECK_EQ(echo_replies, replies + 1);
    CHECK_EQ(pool_used(), 0u);
}

// Not through the gateway, though that is known by now.
TEST(ping_from_a_link_local_host_is_not_kept) {
    now_ms += 1000;                     // the limit on answers (net/fw_in.h)
    int replies = echo_replies, asked = arp_requests;
    ip4_addr_t from;
    for (unsigned i = 0; i < 4; i++) {
        IP4_ADDR(&from, 169, 254, 7, 10 + i);
        ping(from);
    }
    CHECK_EQ(pool_used(), 0u);
    CHECK_EQ(echo_replies, replies);
    CHECK_EQ(arp_requests - asked, 4);
}

int main(void) {
    lwip_init();
    fw_open();
    IP4_ADDR(&me, 10, 0, 0, 1);
    IP4_ADDR(&peer, 10, 0, 0, 2);
    IP4_ADDR(&mask, 255, 255, 255, 0);
    ip4_addr_t gw;
    IP4_ADDR(&gw, 10, 0, 0, 254);
    netif_add(&nif, &me, &mask, &gw, NULL, nif_init, ethernet_input);
    netif_set_default(&nif);
    netif_set_up(&nif);
    known(peer, peer_mac.addr);
    RUN(one_incoming_connection_holds_two);
    RUN(incoming_connections_share_a_bound);
    RUN(outgoing_and_logged_in_connections_hold_more);
    RUN(incoming_connections_leave_an_outgoing_one_room);
    RUN(refused_data_counts);
    RUN(ping_from_an_unknown_host_is_not_kept);
    RUN(ping_through_the_gateway);
    RUN(ping_from_a_link_local_host_is_not_kept);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures != 0;
}
