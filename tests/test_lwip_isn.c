// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// New TCP connections' initial sequence numbers in the real lwIP from the SDK, built with
// config/lwipopts.h (LWIP_HOOK_TCP_ISN) and src/net/netrand.c's sos_tcp_isn(). Both ways a
// connection starts: a peer's SYN to a listener (lwIP's SYN-ACK), and a tcp_connect() (lwIP's
// SYN). Segments go in at ip4_input(), as the Wi-Fi driver's frames do; what lwIP sends is read
// at the netif. Stand-ins for the SDK's clock, interrupt switch and panic() (tests/stubs/netrand),
// and for core/random.h (fixed keys).

#include <stdlib.h>
#include <string.h>

#include "core/random.h"
#include "hardware/sync.h"
#include "lwip/inet_chksum.h"
#include "lwip/init.h"
#include "lwip/ip4.h"
#include "lwip/netif.h"
#include "lwip/priv/tcp_priv.h"
#include "lwip/prot/ip4.h"
#include "lwip/prot/tcp.h"
#include "lwip/sys.h"
#include "lwip/tcp.h"
#include "net/netrand.h"
#include "pico/platform.h"
#include "pico/time.h"
#include "test.h"
#include "fw_open.h"

// What lwIP needs from the port and from SOS (NO_SYS: no threads, so no locking).
sys_prot_t sys_arch_protect(void) {
    return 0;
}
void sys_arch_unprotect(sys_prot_t p) {
    (void)p;
}
u32_t sys_now(void) {
    return 0;
}
void sos_sntp_set_time(unsigned int sec, unsigned int us) {
    (void)sec;
    (void)us;
}
void sos_sntp_get_time(unsigned int *sec, unsigned int *us) {
    *sec = *us = 0;
}

// What netrand.c needs: its keys, the interrupt switch, the clock, panic().
bool random_bytes(void *ctx, uint8_t *out, size_t len) {
    (void)ctx;
    for (size_t i = 0; i < len; i++)
        out[i] = (uint8_t)(0x40 + i);
    return true;
}
uint32_t save_and_disable_interrupts(void) {
    return 0;
}
void restore_interrupts(uint32_t status) {
    (void)status;
}

static uint64_t now_us = 7000000;

uint64_t time_us_64(void) {
    return now_us;
}

void panic(const char *fmt, ...) {
    fprintf(stderr, "panic: %s\n", fmt);
    abort();
}

static struct netif nif;
static ip4_addr_t me, peer;
static u32_t sent_seq;          // the last segment lwIP sent: its sequence number and flags
static u8_t sent_flags;
static u16_t sent_src;          // and its source port

static err_t nif_output(struct netif *n, struct pbuf *p, const ip4_addr_t *dst) {
    (void)n;
    (void)dst;
    u8_t buf[64];
    if (pbuf_copy_partial(p, buf, sizeof(buf), 0) >= 40) {
        const struct ip_hdr *ih = (const struct ip_hdr *)buf;
        const struct tcp_hdr *th = (const struct tcp_hdr *)(buf + IPH_HL_BYTES(ih));
        sent_seq = lwip_ntohl(th->seqno);
        sent_flags = (u8_t)TCPH_FLAGS(th);
        sent_src = lwip_ntohs(th->src);
    }
    return ERR_OK;
}

static err_t nif_init(struct netif *n) {
    n->output = nif_output;
    n->mtu = 1500;
    n->name[0] = 'w';
    n->name[1] = 'l';
    n->flags = NETIF_FLAG_UP | NETIF_FLAG_LINK_UP;
    memcpy(n->name, "wg", 2);              // one the filter knows (src/net/fw_in.c)
    return ERR_OK;
}

static struct tcp_pcb *conn;    // the connection the listener accepted

static err_t on_accept(void *arg, struct tcp_pcb *pcb, err_t err) {
    (void)arg;
    (void)err;
    conn = pcb;
    return ERR_OK;
}

// One segment from the peer's port `from` to the board's port `to`.
static void segment(u16_t from, u16_t to, u32_t seq, u32_t ack, u8_t flags) {
    static u8_t pkt[40];
    memset(pkt, 0, sizeof(pkt));
    struct ip_hdr *ih = (struct ip_hdr *)pkt;
    IPH_VHL_SET(ih, 4, 5);
    IPH_LEN_SET(ih, lwip_htons(40));
    IPH_TTL_SET(ih, 64);
    IPH_PROTO_SET(ih, IP_PROTO_TCP);
    ih->src.addr = peer.addr;
    ih->dest.addr = me.addr;
    IPH_CHKSUM_SET(ih, inet_chksum(ih, 20));
    struct tcp_hdr *th = (struct tcp_hdr *)(pkt + 20);
    th->src = lwip_htons(from);
    th->dest = lwip_htons(to);
    th->seqno = lwip_htonl(seq);
    th->ackno = lwip_htonl(ack);
    TCPH_HDRLEN_FLAGS_SET(th, 5, flags);
    th->wnd = lwip_htons(65535);
    struct pbuf *seg = pbuf_alloc(PBUF_RAW, 20, PBUF_RAM);
    pbuf_take(seg, th, 20);
    th->chksum = ip_chksum_pseudo(seg, IP_PROTO_TCP, 20, &peer, &me);
    pbuf_free(seg);
    struct pbuf *p = pbuf_alloc(PBUF_RAW, 40, PBUF_POOL);
    CHECK(p != NULL);
    if (!p)
        return;
    pbuf_take(p, pkt, 40);
    ip4_input(p, &nif);
}

// A peer's connection from `port` to the listener on 22: lwIP's ISN (its SYN-ACK's sequence
// number). The connection is completed, then aborted, so the same port can come again.
static u32_t accepted_isn(u16_t port) {
    sent_flags = 0;
    conn = NULL;
    segment(port, 22, 5000, 0, TCP_SYN);
    CHECK_EQ(sent_flags, TCP_SYN | TCP_ACK);
    u32_t isn = sent_seq;
    segment(port, 22, 5001, isn + 1, TCP_ACK);
    CHECK(conn != NULL);
    if (conn)
        tcp_abort(conn);
    conn = NULL;
    return isn;
}

// What the hook gives for the peer's port `port` to the board's `local` now.
static u32_t hook(u16_t local, u16_t port) {
    return sos_tcp_isn(ip4_addr_get_u32(&me), local, ip4_addr_get_u32(&peer), port);
}

// The listener's side: the SYN-ACK carries the hook's number for the connection's addresses and
// ports, not lwIP's own (6510 plus its tick count, the same for every connection).
TEST(an_accepted_connection_takes_the_hooks_isn) {
    u32_t isn = accepted_isn(40001);
    CHECK_EQ(isn, hook(22, 40001));
    CHECK(isn != 6510u + tcp_ticks);
}

// The same addresses and ports again later: a number further on, by the clock's 4 us ticks.
TEST(the_same_connection_later_starts_further_on) {
    u32_t a = accepted_isn(40002);
    now_us += 2000000;                          // two seconds: 500000 ticks
    u32_t b = accepted_isn(40002);
    CHECK_EQ(b - a, 500000u);
}

// Another peer port at the same moment: an unrelated number, not the last one plus a little.
TEST(another_connection_gets_an_unrelated_isn) {
    u32_t a = accepted_isn(40003);
    u32_t b = accepted_isn(40004);
    CHECK(a != b);
    CHECK(b - a > 0x10000u && a - b > 0x10000u);   // holds for these keys and ports
}

// tcp_connect(): the SYN lwIP sends carries the hook's number for its addresses and ports, less
// one: lwIP's own numbering (tcp_connect() sets snd_lbb to the ISN - 1, and the SYN is made at
// snd_lbb), whatever gives the ISN.
TEST(an_outgoing_connection_takes_the_hooks_isn) {
    struct tcp_pcb *pcb = tcp_new();
    CHECK(pcb != NULL);
    if (!pcb)
        return;
    sent_flags = 0;
    CHECK_EQ(tcp_connect(pcb, &peer, 443, NULL), ERR_OK);
    CHECK_EQ(sent_flags, TCP_SYN);
    CHECK_EQ(sent_seq + 1,
             sos_tcp_isn(ip4_addr_get_u32(&me), sent_src, ip4_addr_get_u32(&peer), 443));
    tcp_abort(pcb);
}

TEST_MAIN(
    CHECK(net_rand_init());
    IP4_ADDR(&me, 192, 168, 1, 2);
    IP4_ADDR(&peer, 192, 168, 1, 50);
    ip4_addr_t mask, gw;
    IP4_ADDR(&mask, 255, 255, 255, 0);
    IP4_ADDR(&gw, 192, 168, 1, 1);
    lwip_init();
    fw_open();
    netif_add(&nif, &me, &mask, &gw, NULL, nif_init, ip4_input);
    netif_set_default(&nif);
    netif_set_up(&nif);
    netif_set_link_up(&nif);
    struct tcp_pcb *l = tcp_new();
    tcp_bind(l, IP_ANY_TYPE, 22);
    l = tcp_listen_with_backlog(l, 3);
    tcp_accept(l, on_accept);

    RUN(an_accepted_connection_takes_the_hooks_isn);
    RUN(the_same_connection_later_starts_further_on);
    RUN(another_connection_gets_an_unrelated_isn);
    RUN(an_outgoing_connection_takes_the_hooks_isn);)
