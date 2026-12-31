// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/tls/tls.c itself, with the firmware's wolfSSL, over a TCP connection made up here, against
// an OpenSSL server (tls_yield_server.c). What it is for: TLS_CLEAR, the state before the handshake
// for STARTTLS (tls_opts_t.clear_first, docs/design/email.md §10.2). The clear calls work there and
// nowhere else, the ordinary ones don't; anything the server sent after agreeing ends the
// connection, whether it came before tls_start_tls() or after; the certificate is checked as on
// any connection; the deadline and the memory reserve hold while in the clear.
//
// Ordinary TLS and plain connections go through the same file, so each has a test too.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/ssl.h>

#include "lwip/dns.h"
#include "lwip/tcp.h"
#include "pico/cyw43_arch.h"
#include "pico/time.h"
#include "core/board.h"
#include "core/cryptoheap.h"
#include "core/heap.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "core/loopwake.h"
#include "proto/starttls.h"
#include "net/resolve.h"
#include "net/route_out.h"
#include "net/wg.h"
#include "time/timesync.h"
#include "tls/certstore.h"
#include "tls/tls.h"
#include "tls/trust.h"
#include "tls_yield_server.h"

#include "test.h"

// --- the board around it ------------------------------------------------------------------------

static uint64_t now_us = 1000000;
static int lock;
static unsigned opening;                // heap_reserve_opening()'s last
static yield_cert_t anchor;
static WOLFSSL_CTX *last_ctx;            // the last connection's, as tls_trust_load() saw it
static const char *roots_unused;        // why the card's approved roots aren't used
static bool no_roots;                   // the card has no approved roots (tls/trust.h)
static int load_fails;
static bool roots_undated;              // the root has expired by the clock

uint64_t time_us_64(void) { return now_us; }
void cyw43_arch_lwip_begin(void) { lock++; }
void cyw43_arch_lwip_end(void) { CHECK(lock > 0); lock--; }
static unsigned wakes;
static uint32_t pass = 1;               // the main loop's
uint32_t loop_pass_now(void) { return pass; }
void loop_wake(uint32_t classes) { CHECK_EQ(classes, WAKE_NET); wakes++; }
void loop_due(uint64_t at_us) { (void)at_us; }
bool board_radio_ok(void) { return true; }
static bool clock_set = true;
bool timesync_clock_set(void) { return clock_set; }
size_t heap_free(void) { return 300000; }
size_t heap_largest_free(void) { return 200000; }
void heap_reserve_opening(unsigned n) { opening = n; }
int64_t cryptoheap_in_use(void) { return 0; }
static uint32_t refused;                // allocations of wolfSSL's that failed
uint32_t cryptoheap_refused(void) { return refused; }
static unsigned allocs, fail_at;        // the fail_at-th from here on fails, once; 0: none
static bool refuse(void) {
    bool no = fail_at && ++allocs == fail_at;
    refused += no;
    return no;
}
static void *w_malloc(size_t n) { return refuse() ? NULL : malloc(n); }
static void w_free(void *p) { free(p); }
static void *w_realloc(void *p, size_t n) { return refuse() ? NULL : realloc(p, n); }
cryptoheap_watch_fn cryptoheap_watch(cryptoheap_watch_fn fn) { (void)fn; return NULL; }
void log_msg(int priority, const char *fmt, ...) { (void)priority; (void)fmt; }
void *heap_alloc(heap_tag_t tag, size_t n) { (void)tag; return malloc(n); }
void *heap_zalloc(heap_tag_t tag, size_t n) { (void)tag; return calloc(1, n); }
void *heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n) { (void)tag; (void)cls; return calloc(1, n); }
void heap_release(heap_tag_t tag, void *p) { (void)tag; free(p); }

bool tls_root_undated(int r) { return r == ASN_AFTER_DATE_E || r == ASN_BEFORE_DATE_E; }
int tls_trust_load(WOLFSSL_CTX *ctx, const uint8_t *extra, size_t extra_len, bool dates_ok,
                   const char **what, const char **unused, bool *undated) {
    last_ctx = ctx;
    *undated = roots_undated && !dates_ok;
    *unused = roots_unused;
    (void)extra;
    (void)extra_len;
    (void)what;
    if (roots_undated)                      // as trust.c: the one root has expired, unless that is waived
        no_roots = !dates_ok;
    if (load_fails) {                       // no built-in root at all is in its dates
        *undated = load_fails == ASN_AFTER_DATE_E || load_fails == ASN_BEFORE_DATE_E;
        return load_fails;
    }
    if (no_roots)
        return WOLFSSL_SUCCESS;
    static unsigned char der[4096];
    int n = yield_cert_der(anchor, der, sizeof(der));
    return wolfSSL_CTX_load_verify_buffer(ctx, der, n, WOLFSSL_FILETYPE_ASN1);
}

err_t net_resolve(const char *name, ip_addr_t *addr, dns_found_callback found, void *arg) {
    (void)name;
    (void)found;
    (void)arg;
    addr->addr = 0x0100007f;
    return ERR_OK;
}
static int over_wifi;                       // lookups that went over Wi-Fi
err_t net_resolve_wifi(const char *name, ip_addr_t *addr, dns_found_callback found, void *arg) {
    over_wifi++;
    return net_resolve(name, addr, found, arg);
}
const char *net_resolve_refused(void) { return ""; }
bool wg_covers(const ip_addr_t *a) { (void)a; return false; }
static bool no_route;
bool route_out_reaches(const ip_addr_t *a) { (void)a; CHECK(lock > 0); return !no_route; }
static struct netif *wifi = (struct netif *)&wifi;
static const struct netif *tied;
struct netif *route_out_wifi(void) { CHECK(lock > 0); return wifi; }
void tcp_bind_netif(struct tcp_pcb *pcb, const struct netif *n) { (void)pcb; CHECK(lock > 0); tied = n; }
size_t certstore_setup_cost(void) { return 0; }

// --- the TCP connections: `tcp` is the one in use ------------------------------------------------

static struct {
    struct tcp_pcb pcb;
    bool used, closed;
    void *arg;
    tcp_recv_fn recv;
    tcp_err_fn err;
    tcp_connected_fn connected;
    char out[65536];                    // what the client wrote, and how much the server has had
    size_t out_len, out_taken;
    tcpwnd_size_t wnd_at_close;
} tcps[3], *cur = tcps;
#define tcp (*cur)
static void at(const struct tcp_pcb *p) {
    for (int i = 0; i < 3; i++)
        if (p == &tcps[i].pcb)
            cur = &tcps[i];
}

#define LOCKED() CHECK(lock > 0)
struct tcp_pcb *tcp_new_ip_type(u8_t type) {
    (void)type;
    LOCKED();
    cur = tcps;
    while (cur < &tcps[2] && cur->used && !cur->closed)
        cur++;
    memset(&tcp, 0, sizeof(tcp));
    tcp.used = true;
    tcp.pcb.rcv_wnd = TCP_WND;
    return &tcp.pcb;
}
void tcp_arg(struct tcp_pcb *p, void *arg) { at(p); LOCKED(); tcp.arg = arg; }
void tcp_recv(struct tcp_pcb *p, tcp_recv_fn f) { at(p); LOCKED(); tcp.recv = f; }
void tcp_sent(struct tcp_pcb *p, tcp_sent_fn f) { at(p); (void)f; LOCKED(); }
void tcp_err(struct tcp_pcb *p, tcp_err_fn f) { at(p); LOCKED(); tcp.err = f; }
void tcp_nagle_disable(struct tcp_pcb *p) { at(p); LOCKED(); }
void tcp_recved(struct tcp_pcb *p, u16_t len) { LOCKED(); p->rcv_wnd = (tcpwnd_size_t)(p->rcv_wnd + len); }
u16_t tcp_sndbuf(const struct tcp_pcb *p) { at(p); LOCKED(); return TCP_SND_BUF; }
err_t tcp_output(struct tcp_pcb *p) { at(p); LOCKED(); return ERR_OK; }
void tcp_abort(struct tcp_pcb *p) { at(p); LOCKED(); tcp.closed = true; }
err_t tcp_close(struct tcp_pcb *p) {
    at(p);
    LOCKED();
    tcp.closed = true;
    tcp.wnd_at_close = p->rcv_wnd;
    return ERR_OK;
}
err_t tcp_connect(struct tcp_pcb *p, const ip_addr_t *a, u16_t port, tcp_connected_fn f) {
    at(p);
    (void)a;
    (void)port;
    LOCKED();
    tcp.connected = f;
    return ERR_OK;
}
err_t tcp_write(struct tcp_pcb *p, const void *data, u16_t len, u8_t flags) {
    at(p);
    LOCKED();
    CHECK(flags & TCP_WRITE_FLAG_COPY);
    CHECK(tcp.out_len + len <= sizeof(tcp.out));
    memcpy(tcp.out + tcp.out_len, data, len);
    tcp.out_len += len;
    return ERR_OK;
}
u8_t pbuf_free(struct pbuf *p) { (void)p; return 1; }

// The server's bytes arrive (in pieces that fit a pbuf).
static void arrive(const void *data, size_t n) {
    const char *d = data;
    while (n) {
        size_t k = n < 1000 ? n : 1000;
        struct pbuf p = {.payload = (void *)(uintptr_t)d, .len = (u16_t)k, .tot_len = (u16_t)k};
        CHECK(tcp.pcb.rcv_wnd >= k);
        tcp.pcb.rcv_wnd = (tcpwnd_size_t)(tcp.pcb.rcv_wnd - k);
        CHECK_EQ(tcp.recv(tcp.arg, &tcp.pcb, &p, ERR_OK), ERR_OK);
        d += k;
        n -= k;
    }
}
static void say(const char *text) { arrive(text, strlen(text)); }
static void fin(void) { tcp.recv(tcp.arg, &tcp.pcb, NULL, ERR_OK); }
static void reset(void) {              // lwIP has freed the pcb: nothing is left to close
    tcp.closed = true;
    tcp.err(tcp.arg, ERR_RST);
}

// --- helpers -------------------------------------------------------------------------------------

static const yield_cert_t chain[] = {Y_LEAF, Y_INTER2, Y_INTER1};
static yield_server_t *srv;

static tls_conn_t *open_clear(const char *host) {
    tls_opts_t o = {.clear_first = true};
    tls_conn_t *c = tls_open_ex(host, 587, &o, 20000, TLS_USER);
    CHECK(c != NULL);
    CHECK_EQ(tls_poll(c), TLS_CONNECTING);
    tcp.connected(tcp.arg, &tcp.pcb, ERR_OK);
    CHECK_EQ(tls_poll(c), TLS_CLEAR);
    return c;
}

// Once around: what each side wrote reaches the other.
static void pump(void) {
    static char buf[16384];
    if (tcp.out_taken < tcp.out_len) {
        yield_server_give(srv, tcp.out + tcp.out_taken, (int)(tcp.out_len - tcp.out_taken));
        tcp.out_taken = tcp.out_len;
    }
    yield_server_step(srv);
    int room = tcp.pcb.rcv_wnd < 4000 ? (int)tcp.pcb.rcv_wnd : 4000;
    int n = room ? yield_server_take(srv, buf, room) : 0;
    if (n > 0)
        arrive(buf, (size_t)n);
}

static tls_state_t handshake(tls_conn_t *c) {
    tls_state_t st = tls_poll(c);
    for (int i = 0; i < 200 && st == TLS_HANDSHAKE; i++) {
        pass++;
        pump();
        st = tls_poll(c);
    }
    return st;
}

static void close_it(tls_conn_t *c) {
    tls_close(c);
    CHECK_EQ(lock, 0);
    CHECK_EQ(opening, 0);
    CHECK(!tcp.used || tcp.closed || !tcp.arg);
    if (srv)
        yield_server_free(srv);
    srv = NULL;
}

// Everything that arrived was given back to the window (else lwIP resets instead of closing).
static void close_whole(tls_conn_t *c) {
    close_it(c);
    CHECK_EQ(tcp.wnd_at_close, TCP_WND);
}

static void works(tls_conn_t *c) {
    char buf[32];
    CHECK_EQ(tls_write(c, "ping", 4), 4);
    yield_server_give(srv, tcp.out + tcp.out_taken, (int)(tcp.out_len - tcp.out_taken));
    tcp.out_taken = tcp.out_len;
    CHECK_EQ(yield_server_recv(srv, buf, sizeof(buf)), 4);
    CHECK_EQ(yield_server_send(srv, "pong"), 4);
    static char rec[4096];
    int n;
    while ((n = yield_server_take(srv, rec, sizeof(rec))) > 0)
        arrive(rec, (size_t)n);
    n = 0;
    for (int i = 0; i < 10 && n == 0; i++, pass++)
        n = tls_read(c, buf, sizeof(buf));
    CHECK_EQ(n, 4);
    CHECK(!memcmp(buf, "pong", 4));
}

static int clear_rd(void *ctx, uint8_t *buf, size_t cap) { return tls_clear_read(ctx, buf, cap); }
static int clear_wr(void *ctx, const uint8_t *buf, size_t n) { return tls_clear_write(ctx, buf, n); }

// The clear part as the board runs it (mail/starttls.c), up to the server's agreement.
static void agree(tls_conn_t *c) {
    static starttls_t s;
    mail_io_t io = {clear_rd, clear_wr, c};
    starttls_start(&s, &io);
    say("220 mx.example ESMTP\r\n");
    CHECK_EQ(starttls_step(&s), STARTTLS_EHLO);
    say("250-mx.example\r\n250 STARTTLS\r\n");
    CHECK_EQ(starttls_step(&s), STARTTLS_ASKED);
    say("220 go\r\n");
    CHECK_EQ(starttls_step(&s), STARTTLS_GO);
    static const char want[] = "EHLO [127.0.0.1]\r\nSTARTTLS\r\n";
    CHECK_EQ(tcp.out_len, sizeof(want) - 1);
    CHECK(!memcmp(tcp.out, want, sizeof(want) - 1));
    tcp.out_taken = tcp.out_len;
}

// --- tests ---------------------------------------------------------------------------------------

TEST(tls_from_the_start) {
    srv = yield_server_new(chain, 3, false);
    tls_conn_t *c = tls_open(YIELD_HOST, 465, NULL, 20000, TLS_USER);
    CHECK_EQ(tls_poll(c), TLS_CONNECTING);
    CHECK_EQ(opening, 1);
    char b[8];
    CHECK_EQ(tls_clear_read(c, b, sizeof(b)), -1);  // no clear part on this one
    CHECK(!tls_start_tls(c));
    tcp.connected(tcp.arg, &tcp.pcb, ERR_OK);
    CHECK_EQ(tls_poll(c), TLS_HANDSHAKE);
    CHECK_EQ(tls_clear_write(c, "x", 1), -1);
    CHECK(!tls_start_tls(c));
    tls_clear_fail(c, "no");
    CHECK_EQ(handshake(c), TLS_READY);
    CHECK_EQ(opening, 0);
    works(c);
    CHECK_EQ(tls_clear_read(c, b, sizeof(b)), -1);
    CHECK_EQ(tls_clear_write(c, "x", 1), -1);
    CHECK_EQ(tls_poll(c), TLS_READY);
    close_whole(c);
}

// The server's bytes so far, to the client.
static void pass_on(void) {
    static char rec[32768];
    int n;
    while ((n = yield_server_take(srv, rec, sizeof(rec))) > 0)
        arrive(rec, (size_t)n);
}

// Records without data for the reader, then some: each read takes a few of them, says that nothing
// is there yet and wakes the loop, and the data comes out whole in the end. Another read in the same
// pass takes no more.
TEST(a_read_takes_a_few_records) {
    srv = yield_server_new(chain, 3, false);
    tls_conn_t *c = tls_open(YIELD_HOST, 443, NULL, 20000, TLS_USER);
    CHECK_EQ(tls_poll(c), TLS_CONNECTING);
    tcp.connected(tcp.arg, &tcp.pcb, ERR_OK);
    CHECK_EQ(handshake(c), TLS_READY);
    works(c);
    char b[32];
    CHECK_EQ(tls_read(c, b, sizeof(b)), 0);
    const size_t open = tcp.pcb.rcv_wnd;                // the window with nothing waiting

    enum { UPDATES = 60 };
    for (int i = 0; i < UPDATES; i++)
        CHECK(yield_server_key_update_quiet(srv));
    CHECK_EQ(yield_server_send(srv, "pong"), 4);
    pass_on();
    size_t before = open - tcp.pcb.rcv_wnd, one = before / (UPDATES + 1);
    int n, reads = 0;
    for (;;) {
        wakes = 0;
        n = tls_read(c, b, sizeof(b));
        size_t left = open - tcp.pcb.rcv_wnd, took = before - left;
        CHECK(took > 0 && took <= 10 * one);            // never all of them at once
        before = left;
        reads++;
        if (n)
            break;
        CHECK_EQ(wakes, 1);                             // nothing else brings the next read
        CHECK_EQ(tls_read(c, b, sizeof(b)), 0);
        CHECK(open - tcp.pcb.rcv_wnd == left && wakes == 2);
        pass++;
        CHECK_EQ(tls_state(c), TLS_READY);
        CHECK(reads < UPDATES);
    }
    CHECK_EQ(n, 4);
    CHECK(!memcmp(b, "pong", 4));
    CHECK(reads >= UPDATES / 10);

    wakes = 0;
    CHECK_EQ(tls_read(c, b, sizeof(b)), 0);             // all taken: no wake of its own
    CHECK_EQ(wakes, 0);
    works(c);
    close_whole(c);
}

// A caller that reads for as long as there is data gets more data records in one pass than there are
// without data for one read, but records without data between them count as they do there.
TEST(reads_in_a_row_share_a_pass) {
    for (int updates = 0; updates < 2; updates++) {
        srv = yield_server_new(chain, 3, false);
        tls_conn_t *c = tls_open(YIELD_HOST, 443, NULL, 20000, TLS_USER);
        CHECK_EQ(tls_poll(c), TLS_CONNECTING);
        tcp.connected(tcp.arg, &tcp.pcb, ERR_OK);
        CHECK_EQ(handshake(c), TLS_READY);
        works(c);
        char b[32];
        CHECK_EQ(tls_read(c, b, sizeof(b)), 0);
        pass++;
        enum { PIECES = 60 };
        for (int i = 0; i < PIECES; i++) {
            if (updates)
                CHECK(yield_server_key_update_quiet(srv));
            CHECK_EQ(yield_server_send(srv, "x"), 1);
        }
        pass_on();
        int got = 0, passes = 0;
        for (; got < PIECES && passes < PIECES; passes++, pass++) {
            int n, in_pass = 0;
            while ((n = tls_read(c, b, sizeof(b))) > 0)
                in_pass += n;
            CHECK_EQ(n, 0);
            CHECK(in_pass > 0 && (!updates || in_pass <= 8));
            got += in_pass;
        }
        CHECK_EQ(got, PIECES);
        CHECK(updates ? passes >= PIECES / 8 : passes == 2);                 // 32 at most in one
        close_it(c);
    }
}

// Records of `len` bytes, padded to `pad`, from a server that keeps the receive buffer full, to a
// caller that reads until nothing comes: the most records in a pass, and the passes for them all.
static void stream(uint32_t window, int len, int pad, int records, int *most, int *passes) {
    static char data[16384], got[16384];
    srv = yield_server_new(chain, 3, false);
    if (pad)
        yield_server_pad(srv, pad);
    tls_opts_t o = {.rx_window = window};
    tls_conn_t *c = tls_open_ex(YIELD_HOST, 443, &o, 20000, TLS_USER);
    CHECK_EQ(tls_poll(c), TLS_CONNECTING);
    tcp.connected(tcp.arg, &tcp.pcb, ERR_OK);
    CHECK_EQ(handshake(c), TLS_READY);
    works(c);
    CHECK_EQ(tls_read(c, got, sizeof(got)), 0);
    const tcpwnd_size_t open = tcp.pcb.rcv_wnd;         // the window with nothing waiting
    int64_t on_wire = 0, sent = 0, had = 0, want = (int64_t)len * records;
    *most = *passes = 0;
    for (; had < want && *passes < 10 * records; ++*passes, pass++) {
        int64_t before = had;
        for (;;) {
            for (int room; (room = (int)tcp.pcb.rcv_wnd) > 0;) {       // the server never pauses
                static char rec[1460];
                int n = yield_server_take(srv, rec, room < (int)sizeof(rec) ? room : (int)sizeof(rec));
                if (n > 0) {
                    arrive(rec, (size_t)n);
                    on_wire += n;
                } else if (sent < want) {
                    for (int i = 0; i < len; i++)
                        data[i] = (char)((sent + i) * 7);
                    CHECK_EQ(yield_server_send_n(srv, data, len), len);
                    sent += len;
                } else {
                    break;
                }
            }
            wakes = 0;
            int n = tls_read(c, got, sizeof(got));
            CHECK(n >= 0);
            if (n <= 0)
                break;
            bool same = true;
            for (int i = 0; i < n; i++)
                same &= got[i] == (char)((had + i) * 7);
            CHECK(same);
            had += n;
        }
        // Stopped with more there: the next pass comes by itself.
        CHECK(had == want || wakes == 1 || tcp.pcb.rcv_wnd == open);
        int in_pass = (int)((had - before + len - 1) / len);
        if (in_pass > *most)
            *most = in_pass;
    }
    CHECK_EQ(had, want);
    CHECK(on_wire >= (int64_t)(len > pad ? len : pad) * records);       // the padding was there
    close_it(c);
}

// Records with data count in a pass too, and the rest comes in the next ones. Of the largest, four:
// 64 KB, and what the pass before had of one.
TEST(data_records_share_a_pass) {
    // The small window holds less than one large record, so there each waits for the rest of it.
    static const struct { uint32_t window; int len, pad, records, most, passes; } t[] = {
        {0, 1, 0, 2000, 32, 63},      {0, 1, 2048, 2000, 32, 65},     {TCP_WND, 1, 16384, 300, 4, 77},
        {0, 200, 0, 2000, 32, 63},    {TCP_WND, 1400, 0, 1000, 32, 32},
        {0, 16384, 0, 100, 1, 101},   {TCP_WND, 16384, 0, 100, 4, 27},
    };
    for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        int most, passes;
        stream(t[i].window, t[i].len, t[i].pad, t[i].records, &most, &passes);
        printf("  %5d bytes, padded to %5d: %4d records, at most %4d in a pass, %d passes\n", t[i].len,
               t[i].pad, t[i].records, most, passes);
        CHECK(most <= t[i].most && passes <= t[i].passes);
    }
}

// A KeyUpdate alone in its record is taken; one with another message behind it ends the connection
// (RFC 8446, section 5.1; wolfssl-internal-key-update.patch).
TEST(a_key_update_ends_its_record) {
    for (int n = 1; n <= 3; n++) {
        srv = yield_server_new_plain(chain, 3);
        tls_conn_t *c = tls_open(YIELD_HOST, 443, NULL, 20000, TLS_USER);
        CHECK_EQ(tls_poll(c), TLS_CONNECTING);
        tcp.connected(tcp.arg, &tcp.pcb, ERR_OK);
        CHECK_EQ(handshake(c), TLS_READY);
        unsigned char rec[64];
        int len = yield_server_packed_updates(srv, n, rec, sizeof(rec));
        CHECK(len > 0);
        arrive(rec, (size_t)len);
        char b[8];
        CHECK_EQ(tls_read(c, b, sizeof(b)), n == 1 ? 0 : -1);
        CHECK_EQ(tls_state(c), n == 1 ? TLS_READY : TLS_FAILED);
        close_it(c);
    }
}

// Whether the connection's context still knows the root (tls_trust_load() above): it vouches for the
// first intermediate.
static bool root_held(void) {
    static unsigned char der[4096];
    int n = yield_cert_der(Y_INTER1, der, sizeof(der));
    return wolfSSL_CertManagerVerifyBuffer(wolfSSL_CTX_GetCertManager(last_ctx), der, n,
                                           WOLFSSL_FILETYPE_ASN1) == WOLFSSL_SUCCESS;
}

// The server's bytes so far, to the client, which reads nothing of use in them.
static void nothing_for_the_reader(tls_conn_t *c) {
    char rec[4096], b[8];
    int n;
    while ((n = yield_server_take(srv, rec, sizeof(rec))) > 0)
        arrive(rec, (size_t)n);
    for (int i = 0; i < 4; i++)
        CHECK_EQ(tls_read(c, b, sizeof(b)), 0);
    CHECK_EQ(tls_state(c), TLS_READY);
}

// The trusted roots are held up to the end of the handshake and no longer; the connection carries
// data, answers key updates (TLS 1.3) and turns down a new negotiation (TLS 1.2) without them.
TEST(the_roots_go_after_the_handshake) {
    for (int v12 = 0; v12 < 2; v12++) {
        CHECK(yield_server_versions(v12 ? Y_V12 : Y_V13, false));
        srv = yield_server_new(chain, 3, false);
        tls_conn_t *c = tls_open(YIELD_HOST, 443, NULL, 20000, TLS_USER);
        CHECK_EQ(tls_poll(c), TLS_CONNECTING);
        CHECK(root_held());
        tcp.connected(tcp.arg, &tcp.pcb, ERR_OK);
        CHECK_EQ(tls_poll(c), TLS_HANDSHAKE);
        CHECK(root_held());
        CHECK_EQ(handshake(c), TLS_READY);
        CHECK(!root_held());
        CHECK_EQ(tls_stats(c)->tls12, v12);
        CHECK(tls_stats(c)->cert_known);
        works(c);
        if (!v12) {
            for (int i = 0; i < 3; i++) {
                CHECK(yield_server_key_update(srv));
                nothing_for_the_reader(c);
                works(c);
            }
            close_whole(c);
        } else {
            CHECK(yield_server_renegotiate(srv));
            size_t sent = tcp.out_len;
            nothing_for_the_reader(c);
            CHECK(tcp.out_len > sent);                  // the alert that says no
            close_it(c);
        }
    }
    CHECK(yield_server_versions(Y_V13, false));

    // The next connection has its own: what one gave up, another isn't without.
    srv = yield_server_new(chain, 3, false);
    tls_conn_t *c = tls_open(YIELD_HOST, 443, NULL, 20000, TLS_USER);
    CHECK_EQ(tls_poll(c), TLS_CONNECTING);
    tcp.connected(tcp.arg, &tcp.pcb, ERR_OK);
    CHECK_EQ(handshake(c), TLS_READY);
    works(c);
    close_whole(c);
}

// Closed in the middle of the handshake, with the roots still held (the leak check is ASan's).
TEST(closed_half_way_through_the_handshake) {
    for (int steps = 0; steps < 6; steps++) {
        srv = yield_server_new(chain, 3, false);
        tls_conn_t *c = tls_open(YIELD_HOST, 443, NULL, 20000, TLS_USER);
        CHECK_EQ(tls_poll(c), TLS_CONNECTING);
        tcp.connected(tcp.arg, &tcp.pcb, ERR_OK);
        tls_state_t st = tls_poll(c);
        for (int i = 0; i < steps && st == TLS_HANDSHAKE; i++) {
            pump();
            st = tls_poll(c);
        }
        CHECK(root_held() == (st == TLS_HANDSHAKE));
        close_it(c);
    }
}

// A handshake that failed holds no roots either, though its owner hasn't closed it: refused, reset,
// timed out, or before it began.
TEST(a_failed_handshake_holds_no_roots) {
    static const yield_cert_t untrusted[] = {Y_LEAF_IMP, Y_IMP};
    for (int how = 0; how < 4; how++) {
        srv = how ? yield_server_new(chain, 3, false) : yield_server_new(untrusted, 2, false);
        tls_conn_t *c = tls_open(YIELD_HOST, 443, NULL, 20000, TLS_USER);
        CHECK_EQ(tls_poll(c), TLS_CONNECTING);
        CHECK(root_held());
        if (how == 3) {
            reset();
        } else {
            tcp.connected(tcp.arg, &tcp.pcb, ERR_OK);
            CHECK_EQ(tls_poll(c), TLS_HANDSHAKE);
            CHECK(root_held());
            if (how == 1)
                reset();
            if (how == 2)
                now_us += 20000001;
        }
        CHECK_EQ(how ? tls_poll(c) : handshake(c), TLS_FAILED);
        CHECK(!root_held());
        CHECK_EQ(tls_stats(c)->untrusted, how == 0);
        CHECK(tls_error(c)[0]);
        close_it(c);
    }
}

// One of wolfSSL's allocations fails in the handshake, every 17th in turn (every third with a server
// that is refused): that is what the error says, and nothing is said about the certificate, which may
// not have been looked at to the end.
// `undated`: the root is left out for its dates, so that the refusal is one on dates too.
static void short_of_memory(const yield_cert_t *certs, int n, bool trusted, bool undated) {
    roots_undated = undated;
    unsigned k = 1, ready = 0, failed = 0, step = trusted ? 17 : 3;
    for (bool more = true; more; k += step) {
        srv = yield_server_new(certs, n, false);
        tls_conn_t *c = tls_open(YIELD_HOST, 443, NULL, 20000, TLS_SYSTEM);
        CHECK_EQ(tls_poll(c), TLS_CONNECTING);
        tcp.connected(tcp.arg, &tcp.pcb, ERR_OK);
        allocs = 0;
        fail_at = k;
        tls_state_t st = handshake(c);
        more = allocs >= k;
        fail_at = 0;
        if (st == TLS_READY) {
            CHECK(trusted);
            ready++;
        } else {
            CHECK_EQ(st, TLS_FAILED);
            bool memory = strstr(tls_error(c), "out of memory") != NULL;
            if (memory != more || (!more && trusted)) {
                printf("  allocation %u: %s\n", k, tls_error(c));
                CHECK(false);
            }
            CHECK_EQ(tls_stats(c)->no_memory, memory);
            CHECK_EQ(tls_stats(c)->untrusted, !memory);
            CHECK_EQ(tls_stats(c)->dates_refused, !memory && undated);
            failed++;
        }
        close_it(c);
    }
    printf("  about %u allocations: %u handshakes done, %u failed\n", k - step, ready, failed);
    CHECK(failed > 3);
    roots_undated = no_roots = false;
}
TEST(out_of_memory_in_the_handshake) {
    static const yield_cert_t untrusted[] = {Y_LEAF_IMP, Y_IMP};
    for (int v12 = 0; v12 < 2; v12++) {
        CHECK(yield_server_versions(v12 ? Y_V12 : Y_V13, false));
        short_of_memory(chain, 3, true, false);
        short_of_memory(untrusted, 2, false, v12);
    }
    CHECK(yield_server_versions(Y_V13, false));
}

// Three connections in each other's handshakes: what one gives up, by finishing or by failing, the
// others still have. (After the security audit's test of 2026-12-30.)
typedef struct { tls_conn_t *c; yield_server_t *s; int slot; } side_t;
static void turn(const side_t *o) { cur = &tcps[o->slot]; srv = o->s; }
static side_t begin(const yield_cert_t *certs, int n, tls_use_t use) {
    side_t o = {.s = yield_server_new(certs, n, false), .c = tls_open(YIELD_HOST, 443, NULL, 20000, use)};
    CHECK_EQ(tls_poll(o.c), TLS_CONNECTING);
    o.slot = (int)(cur - tcps);
    tcp.connected(tcp.arg, &tcp.pcb, ERR_OK);
    CHECK_EQ(tls_poll(o.c), TLS_HANDSHAKE);
    return o;
}
static bool steps(const side_t *o, int n) {     // still in the handshake after them?
    turn(o);
    for (int i = 0; i < n && tls_state(o->c) == TLS_HANDSHAKE; i++) {
        pass++;
        pump();
        tls_poll(o->c);
    }
    return tls_state(o->c) == TLS_HANDSHAKE;
}
static void end(const side_t *o) {
    turn(o);
    tls_close(o->c);
    CHECK_EQ(lock, 0);
    yield_server_free(o->s);
    srv = NULL;
}
TEST(handshakes_side_by_side) {
    static const yield_cert_t untrusted[] = {Y_LEAF_IMP, Y_IMP};
    int cut = 0;
    for (int kind = 0; kind < 8; kind++) {
        bool v12 = kind & 1, first_fails = kind & 2, close_first = kind & 4;
        CHECK(yield_server_versions(v12 ? Y_V12 : Y_V13, false));
        for (int k = 0; k < 6; k += 2) {
            side_t a = first_fails ? begin(untrusted, 2, TLS_USER) : begin(chain, 3, TLS_USER);
            side_t b = begin(chain, 3, TLS_USER), bad = begin(untrusted, 2, TLS_SYSTEM);
            CHECK(a.slot != b.slot && b.slot != bad.slot && a.slot != bad.slot);
            cut += steps(&b, k);
            steps(&bad, k);
            CHECK(!steps(&a, 200));
            CHECK_EQ(tls_state(a.c), first_fails ? TLS_FAILED : TLS_READY);
            if (close_first)
                end(&a);
            CHECK(!steps(&b, 200));
            CHECK_EQ(tls_state(b.c), TLS_READY);
            works(b.c);
            CHECK(!steps(&bad, 200));
            CHECK_EQ(tls_state(bad.c), TLS_FAILED);
            CHECK(tls_stats(bad.c)->untrusted);
            if (!close_first)
                end(&a);
            end(&b);
            end(&bad);
        }
    }
    printf("  %d of 24 were in the middle of theirs\n", cut);
    CHECK(cut >= 8);
    CHECK(yield_server_versions(Y_V13, false));
}

// The time sync's own connection: its dates count as unchecked while the clock isn't set and when it
// asked for that, though the certificate's fit the clock here; as checked otherwise.
TEST(waived_dates_count_as_unchecked) {
    for (int k = 0; k < 3; k++) {
        clock_set = k != 1;
        tls_opts_t o = {.relax_dates = k == 2};
        srv = yield_server_new(chain, 3, false);
        tls_conn_t *c = tls_open_ex(YIELD_HOST, 4460, &o, 20000, TLS_SYSTEM);
        CHECK_EQ(tls_poll(c), TLS_CONNECTING);
        tcp.connected(tcp.arg, &tcp.pcb, ERR_OK);
        CHECK_EQ(handshake(c), TLS_READY);
        CHECK_EQ(tls_stats(c)->dates_unchecked, k != 0);
        close_whole(c);
    }
    clock_set = true;
}

static unsigned chain_seen;
static void on_chain(void *arg, unsigned i, unsigned count, const uint8_t *der, size_t len) {
    (void)arg;
    CHECK(i < count && der && len);
    chain_seen++;
}

// A board that trusts no root (#1185) refuses every server, whoever's connection it is and whether
// or not dates count, and says it was for want of a root; `tls roots add` still gets the chain.
TEST(no_roots_refuses_every_server) {
    no_roots = true;
    for (int k = 0; k < 4; k++) {
        clock_set = k != 1;
        chain_seen = 0;
        tls_opts_t o = {.relax_dates = k == 2, .chain_fn = on_chain};
        srv = yield_server_new(chain, 3, false);
        tls_conn_t *c = tls_open_ex(YIELD_HOST, 443, &o, 20000, k < 3 ? TLS_SYSTEM : TLS_USER);
        CHECK_EQ(tls_poll(c), TLS_CONNECTING);
        tcp.connected(tcp.arg, &tcp.pcb, ERR_OK);
        CHECK_EQ(handshake(c), TLS_FAILED);
        CHECK(tls_stats(c)->untrusted);
        CHECK(!tls_stats(c)->dates_refused);        // so NTS doesn't retry with dates waived
        CHECK_EQ(chain_seen, 3);
        CHECK(strstr(tls_error(c), "isn't signed by a root") != NULL);
        CHECK_EQ(tls_write(c, "secret", 6), -1);
        close_it(c);
    }
    clock_set = true;
    no_roots = false;
}

// The root the server needs was left out because the clock says it has expired. Refused, with dates as
// the reason for the system's connection only; that one with dates relaxed gets through.
TEST(a_root_left_out_for_its_dates) {
    roots_undated = true;
    for (int k = 0; k < 3; k++) {
        tls_opts_t o = {.relax_dates = k > 0};
        srv = yield_server_new(chain, 3, false);
        tls_conn_t *c = tls_open_ex(YIELD_HOST, 4460, &o, 20000, k < 2 ? TLS_SYSTEM : TLS_USER);
        CHECK_EQ(tls_poll(c), TLS_CONNECTING);
        tcp.connected(tcp.arg, &tcp.pcb, ERR_OK);
        CHECK_EQ(handshake(c), k == 1 ? TLS_READY : TLS_FAILED);
        CHECK_EQ(tls_stats(c)->dates_refused, k == 0);
        if (k != 1)
            CHECK_EQ(tls_write(c, "secret", 6), -1);
        close_it(c);
    }
    roots_undated = false;
    no_roots = false;
    // None loads (a build without a card): the same, and for its dates only.
    static const int why[] = {ASN_AFTER_DATE_E, ASN_BEFORE_DATE_E, MEMORY_E};
    for (int k = 0; k < 6; k++) {
        load_fails = why[k / 2];
        tls_conn_t *c = tls_open_ex(YIELD_HOST, 4460, NULL, 20000, k % 2 ? TLS_USER : TLS_SYSTEM);
        CHECK_EQ(tls_poll(c), TLS_FAILED);
        CHECK_EQ(tls_stats(c)->dates_refused, k == 0 || k == 2);
        tls_close(c);
    }
    load_fails = 0;
}

// #1831: a list that is approved but wasn't used is what the error is about, with the reason, and
// not the server's certificate. Not for a connection with a root of its own, which that one refused.
TEST(an_unused_root_list_is_named) {
    no_roots = true;
    roots_unused = "no SD card";
    static const uint8_t extra[] = {0x30, 0};           // only passed on, to the stand-in above
    for (int own = 0; own < 2; own++) {
        tls_opts_t o = {.extra_root = own ? extra : NULL, .extra_root_len = own ? sizeof(extra) : 0};
        srv = yield_server_new(chain, 3, false);
        tls_conn_t *c = tls_open_ex(YIELD_HOST, 443, &o, 20000, TLS_USER);
        CHECK_EQ(tls_poll(c), TLS_CONNECTING);
        tcp.connected(tcp.arg, &tcp.pcb, ERR_OK);
        CHECK_EQ(handshake(c), TLS_FAILED);
        CHECK(tls_stats(c)->untrusted);
        CHECK((tls_stats(c)->roots_unused != NULL) == !own);
        CHECK((strstr(tls_error(c), "the approved root list wasn't used (no SD card)") != NULL) == !own);
        CHECK((strstr(tls_error(c), "isn't signed by a root") != NULL) == own);
        close_it(c);
    }
    roots_unused = NULL;
    no_roots = false;
}

TEST(a_plain_connection) {
    tls_opts_t o = {.clear_first = true};           // means nothing there
    tls_conn_t *c = tls_open_plain("127.0.0.1", 80, &o, 20000, TLS_USER);
    CHECK_EQ(tls_poll(c), TLS_CONNECTING);
    tcp.connected(tcp.arg, &tcp.pcb, ERR_OK);
    CHECK_EQ(tls_poll(c), TLS_READY);
    CHECK(!tls_start_tls(c));
    say("hi");
    char b[8];
    CHECK_EQ(tls_read(c, b, sizeof(b)), 2);
    fin();
    CHECK_EQ(tls_read(c, b, sizeof(b)), -1);
    CHECK_EQ(tls_poll(c), TLS_CLOSED);
    close_it(c);
}

// Two of ordinary users', whoever they are; one more for root, and the time sync's own.
TEST(ordinary_users_leave_one_to_root) {
    tls_conn_t *a = tls_open(YIELD_HOST, 443, NULL, 20000, TLS_USER);
    tls_conn_t *b = tls_open_plain("127.0.0.1", 80, NULL, 20000, TLS_USER);
    CHECK(tls_state(a) != TLS_FAILED && tls_state(b) != TLS_FAILED);
    tls_conn_t *third = tls_open(YIELD_HOST, 443, NULL, 20000, TLS_USER);
    CHECK_EQ(tls_state(third), TLS_FAILED);
    CHECK(!strcmp(tls_error(third), "too many HTTP requests at once (2 at most; try again when one finishes)"));
    tls_conn_t *root = tls_open(YIELD_HOST, 443, NULL, 20000, TLS_ROOT);
    CHECK(tls_state(root) != TLS_FAILED);
    tls_conn_t *more = tls_open(YIELD_HOST, 443, NULL, 20000, TLS_ROOT);
    CHECK_EQ(tls_state(more), TLS_FAILED);
    tls_conn_t *time_sync = tls_open(YIELD_HOST, 4460, NULL, 20000, TLS_SYSTEM);
    CHECK(tls_state(time_sync) != TLS_FAILED);
    tls_close(third);
    tls_close(more);
    tls_close(b);                                   // one of theirs is over: the next one opens
    b = tls_open(YIELD_HOST, 443, NULL, 20000, TLS_USER);
    CHECK(tls_state(b) != TLS_FAILED);
    tls_close(a), tls_close(b), tls_close(root), tls_close(time_sync);
}

TEST(starttls_then_tls) {
    srv = yield_server_new(chain, 3, false);
    tls_conn_t *c = open_clear(YIELD_HOST);
    CHECK_EQ(opening, 1);                           // its handshake's memory stays reserved
    CHECK(!tls_is_plain(c));
    char b[8];
    CHECK_EQ(tls_read(c, b, sizeof(b)), -1);        // the ordinary calls carry nothing yet
    CHECK_EQ(tls_write(c, "secret", 6), -1);
    CHECK_EQ(tcp.out_len, 0);
    CHECK_EQ(tls_poll(c), TLS_CLEAR);
    agree(c);
    now_us += 500000;
    CHECK(tls_start_tls(c));
    CHECK_EQ((unsigned char)tcp.out[tcp.out_taken], 0x16);     // the hello, at once
    CHECK_EQ(tls_clear_write(c, "x", 1), -1);       // and no way back
    CHECK_EQ(tls_clear_read(c, b, sizeof(b)), -1);
    CHECK_EQ(handshake(c), TLS_READY);
    CHECK_EQ(opening, 0);
    works(c);
    close_whole(c);
}

// The certificate is checked as anywhere else: an unknown root, another name.
TEST(starttls_checks_the_certificate) {
    srv = yield_server_new(chain, 3, false);
    anchor = Y_ROOT_OTHER;
    tls_conn_t *c = open_clear(YIELD_HOST);
    agree(c);
    CHECK(tls_start_tls(c));
    CHECK_EQ(handshake(c), TLS_FAILED);
    close_it(c);
    anchor = Y_ROOT;
    srv = yield_server_new(chain, 3, false);
    c = open_clear("other.sos.example");
    agree(c);
    CHECK(tls_start_tls(c));
    CHECK_EQ(handshake(c), TLS_FAILED);
    CHECK(strstr(tls_error(c), "name") != NULL);
    close_it(c);
}

// Text put in behind the server's agreement: there already when TLS is to begin, or a moment
// later. Neither is ever read as the server's.
TEST(text_after_the_agreement_ends_it) {
    for (size_t n = 1; n < 40; n++) {
        tls_conn_t *c = open_clear(YIELD_HOST);
        agree(c);
        arrive("250-mx.example\r\n250 AUTH PLAIN LOGIN\r\n    ", n);
        size_t before = tcp.out_len;
        CHECK(!tls_start_tls(c));
        CHECK_EQ(tls_poll(c), TLS_FAILED);
        CHECK(strstr(tls_error(c), "after agreeing to TLS") != NULL);
        CHECK_EQ(tcp.out_len, before);              // not even a hello
        char b[8];
        CHECK_EQ(tls_read(c, b, sizeof(b)), -1);
        close_it(c);
    }
    srv = yield_server_new(chain, 3, false);
    tls_conn_t *c = open_clear(YIELD_HOST);
    agree(c);
    CHECK(tls_start_tls(c));
    say("250-mx.example\r\n250 AUTH PLAIN LOGIN\r\n");
    CHECK_EQ(handshake(c), TLS_FAILED);
    char b[8];
    CHECK_EQ(tls_read(c, b, sizeof(b)), -1);
    close_it(c);
}

TEST(the_clear_part_ends_in_time) {
    tls_conn_t *c = open_clear(YIELD_HOST);
    now_us += 19 * 1000000ull;
    CHECK_EQ(tls_poll(c), TLS_CLEAR);
    say("2");                                       // a byte now and then doesn't help
    now_us += 1000001;
    CHECK_EQ(tls_poll(c), TLS_FAILED);
    CHECK(!strcmp(tls_error(c), "asking for TLS (STARTTLS) timed out"));
    CHECK_EQ(opening, 0);
    CHECK_EQ(tls_clear_write(c, "x", 1), -1);
    CHECK(!tls_start_tls(c));
    close_it(c);

    srv = yield_server_new(chain, 3, false);        // the one deadline covers the handshake too
    c = open_clear(YIELD_HOST);
    agree(c);
    now_us += 15 * 1000000ull;
    CHECK(tls_start_tls(c));
    now_us += 6 * 1000000ull;
    CHECK_EQ(tls_poll(c), TLS_FAILED);
    CHECK(!strcmp(tls_error(c), "TLS handshake timed out"));
    close_it(c);
}

TEST(a_server_that_leaves_in_the_clear) {
    char b[8];
    tls_conn_t *c = open_clear(YIELD_HOST);
    say("22");
    fin();
    CHECK_EQ(tls_clear_read(c, b, sizeof(b)), 2);   // what came before it first
    CHECK_EQ(tls_clear_read(c, b, sizeof(b)), -1);
    CHECK_EQ(tls_poll(c), TLS_FAILED);              // not TLS_CLOSED: nothing ended cleanly
    CHECK(strstr(tls_error(c), "before TLS began") != NULL);
    close_it(c);
    c = open_clear(YIELD_HOST);
    reset();
    CHECK_EQ(tls_clear_read(c, b, sizeof(b)), -1);
    CHECK_EQ(tls_poll(c), TLS_FAILED);
    close_it(c);
    c = open_clear(YIELD_HOST);
    reset();
    CHECK_EQ(tls_clear_write(c, "x", 1), -1);
    CHECK_EQ(tls_poll(c), TLS_FAILED);
    close_it(c);
    c = open_clear(YIELD_HOST);                     // closed between the agreement and the hello
    agree(c);
    fin();
    tls_start_tls(c);
    CHECK_EQ(tls_poll(c), TLS_FAILED);
    close_it(c);
    c = open_clear(YIELD_HOST);
    tls_clear_fail(c, "the server doesn't offer TLS");
    CHECK_EQ(tls_poll(c), TLS_FAILED);
    CHECK(!strcmp(tls_error(c), "the server doesn't offer TLS"));
    CHECK_EQ(opening, 0);
    close_it(c);
}

// The checks before a TLS connection hold for this kind too.
// Told at once: lwIP would take the connection and wait for a timeout.
TEST(no_route_is_told_at_once) {
    memset(&tcp, 0, sizeof(tcp));
    no_route = true;
    tls_conn_t *c = tls_open_plain("127.0.0.1", 25, NULL, 20000, TLS_USER);
    CHECK(c != NULL);
    CHECK_EQ(tls_poll(c), TLS_FAILED);
    CHECK(!strcmp(tls_error(c), "no route to host"));
    CHECK(!tcp.used);
    close_it(c);
    no_route = false;
}

// NTS-KE's: the lookup and the connection are Wi-Fi's, also where nothing else has a route.
TEST(over_wifi_whatever_the_routes) {
    tls_opts_t o = {.over_wifi = true, .tls13_only = true};
    memset(&tcp, 0, sizeof(tcp));
    no_route = true;
    over_wifi = 0;
    tied = NULL;
    tls_conn_t *c = tls_open_ex(YIELD_HOST, 4460, &o, 20000, TLS_SYSTEM);
    tls_poll(c);
    CHECK_EQ(over_wifi, 1);
    CHECK(tcp.used && tied == wifi);
    close_it(c);
    struct netif *was = wifi;
    wifi = NULL;
    c = tls_open_ex(YIELD_HOST, 4460, &o, 20000, TLS_SYSTEM);
    CHECK_EQ(tls_poll(c), TLS_FAILED);
    CHECK(!strcmp(tls_error(c), "no route to host"));
    close_it(c);
    wifi = was;
    no_route = false;
    tied = NULL;
    c = tls_open_ex(YIELD_HOST, 465, NULL, 20000, TLS_USER);
    CHECK_EQ(over_wifi, 2);
    tls_poll(c);
    CHECK(!tied);
    close_it(c);
}

TEST(an_ip_address_is_refused) {
    tls_opts_t o = {.clear_first = true};
    tls_conn_t *c = tls_open_ex("192.0.2.1", 587, &o, 20000, TLS_USER);
    CHECK_EQ(tls_poll(c), TLS_FAILED);
    CHECK(!strcmp(tls_error(c), TLS_IP_HOST));
    tcp.used = false;
    close_it(c);
}

TEST_MAIN(
    CHECK_EQ(wolfSSL_SetAllocators(w_malloc, w_free, w_realloc), 0);
    yield_chain_make();
    anchor = Y_ROOT;
    tls_init();
    RUN(tls_from_the_start);
    RUN(a_read_takes_a_few_records);
    RUN(reads_in_a_row_share_a_pass);
    RUN(data_records_share_a_pass);
    RUN(a_key_update_ends_its_record);
    RUN(the_roots_go_after_the_handshake);
    RUN(closed_half_way_through_the_handshake);
    RUN(a_failed_handshake_holds_no_roots);
    RUN(out_of_memory_in_the_handshake);
    RUN(handshakes_side_by_side);
    RUN(waived_dates_count_as_unchecked);
    RUN(no_roots_refuses_every_server);
    RUN(a_root_left_out_for_its_dates);
    RUN(an_unused_root_list_is_named);
    RUN(a_plain_connection);
    RUN(ordinary_users_leave_one_to_root);
    RUN(starttls_then_tls);
    RUN(starttls_checks_the_certificate);
    RUN(text_after_the_agreement_ends_it);
    RUN(the_clear_part_ends_in_time);
    RUN(a_server_that_leaves_in_the_clear);
    RUN(no_route_is_told_at_once);
    RUN(over_wifi_whatever_the_routes);
    RUN(an_ip_address_is_refused);
)
