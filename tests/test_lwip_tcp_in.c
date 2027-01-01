// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// lwIP's tcp_receive() with src/net/patches/lwip-tcp-in-window.patch: the real lwIP from the SDK
// (init.c and tcp_in.c patched as cmake/lwip_patch.cmake does for the firmware), built with
// config/lwipopts.h. A listener like the SSH server's: each connection held to SOS_TCP_WND_SMALL
// (net/tcpwnd.h), and data taken from the window only when the test says the application has
// read it (tcp_recved), as pico-sshd does from the main loop. Segments go in at ip4_input(), as
// the Wi-Fi driver's frames do. An lwIP assert ends the program (tests/stubs/lwip_host/arch/cc.h).
// Also the segment size, the persist timer and the end of the handshake (the same patch), and
// TCP's window scaling, both ways round, and
// what a session may queue for sending, held to PICO_SSHD_TCP_SND_BUF at accept as pico-sshd
// does, as the peer acknowledges it.

#include <stdbool.h>
#include <string.h>

#include "lwip/inet_chksum.h"
#include "lwip/init.h"
#include "lwip/ip4.h"
#include "lwip/netif.h"
#include "lwip/priv/tcp_priv.h"
#include "lwip/prot/ip4.h"
#include "lwip/prot/tcp.h"
#include "lwip/stats.h"
#include "lwip/sys.h"
#include "lwip/tcp.h"
#include "net/tcpwnd.h"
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

#define WND ((u32_t)SOS_TCP_WND_SMALL)

static struct netif nif;
static ip4_addr_t me, peer;
static u32_t sent_seq;          // the last segment lwIP sent: its sequence number and flags
static u8_t sent_flags;
static u16_t sent_wnd;          // the window it stated, as in the packet
static u8_t sent_opt[40];       // and its options
static size_t sent_nopt;

static err_t nif_output(struct netif *n, struct pbuf *p, const ip4_addr_t *dst) {
    (void)n;
    (void)dst;
    u8_t buf[80] = {0};
    if (pbuf_copy_partial(p, buf, sizeof(buf), 0) >= 40) {
        const struct ip_hdr *ih = (const struct ip_hdr *)buf;
        const struct tcp_hdr *th = (const struct tcp_hdr *)(buf + IPH_HL_BYTES(ih));
        sent_seq = lwip_ntohl(th->seqno);
        sent_flags = (u8_t)TCPH_FLAGS(th);
        sent_wnd = lwip_ntohs(th->wnd);
        sent_nopt = TCPH_HDRLEN_BYTES(th) - 20u;
        memcpy(sent_opt, th + 1, sizeof(sent_opt));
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

// The connection under test, and what its application has seen.
static struct tcp_pcb *conn;
static u32_t got;               // bytes handed to the receive callback
static int closed;              // the peer's FIN reached the application
static int errs;

static err_t on_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err) {
    (void)arg;
    (void)pcb;
    (void)err;
    if (!p) {
        closed++;
        return ERR_OK;
    }
    got += p->tot_len;          // kept in the window until the test reads it (read())
    pbuf_free(p);
    return ERR_OK;
}

static void on_err(void *arg, err_t e) {
    (void)arg;
    (void)e;
    errs++;
    conn = NULL;
}

static err_t on_accept(void *arg, struct tcp_pcb *pcb, err_t err) {
    (void)arg;
    (void)err;
    tcpwnd_hold(pcb, SOS_TCP_WND_SMALL);       // as the SSH server does at accept
#if PICO_SSHD_TCP_SND_BUF < TCP_SND_BUF
    pcb->snd_buf = PICO_SSHD_TCP_SND_BUF;       // likewise (src/ssh/pico-sshd/server.c)
#endif
    tcp_recv(pcb, on_recv);
    tcp_err(pcb, on_err);
    tcp_nagle_disable(pcb);                     // as the SSH server does: each write goes out
    conn = pcb;
    return ERR_OK;
}

static u16_t peer_port = 40000;
static u16_t my_port = 22;
static int peer_scale = -1;     // the window scaling option in the peer's SYN; -1: none
static u32_t isn, my_isn;       // the peer's and lwIP's initial sequence numbers
static u32_t acked;             // how much of lwIP's data the peer's segments acknowledge

// One segment from the peer, `len` bytes of data at `off` past the first data byte.
// It offers a window of `wnd`, and carries an MSS option of `mss` unless that is 0.
static void segment_with(u32_t off, u8_t flags, u16_t len, u16_t wnd, u16_t mss) {
    bool scaling = (flags & TCP_SYN) && peer_scale >= 0;
    u16_t opt = (u16_t)((mss ? 4 : 0) + (scaling ? 4 : 0));
    u16_t tot = (u16_t)(40 + opt + len);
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
    th->src = lwip_htons(peer_port);
    th->dest = lwip_htons(my_port);
    th->seqno = lwip_htonl(isn + 1 + off - ((flags & TCP_SYN) ? 1 : 0));
    th->ackno = lwip_htonl((flags & TCP_ACK) ? my_isn + 1 + acked : 0);
    TCPH_HDRLEN_FLAGS_SET(th, 5 + opt / 4, flags);
    u8_t *o = pkt + 40;
    if (mss) {
        o[0] = 2;               // MSS
        o[1] = 4;
        o[2] = (u8_t)(mss >> 8);
        o[3] = (u8_t)(mss & 0xff);
        o += 4;
    }
    if (scaling) {
        o[0] = 1;               // one byte of padding
        o[1] = 3;               // window scaling
        o[2] = 3;
        o[3] = (u8_t)peer_scale;
    }
    th->wnd = lwip_htons(wnd);
    struct pbuf *seg = pbuf_alloc(PBUF_RAW, (u16_t)(tot - 20), PBUF_RAM);
    th->chksum = 0;
    pbuf_take(seg, pkt + 20, (u16_t)(tot - 20));
    th->chksum = ip_chksum_pseudo(seg, IP_PROTO_TCP, (u16_t)(tot - 20), &peer, &me);
    pbuf_free(seg);
    struct pbuf *p = pbuf_alloc(PBUF_RAW, tot, PBUF_POOL);  // as the Wi-Fi driver takes a frame
    CHECK(p != NULL);
    if (!p)
        return;
    pbuf_take(p, pkt, tot);
    ip4_input(p, &nif);
}
// The same with an open window. A SYN carries an MSS option of TCP_MSS, as a client's does.
static void segment(u32_t off, u8_t flags, u16_t len) {
    segment_with(off, flags, len, 65535, (flags & TCP_SYN) ? TCP_MSS : 0);
}

// The SYN of a new connection to port 22, and lwIP's answer.
static void open_syn(void) {
    peer_port++;
    isn = 1000u * peer_port;
    conn = NULL;
    got = acked = 0;
    closed = errs = 0;
    segment(0, TCP_SYN, 0);
    CHECK(sent_flags & TCP_SYN);
    my_isn = sent_seq;
}

// A new connection to port 22, accepted and held to WND; nothing read yet. The peer's last
// handshake segment offers a window of `wnd`.
static void connect_offering(u16_t wnd) {
    open_syn();
    segment_with(0, TCP_ACK, 0, wnd, 0);
    CHECK(conn != NULL);
    if (conn)
        CHECK_EQ(conn->rcv_wnd, WND);
}
static void connect(void) {
    connect_offering(65535);
}

// `len` bytes from `off` on, in full-sized segments.
static void stream(u32_t off, u32_t len) {
    while (len) {
        u16_t n = len > TCP_MSS ? (u16_t)TCP_MSS : (u16_t)len;
        segment(off, TCP_ACK, n);
        off += n;
        len -= n;
    }
}

// The application takes what it was given, as the SSH server does from the main loop.
static void read_all(u32_t n) {
    tcp_recved(conn, (u16_t)n);
}

static void done(void) {
    if (conn)
        tcp_abort(conn);
    conn = NULL;
}

// The first segment to arrive out of order runs past the window's right edge; the gap before it
// is then filled while the application has read nothing. lwIP queues that first segment trimmed
// to the window, so filling the gap takes exactly the window, and the rest comes again later.
TEST(an_out_of_order_segment_past_the_window_is_trimmed_to_it) {
    connect();
    segment(WND - 1, TCP_ACK, TCP_MSS);         // starts on the window's last byte
    CHECK(conn->ooseq != NULL);
    stream(0, WND - 1);                         // the gap, nothing read meanwhile
    CHECK(conn != NULL && errs == 0);
    CHECK_EQ(got, WND);                         // the gap and the queued byte: the whole window
    CHECK_EQ(conn->rcv_wnd, 0u);
    CHECK(conn->ooseq == NULL);
    read_all(got);
    CHECK_EQ(conn->rcv_wnd, WND);
    segment(WND, TCP_ACK, TCP_MSS - 1);         // the trimmed part, sent again
    CHECK_EQ(got, WND + TCP_MSS - 1);
    done();
}

// A FIN that arrived out of order on the window's last sequence number, then in-order data that
// fills the window to it. The FIN stays queued until there is window for it, then closes.
TEST(an_out_of_order_fin_on_the_windows_edge_waits_for_window) {
    connect();
    segment(WND - 1, TCP_ACK | TCP_FIN, 0);
    CHECK(conn->ooseq != NULL);
    stream(0, WND);                             // the window, nothing read meanwhile
    CHECK(conn != NULL && errs == 0);
    CHECK_EQ(got + conn->rcv_wnd, WND);         // the window is used exactly, never more
    read_all(got);
    CHECK(conn != NULL && errs == 0);
    done();
}

// The same two, but on the window that remains after the application has read part of it: what
// matters is the edge of the window as it is when the segment arrives.
TEST(the_window_edge_counts_where_it_is_after_partial_reads) {
    connect();
    stream(0, 3 * TCP_MSS);
    read_all(TCP_MSS);                          // a third taken: the edge moves on by one MSS
    u32_t edge = WND + TCP_MSS;
    segment(edge - 1, TCP_ACK, TCP_MSS);
    stream(3 * TCP_MSS, edge - 1 - 3 * TCP_MSS);
    CHECK(conn != NULL && errs == 0);
    CHECK_EQ(got, edge);
    CHECK_EQ(conn->rcv_wnd, 0u);
    done();

    connect();
    stream(0, 2 * TCP_MSS);
    read_all(2 * TCP_MSS);
    edge = WND + 2 * TCP_MSS;
    segment(edge - 1, TCP_ACK | TCP_FIN, 0);
    stream(2 * TCP_MSS, edge - 2 * TCP_MSS);
    CHECK(conn != NULL && errs == 0);
    CHECK(got <= edge && got + conn->rcv_wnd <= WND + 2 * TCP_MSS);
    done();
}

// Data in order with the application keeping up: nothing queued, nothing trimmed.
TEST(in_order_data_read_as_it_comes_is_untouched) {
    connect();
    for (int i = 0; i < 20; i++) {
        stream((u32_t)i * TCP_MSS, TCP_MSS);
        read_all(TCP_MSS);
    }
    CHECK_EQ(got, 20u * TCP_MSS);
    CHECK_EQ(conn->rcv_wnd, WND);
    segment(20u * TCP_MSS, TCP_ACK | TCP_FIN, 0);
    CHECK_EQ(closed, 1);
    done();
}

#define SND_CAP ((u32_t)PICO_SSHD_TCP_SND_BUF)
// What a queued segment takes from the heap besides its data: 80 bytes on the board (the sums in
// config/lwipopts.h), 88 here, where a pbuf's pointers are 8 bytes.
#define SEG_HEAP 88u

// Queue as much as the connection takes, in pieces of at most `piece` bytes, and send it.
static u32_t fill(u16_t piece) {
    static u8_t data[TCP_MSS];
    u32_t n = 0;
    while (tcp_sndbuf(conn) > 0) {
        u16_t room = tcp_sndbuf(conn);
        u16_t len = room < piece ? room : piece;
        if (tcp_write(conn, data, len, TCP_WRITE_FLAG_COPY) != ERR_OK)
            break;
        n += len;
    }
    CHECK_EQ(tcp_write(conn, data, 1, TCP_WRITE_FLAG_COPY), ERR_MEM);
    tcp_output(conn);
    return n;
}

// The peer acknowledges `n` more bytes of what lwIP sent.
static void ack(u32_t n) {
    acked += n;
    segment(0, TCP_ACK, 0);
}

TEST(a_session_queues_at_most_its_send_buffer_however_it_is_acked) {
    CHECK(SND_CAP < TCP_SND_BUF);
    connect();
    CHECK_EQ(tcp_sndbuf(conn), SND_CAP);       // the handshake's ACK gave nothing back
    CHECK_EQ(conn->mss, TCP_MSS);
    mem_size_t heap = lwip_stats.mem.used;
    CHECK_EQ(fill(TCP_MSS), SND_CAP);
    u32_t queued = (u32_t)(lwip_stats.mem.used - heap);
    CHECK(queued >= SND_CAP);
    CHECK(queued <= SND_CAP + (SND_CAP / TCP_MSS) * SEG_HEAP);
    ack(TCP_MSS);                               // one segment acknowledged: one segment's room
    CHECK_EQ(tcp_sndbuf(conn), TCP_MSS);
    CHECK_EQ(fill(TCP_MSS), TCP_MSS);
    u32_t sent = SND_CAP + TCP_MSS;
    ack(sent - acked);                          // everything: back to the cap, never above it
    CHECK_EQ(tcp_sndbuf(conn), SND_CAP);
    CHECK_EQ(tcp_sndqueuelen(conn), 0);
    CHECK_EQ(lwip_stats.mem.used, heap);
    for (int round = 0; round < 20; round++) {  // partial acks, in odd sizes
        sent += fill(500);
        ack((sent - acked) / 2 + 7);
        CHECK(tcp_sndbuf(conn) + (sent - acked) <= SND_CAP);    // part-acked segments wait
        CHECK(conn != NULL && errs == 0);
    }
    ack(sent - acked);
    CHECK_EQ(tcp_sndbuf(conn), SND_CAP);
    CHECK_EQ(lwip_stats.mem.used, heap);
    done();
}

// lwIP's TCP timer, n times.
static void ticks(unsigned n) {
    while (n--)
        tcp_tmr();
}

static void queue(u16_t len) {
    static u8_t data[TCP_MSS];
    CHECK_EQ(tcp_write(conn, data, len, TCP_WRITE_FLAG_COPY), ERR_OK);
    tcp_output(conn);
}

// The segment size is the handshake's: an MSS option on a later segment changes nothing, and what
// waits to be sent goes out as it was queued.
TEST(the_segment_size_stays_as_the_handshake_agreed) {
    connect_offering(20);
    queue(31);                                  // more than the window: it waits
    CHECK(conn->unsent != NULL && conn->unsent->len == 31);
    segment_with(0, TCP_ACK, 0, 20, 10);
    CHECK_EQ(conn->mss, TCP_MSS);
    segment_with(0x40000000u, TCP_ACK, 0, 20, 700);
    CHECK_EQ(conn->mss, TCP_MSS);
    ticks(8);                                   // the persist timer sends the window's worth
    CHECK(conn != NULL && errs == 0);
    CHECK(conn->unacked != NULL && conn->unacked->len == 20);
    CHECK(conn->unsent != NULL && conn->unsent->len == 11);
    done();

    connect_offering(0);                        // and writes that join what waits
    queue(31);
    segment_with(0, TCP_ACK | TCP_PSH, 21, 0, 536);
    CHECK_EQ(conn->mss, TCP_MSS);
    queue(1000);
    segment_with(21, TCP_ACK | TCP_PSH, 100, 0, 536);
    CHECK_EQ(conn->mss, TCP_MSS);
    queue(200);
    segment_with(121, TCP_ACK, 0, 65535, 0);    // the window opens: all of it goes out
    CHECK(conn != NULL && errs == 0);
    CHECK(conn->unsent == NULL && conn->unacked != NULL);
    ack(1231);
    CHECK(conn->unacked == NULL);
    CHECK_EQ(tcp_sndbuf(conn), SND_CAP);
    done();
}

// A SYN's own option still counts.
TEST(the_syn_sets_the_segment_size) {
    peer_port++;
    isn = 1000u * peer_port;
    conn = NULL;
    acked = 0;
    errs = 0;
    segment_with(0, TCP_SYN, 0, 65535, 700);
    my_isn = sent_seq;
    segment(0, TCP_ACK, 0);
    CHECK(conn != NULL);
    if (conn)
        CHECK_EQ(conn->mss, 700);
    done();
}

// A SYN that comes again leaves the size as the first one and the interface's MTU set it.
TEST(a_repeated_syn_keeps_the_segment_size) {
    nif.mtu = 1420;
    open_syn();
    segment(0, TCP_SYN, 0);
    segment(0, TCP_ACK, 0);
    CHECK(conn != NULL);
    if (conn)
        CHECK_EQ(conn->mss, 1420 - 40);
    nif.mtu = 1500;
    done();
}

// tcp_write() cuts segments to half the largest window the peer has offered. When that is less
// than what waits already, the segment that waits is left as it is and the data goes into new ones.
TEST(a_waiting_segment_longer_than_new_ones_takes_no_more) {
    static const u16_t waiting[] = { 21, 31 };      // more than the window of 20: it waits
    for (unsigned i = 0; i < 2; i++) {
        peer_port++;
        isn = 1000u * peer_port;
        conn = NULL;
        acked = 0;
        errs = 0;
        segment_with(0, TCP_SYN, 0, 0, TCP_MSS);
        my_isn = sent_seq;
        segment_with(0, TCP_ACK, 0, 0, 0);
        CHECK(conn != NULL);
        if (!conn)
            return;
        static const u8_t data[31];                 // more to come: room is kept behind it
        CHECK_EQ(tcp_write(conn, data, waiting[i], TCP_WRITE_FLAG_COPY | TCP_WRITE_FLAG_MORE),
                 ERR_OK);
        tcp_output(conn);
        CHECK(conn->unsent_oversize > 0);
        segment_with(0, TCP_ACK, 0, 20, 0);
        CHECK(conn->unsent != NULL && conn->unsent->len == waiting[i]);
        queue(35);
        u32_t n = 0;
        for (const struct tcp_seg *s = conn->unsent; s; s = s->next) {
            CHECK(s->len <= (s == conn->unsent ? waiting[i] : 10));
            n += s->len;
        }
        CHECK_EQ(n, waiting[i] + 35u);
        segment(0, TCP_ACK, 0);                     // an open window: all of it goes out
        CHECK(conn != NULL && errs == 0);
        CHECK(conn->unsent == NULL);
        ack(waiting[i] + 35u);
        CHECK(conn->unacked == NULL);
        CHECK_EQ(tcp_sndbuf(conn), SND_CAP);
        done();
    }
}

// Everything queued is acknowledged while the window is closed: the persist timer stops, and
// starts again with the next data.
TEST(the_persist_timer_stops_when_nothing_waits) {
    connect_offering(30);
    queue(31);
    CHECK_EQ(conn->persist_backoff, 1);
    ticks(8);                                   // 30 bytes sent, one waits
    CHECK(conn->unsent != NULL && conn->unsent->len == 1);
    acked = 30;
    segment_with(0, TCP_ACK, 0, 0, 0);
    CHECK_EQ(conn->persist_backoff, 1);
    ticks(8);                                   // the window probe takes the last byte along
    acked = 31;
    segment_with(0, TCP_ACK, 0, 0, 0);
    CHECK(conn->unsent == NULL && conn->unacked == NULL);
    CHECK_EQ(conn->persist_backoff, 0);
    ticks(40);
    CHECK(conn != NULL && errs == 0);
    queue(5);
    CHECK_EQ(conn->persist_backoff, 1);
    segment_with(0, TCP_ACK, 0, 1000, 0);       // the window opens
    CHECK(conn->unsent == NULL && conn->unacked != NULL);
    ack(5);
    CHECK(conn->unacked == NULL);
    done();
}

// The ACK that ends the handshake counts only with a sequence number in the window.
TEST(a_handshake_ends_with_a_segment_in_the_window) {
    open_syn();
    segment(0x40000000u, TCP_ACK, 0);
    CHECK(conn == NULL);
    segment(0x40000000u, TCP_ACK, 10);
    CHECK(conn == NULL);
    segment(0, TCP_ACK, 10);
    CHECK(conn != NULL);
    CHECK_EQ(got, 10u);
    done();
}

// The shift in the window scaling option of the last segment lwIP sent, or -1 without one.
static int sent_scale(void) {
    for (size_t i = 0; i + 2 < sent_nopt && sent_opt[i];) {
        if (sent_opt[i] == 1) {
            i++;
            continue;
        }
        if (sent_opt[i] == 3)
            return sent_opt[i + 2];
        if (sent_opt[i + 1] < 2)
            break;
        i += sent_opt[i + 1];
    }
    return -1;
}

// A connection from us to port 80, held to `hold` right after tcp_connect() as src/tls/tls.c does,
// and the peer's SYN-ACK with the option `scale` (-1: without one).
static void connect_out(u32_t hold, int scale) {
    isn = 7000;
    acked = 0;
    got = 0;
    errs = 0;
    conn = tcp_new();
    CHECK(conn != NULL);
    if (!conn)
        return;
    tcp_recv(conn, on_recv);
    tcp_err(conn, on_err);
    ip_addr_t to = peer;
    CHECK_EQ(tcp_connect(conn, &to, 80, NULL), ERR_OK);
    tcpwnd_hold(conn, hold);
    CHECK_EQ(sent_flags, TCP_SYN);
    CHECK_EQ(sent_scale(), 0);              // offered by every connection of ours
    CHECK_EQ(sent_wnd, TCP_WND);
    my_isn = sent_seq;
    u16_t was = peer_port;
    my_port = conn->local_port;
    peer_port = 80;
    peer_scale = scale;
    segment_with(0, TCP_SYN | TCP_ACK, 0, 65535, TCP_MSS);
    peer_scale = -1;
    CHECK(conn != NULL && conn->state == ESTABLISHED);
    CHECK_EQ(sent_wnd, hold);               // the ACK behind the handshake
    segment_with(0, TCP_ACK, 0, 288, 0);
    if (conn) {
        CHECK_EQ(conn->snd_wnd, scale > 0 ? 65535u : 288u);     // 288 << 9 is more than 64 KB
        CHECK_EQ(conn->rcv_wnd, hold);
    }
    // A full window comes in and none of it is read, then all of it is.
    stream(0, hold);
    CHECK_EQ(got, hold);
    if (conn) {
        CHECK_EQ(conn->rcv_wnd, 0u);
        read_all(hold);
        CHECK_EQ(conn->rcv_wnd, hold);
        CHECK_EQ(sent_wnd, hold);
        // Closed the way src/tls/tls.c does: a FIN, not the RST of a window that isn't whole.
        tcpwnd_give_back(conn, hold);
        CHECK_EQ(tcp_close(conn), ERR_OK);
        CHECK(sent_flags & TCP_FIN);
        CHECK(!(sent_flags & TCP_RST));
    }
    done();
    peer_port = was;
    my_port = 22;
}

// Servers that agree and servers that don't know the option, for fetch's window and the small one.
// lwIP as released stops on an assert at a held connection whose peer agrees.
TEST(our_connections_offer_scaling_and_keep_their_window) {
    connect_out(TCP_WND, 9);
    connect_out(SOS_TCP_WND_SMALL, 9);
    connect_out(TCP_WND, -1);
    connect_out(SOS_TCP_WND_SMALL, -1);
    connect_out(SOS_TCP_WND_SMALL, 0);
}

// Who connects to us with the option gets it back; who doesn't is answered without it. Our own
// window is the same either way, and not scaled in the SYN-ACK.
TEST(those_who_connect_get_scaling_only_if_they_offer_it) {
    peer_scale = 5;
    open_syn();
    CHECK_EQ(sent_scale(), 0);
    CHECK_EQ(sent_wnd, TCP_WND);
    segment(0, TCP_SYN, 0);                     // the same SYN again
    peer_scale = -1;
    segment_with(0, TCP_ACK, 0, 1000, 0);
    CHECK(conn != NULL);
    if (conn) {
        CHECK_EQ(conn->snd_wnd, 1000u << 5);
        CHECK_EQ(conn->rcv_wnd, WND);
        CHECK_EQ(conn->mss, TCP_MSS);
        CHECK_EQ(fill(TCP_MSS), SND_CAP);       // what we queue doesn't grow with it
    }
    stream(0, WND);
    CHECK_EQ(got, WND);
    done();

    open_syn();
    CHECK_EQ(sent_scale(), -1);
    segment_with(0, TCP_ACK, 0, 1000, 0);
    CHECK(conn != NULL);
    if (conn)
        CHECK_EQ(conn->snd_wnd, 1000u);
    done();
}

// Whatever shift a peer names and whatever window it then states, it counts as 64 KB at most: lwIP's
// persist timer takes it as 16 bits, and would see 65536 as 0. Then it closes, and opens again.
TEST(a_peers_scaled_window_fits_in_16_bits) {
    static const struct { int scale; u16_t wnd; u32_t want; } c[] = {
        {0, 65535, 65535}, {7, 511, 65408}, {7, 512, 65535}, {7, 1024, 65535}, {14, 4, 65535}, {14, 3, 49152},
        {14, 65535, 65535}, {15, 1, 16384}, {255, 1, 16384}, {255, 65535, 65535},     // above 14 is 14
    };
    for (size_t i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
        peer_scale = c[i].scale;
        open_syn();
        peer_scale = -1;
        segment_with(0, TCP_ACK, 0, c[i].wnd, 0);
        CHECK(conn != NULL);
        if (!conn)
            continue;
        CHECK_EQ(conn->snd_wnd, c[i].want);
        CHECK_EQ(conn->snd_wnd_max, 65535u);    // the SYN's
        segment_with(0, TCP_ACK, 1, c[i].wnd, 0);
        segment_with(1, TCP_ACK, 0, 0, 0);      // closed: only a newer segment can say so
        CHECK_EQ(conn->snd_wnd, 0u);
        CHECK_EQ(tcp_write(conn, "x", 1, TCP_WRITE_FLAG_COPY), ERR_OK);
        tcp_output(conn);
        CHECK(conn->persist_backoff > 0);       // it waits, and asks
        segment_with(1, TCP_ACK, 0, c[i].wnd, 0);
        CHECK_EQ(conn->snd_wnd, c[i].want);
        CHECK_EQ(conn->persist_backoff, 0);
        CHECK(conn->unsent == NULL);            // sent
        done();
    }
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
    struct tcp_pcb *l = tcp_new();
    tcp_bind(l, IP_ANY_TYPE, 22);
    l = tcp_listen_with_backlog(l, 3);
    tcp_accept(l, on_accept);

    RUN(an_out_of_order_segment_past_the_window_is_trimmed_to_it);
    RUN(an_out_of_order_fin_on_the_windows_edge_waits_for_window);
    RUN(the_window_edge_counts_where_it_is_after_partial_reads);
    RUN(in_order_data_read_as_it_comes_is_untouched);
    RUN(a_session_queues_at_most_its_send_buffer_however_it_is_acked);
    RUN(the_segment_size_stays_as_the_handshake_agreed);
    RUN(the_syn_sets_the_segment_size);
    RUN(a_repeated_syn_keeps_the_segment_size);
    RUN(a_waiting_segment_longer_than_new_ones_takes_no_more);
    RUN(the_persist_timer_stops_when_nothing_waits);
    RUN(a_handshake_ends_with_a_segment_in_the_window);
    RUN(our_connections_offer_scaling_and_keep_their_window);
    RUN(those_who_connect_get_scaling_only_if_they_offer_it);
    RUN(a_peers_scaled_window_fits_in_16_bits);)
