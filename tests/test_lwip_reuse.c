// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// SOF_REUSEADDR on the SSH server's listener (#903), on the real lwIP from the SDK built with
// config/lwipopts.h (SO_REUSE 1), as tests/test_lwip_tcp_in.c builds it. A server's connection
// the board closed first sits in TIME_WAIT for 2 x TCP_MSL; a listener made without the flag
// can't bind its port until then, one made with it (as src/ssh/pico-sshd/server.c does) binds at
// once. The accepted connections inherit the flag (SOF_INHERITED); the tests show that changes
// nothing they do. Segments go in at ip4_input(), as the Wi-Fi driver's frames do. Each test
// has its own port, so one test's TIME_WAIT connections don't meet another's listener.

#include <stdbool.h>
#include <string.h>

#include "lwip/inet_chksum.h"
#include "lwip/init.h"
#include "lwip/ip4.h"
#include "lwip/netif.h"
#include "lwip/priv/tcp_priv.h"
#include "lwip/prot/ip4.h"
#include "lwip/prot/tcp.h"
#include "lwip/sys.h"
#include "lwip/tcp.h"
#include "test.h"
#include "fw_open.h"

// What lwIP needs from the port and from SOS (NO_SYS: no threads, so no locking).
u32_t sys_now(void) {
    return 0;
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
// LWIP_RAND (config/lwipopts.h): the firmware's is src/net/netrand.c; ports and ids needn't be
// unpredictable here.
unsigned int sos_net_rand(void) {
    return (unsigned int)rand();
}
// LWIP_HOOK_TCP_ISN: the firmware's is src/net/netrand.c too (tests/test_lwip_isn.c covers it).
unsigned int sos_tcp_isn(unsigned int local_ip, unsigned short local_port, unsigned int remote_ip,
                         unsigned short remote_port) {
    return local_ip ^ remote_ip ^ ((unsigned int)local_port << 16) ^ remote_port;
}

static struct netif nif;
static ip4_addr_t me, peer;
static u32_t sent_seq;          // the last segment lwIP sent: its sequence number and flags
static u8_t sent_flags;
static int sent_rsts;

static err_t nif_output(struct netif *n, struct pbuf *p, const ip4_addr_t *dst) {
    (void)n;
    (void)dst;
    u8_t buf[64];
    if (pbuf_copy_partial(p, buf, sizeof(buf), 0) >= 40) {
        const struct ip_hdr *ih = (const struct ip_hdr *)buf;
        const struct tcp_hdr *th = (const struct tcp_hdr *)(buf + IPH_HL_BYTES(ih));
        sent_seq = lwip_ntohl(th->seqno);
        sent_flags = (u8_t)TCPH_FLAGS(th);
        sent_rsts += (sent_flags & TCP_RST) != 0;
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

// A connection from the peer: its ports, and both sides' initial sequence numbers.
typedef struct {
    u16_t from, to;
    u32_t isn, my_isn;
    u32_t sent;                 // data bytes the peer has sent so far
    struct tcp_pcb *pcb;        // the accepted pcb, once accepted
} peer_conn_t;

static peer_conn_t *accepting;  // the connection a SYN is being sent for
static int accepts;
static u32_t got;

static err_t on_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err) {
    (void)arg;
    (void)err;
    if (!p)
        return ERR_OK;
    got += p->tot_len;
    tcp_recved(pcb, p->tot_len);
    pbuf_free(p);
    return ERR_OK;
}

static err_t on_accept(void *arg, struct tcp_pcb *pcb, err_t err) {
    (void)arg;
    (void)err;
    accepts++;
    tcp_recv(pcb, on_recv);
    if (accepting)
        accepting->pcb = pcb;
    return ERR_OK;
}

// One segment from the peer: `len` bytes at `off` past its first data byte, acknowledging
// lwIP's side up to `ack_off` past lwIP's first data byte.
static void segment_at(peer_conn_t *c, u32_t off, u32_t ack_off, u8_t flags, u16_t len) {
    u16_t tot = (u16_t)(40 + len);
    static u8_t pkt[1600];
    memset(pkt, 'A', sizeof(pkt));
    struct ip_hdr *ih = (struct ip_hdr *)pkt;
    memset(ih, 0, 20);
    IPH_VHL_SET(ih, 4, 5);
    IPH_LEN_SET(ih, lwip_htons(tot));
    IPH_TTL_SET(ih, 64);
    IPH_PROTO_SET(ih, IP_PROTO_TCP);
    ih->src.addr = peer.addr;
    ih->dest.addr = me.addr;
    IPH_CHKSUM_SET(ih, inet_chksum(ih, 20));
    struct tcp_hdr *th = (struct tcp_hdr *)(pkt + 20);
    memset(th, 0, 20);
    th->src = lwip_htons(c->from);
    th->dest = lwip_htons(c->to);
    th->seqno = lwip_htonl(c->isn + 1 + off - ((flags & TCP_SYN) ? 1 : 0));
    th->ackno = lwip_htonl((flags & TCP_SYN) ? 0 : c->my_isn + 1 + ack_off);
    TCPH_HDRLEN_FLAGS_SET(th, 5, flags);
    th->wnd = lwip_htons(65535);
    struct pbuf *seg = pbuf_alloc(PBUF_RAW, (u16_t)(tot - 20), PBUF_RAM);
    pbuf_take(seg, pkt + 20, (u16_t)(tot - 20));
    th->chksum = ip_chksum_pseudo(seg, IP_PROTO_TCP, (u16_t)(tot - 20), &peer, &me);
    pbuf_free(seg);
    struct pbuf *p = pbuf_alloc(PBUF_RAW, tot, PBUF_POOL);
    CHECK(p != NULL);
    if (!p)
        return;
    pbuf_take(p, pkt, tot);
    ip4_input(p, &nif);
}

// The peer's next segment: `len` new bytes after what it has sent.
static void segment(peer_conn_t *c, u32_t ack_off, u8_t flags, u16_t len) {
    segment_at(c, c->sent, ack_off, flags, len);
    c->sent += len;
}

// The handshake from peer port `from` to `to`; true if a listener accepted it.
static bool connect(peer_conn_t *c, u16_t from, u16_t to) {
    memset(c, 0, sizeof(*c));
    c->from = from;
    c->to = to;
    c->isn = 1000u * from;
    accepting = c;
    sent_flags = 0;
    segment(c, 0, TCP_SYN, 0);
    if ((sent_flags & (TCP_SYN | TCP_ACK)) != (TCP_SYN | TCP_ACK)) {
        accepting = NULL;
        return false;
    }
    c->my_isn = sent_seq;
    segment(c, 0, TCP_ACK, 0);
    accepting = NULL;
    return c->pcb != NULL;
}

// The board closes first, the peer acknowledges and closes too: the board's side is left in
// TIME_WAIT (lwIP sent no data on it, so its FIN is its first data sequence number).
static void close_from_board(peer_conn_t *c) {
    CHECK_EQ(tcp_close(c->pcb), ERR_OK);
    CHECK(sent_flags & TCP_FIN);
    segment(c, 1, TCP_ACK, 0);                  // FIN_WAIT_2
    segment(c, 1, TCP_ACK | TCP_FIN, 0);        // TIME_WAIT
    c->pcb = NULL;
}

// Connections in TIME_WAIT on local port `port`.
static int time_waits(u16_t port) {
    int n = 0;
    for (struct tcp_pcb *p = tcp_tw_pcbs; p; p = p->next)
        n += p->local_port == port;
    return n;
}

// A listener on `port` as the SSH server makes one (with the flag, or without); NULL with *err
// set if bind or listen refused.
static struct tcp_pcb *listener(u16_t port, bool reuse, err_t *err) {
    struct tcp_pcb *pcb = tcp_new_ip_type(IPADDR_TYPE_ANY);
    CHECK(pcb != NULL);
    if (reuse)
        ip_set_option(pcb, SOF_REUSEADDR);
    *err = tcp_bind(pcb, NULL, port);
    if (*err != ERR_OK) {
        tcp_close(pcb);
        return NULL;
    }
    err_t lerr = ERR_OK;
    struct tcp_pcb *l = tcp_listen_with_backlog_and_err(pcb, 3, &lerr);
    if (!l) {
        *err = lerr;
        tcp_close(pcb);
        return NULL;
    }
    tcp_accept(l, on_accept);
    return l;
}

// --- tests ---------------------------------------------------------------------------------------

// Without the flag, as before #903: the old connection's TIME_WAIT holds the port.
TEST(without_the_flag_a_restart_waits_out_time_wait) {
    err_t err;
    struct tcp_pcb *l = listener(2201, false, &err);
    CHECK(l != NULL);
    peer_conn_t c;
    CHECK(connect(&c, 50001, 2201));
    close_from_board(&c);
    CHECK_EQ(time_waits(2201), 1);
    tcp_close(l);                               // the server stops
    CHECK(listener(2201, false, &err) == NULL);
    CHECK_EQ(err, ERR_USE);
}

// With it, as the SSH server now makes its listener: the restart binds at once, and accepts new
// connections; the accepted pcbs (which inherit the flag) send and receive, close into
// TIME_WAIT, and the listener goes on accepting.
TEST(with_the_flag_a_restart_binds_at_once_and_accepts) {
    err_t err;
    struct tcp_pcb *l = listener(2202, true, &err);
    CHECK(l != NULL);
    peer_conn_t c;
    CHECK(connect(&c, 50011, 2202));
    CHECK(ip_get_option(c.pcb, SOF_REUSEADDR));   // inherited
    close_from_board(&c);
    CHECK_EQ(time_waits(2202), 1);
    tcp_close(l);

    l = listener(2202, true, &err);
    CHECK(l != NULL);
    CHECK_EQ(err, ERR_OK);

    peer_conn_t a, b;
    int before = accepts;
    CHECK(connect(&a, 50012, 2202));
    CHECK(connect(&b, 50013, 2202));
    CHECK_EQ(accepts - before, 2);
    got = 0;
    segment(&a, 0, TCP_ACK, 100);
    segment(&b, 0, TCP_ACK, 200);
    CHECK_EQ(got, 300u);
    CHECK_EQ(tcp_write(a.pcb, "hello", 5, TCP_WRITE_FLAG_COPY), ERR_OK);
    CHECK_EQ(tcp_output(a.pcb), ERR_OK);
    CHECK_EQ(sent_seq, a.my_isn + 1);
    close_from_board(&b);
    CHECK_EQ(time_waits(2202), 2);
    peer_conn_t d;
    CHECK(connect(&d, 50014, 2202));
    CHECK_EQ(accepts - before, 3);
    tcp_abort(a.pcb);
    tcp_abort(d.pcb);
    tcp_close(l);
}

// tcp_listen() still allows one listener per address and port: a second one with the flag binds
// but can't listen, and the first goes on accepting.
TEST(a_second_listener_is_still_refused) {
    err_t err;
    struct tcp_pcb *l = listener(2203, true, &err);
    CHECK(l != NULL);
    CHECK(listener(2203, true, &err) == NULL);
    CHECK_EQ(err, ERR_USE);
    peer_conn_t c;
    CHECK(connect(&c, 50021, 2203));
    tcp_abort(c.pcb);
    tcp_close(l);
}

// A SYN from the very address and port of the connection in TIME_WAIT meets that connection, not
// the new listener (lwIP checks TIME_WAIT first): it is answered as lwIP always has, and the new
// listener accepts nothing from it.
TEST(time_wait_still_owns_its_own_address_and_port) {
    err_t err;
    struct tcp_pcb *l = listener(2204, true, &err);
    peer_conn_t c;
    CHECK(connect(&c, 50031, 2204));
    close_from_board(&c);
    tcp_close(l);
    l = listener(2204, true, &err);
    CHECK(l != NULL);
    int before = accepts;
    peer_conn_t again;
    CHECK(!connect(&again, 50031, 2204));
    CHECK_EQ(accepts, before);
    CHECK_EQ(time_waits(2204), 1);
    tcp_close(l);
}

TEST_MAIN(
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

    RUN(without_the_flag_a_restart_waits_out_time_wait);
    RUN(with_the_flag_a_restart_binds_at_once_and_accepts);
    RUN(a_second_listener_is_still_refused);
    RUN(time_wait_still_owns_its_own_address_and_port);)
