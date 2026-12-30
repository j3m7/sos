// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/time/nts.c's sync: key exchange, then NTS-protected queries, against a fake
// TLS connection that serves an NTS-KE response, a fake lwIP that carries the NTP packets to a
// fake NTS server, and stand-ins for the TLS exporter and AES-SIV (tests/stubs/nts).
//
// The fake server works as a real one does: a cookie names the key exchange it came from (its
// first byte), and the server takes the keys from the cookie, checks the request with them and
// seals the reply with them. Keys are derived from the exchange's number, so a client that used
// one exchange's keys with another's cookies would get no valid reply.
//
// What's tested is #487: keys from an exchange that skipped certificate dates (the clock wasn't
// set) serve the one sync that sets the clock, then are dropped, so the next sync makes a new
// exchange; keys from a checked exchange are kept, and a failed sync drops nothing. And #488: an
// exchange refused on dates is reported as such, and the relaxed retry asks TLS for it.

#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/time.h>

#include "core/heaptag.h"
#include "core/keyprov.h"
#include "core/log.h"
#include "core/random.h"
#include "core/stackmon.h"
#include "lwip/dns.h"
#include "lwip/udp.h"
#include "pico/time.h"
#include "time/nts.h"
#include "time/timesync.h"
#include "time/nts_ke.h"
#include "time/nts_ntp.h"
#include "net/resolve.h"
#include "net/route_out.h"
#include "core/board.h"
#include "tls/tls.h"
#include <wolfssl/ssl.h>
#include <wolfssl/wolfcrypt/aes.h>

// nts.c resolves through net/resolve.c (#616): here straight to the fake lwIP's DNS.
err_t net_resolve_wifi(const char *name, ip_addr_t *addr, dns_found_callback found, void *arg) {
    return dns_gethostbyname(name, addr, found, arg);
}

const char *net_resolve_refused(void) {
    return "DNS lookup refused";
}

// The radio is up here (#546: nts.c asks before it touches lwIP).
bool board_radio_ok(void) {
    return true;
}

#include "test.h"

// --- log capture ---------------------------------------------------------------------------------

#define LOG_LINES 128
static size_t wiped[64];                    // the sizes of what was wiped
static unsigned n_wiped;
void keyprov_wipe(void *p, size_t len) {
    memset(p, 0, len);
    wiped[n_wiped++ % 64] = len;
}
static unsigned wipes_of(size_t len) {
    unsigned n = 0;
    for (unsigned i = 0; i < 64; i++)
        n += wiped[i] == len;
    return n;
}

static char log_lines[LOG_LINES][200];
static unsigned log_count;

void log_msg(int priority, const char *fmt, ...) {
    (void)priority;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(log_lines[log_count % LOG_LINES], sizeof(log_lines[0]), fmt, ap);
    va_end(ap);
    log_count++;
}

static void log_clear(void) {
    log_count = 0;
}

static bool log_has(const char *text) {
    for (unsigned i = 0; i < log_count && i < LOG_LINES; i++)
        if (strstr(log_lines[i], text))
            return true;
    return false;
}

static void log_dump(void) {
    for (unsigned i = 0; i < log_count && i < LOG_LINES; i++)
        fprintf(stderr, "  log: %s\n", log_lines[i]);
}

#define DROPPED "keys from an exchange without date checks dropped"

// --- what nts.c links to besides -------------------------------------------------------------

void shell_printf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    (void)fmt;
}

size_t stackmon_peak(void) {
    return 0;
}

size_t stackmon_size(void) {
    return 0;
}

static uint64_t now_us = 1000000;           // the boot timer: moves only when a test moves it

uint64_t time_us_64(void) {
    return now_us;
}

// core/random.h: bytes counting up from where the last call stopped, so a test can tell which
// call a request's field came from; random_fail makes every call fail.
static uint8_t random_next;
static unsigned random_calls;
static bool random_fail;

bool random_bytes(void *ctx, uint8_t *out, size_t len) {
    (void)ctx;
    random_calls++;
    if (random_fail)
        return false;
    for (size_t i = 0; i < len; i++)
        out[i] = random_next++;
    return true;
}

// Whether len bytes count up by one, as one random_bytes() call fills them.
static bool counts_up(const uint8_t *p, size_t len) {
    for (size_t i = 1; i < len; i++)
        if ((uint8_t)(p[i - 1] + 1) != p[i])
            return false;
    return true;
}

// --- stand-in AEAD (AES-SIV's interface): keyed FNV-1a tag, XOR with the first key byte ---------

static void fake_tag(const uint8_t *key, const uint8_t *ad, size_t adlen, const uint8_t *nonce,
                     size_t nlen, const uint8_t *pt, size_t ptlen, uint8_t tag[16]) {
    uint64_t h = 1469598103934665603ULL;
    const uint8_t *parts[4] = {key, ad, nonce, pt};
    size_t lens[4] = {NTS_KEY_LEN, adlen, nlen, ptlen};
    for (int k = 0; k < 4; k++) {
        for (size_t i = 0; i < lens[k]; i++)
            h = (h ^ parts[k][i]) * 1099511628211ULL;
        h = (h ^ 0xff) * 1099511628211ULL;      // separate the parts
    }
    for (int i = 0; i < 16; i++)
        tag[i] = (uint8_t)((uint8_t)(h >> ((i % 8) * 8)) ^ (uint8_t)i);
}

int wc_AesSivEncrypt(const byte *key, word32 keySz, const byte *assoc, word32 assocSz,
                     const byte *nonce, word32 nonceSz, const byte *in, word32 inSz, byte *siv,
                     byte *out) {
    if (keySz != NTS_KEY_LEN)
        return -1;
    fake_tag(key, assoc, assocSz, nonce, nonceSz, in, inSz, siv);
    for (word32 i = 0; i < inSz; i++)
        out[i] = in[i] ^ key[0];
    return 0;
}

int wc_AesSivDecrypt(const byte *key, word32 keySz, const byte *assoc, word32 assocSz,
                     const byte *nonce, word32 nonceSz, const byte *in, word32 inSz, byte *siv,
                     byte *out) {
    if (keySz != NTS_KEY_LEN)
        return -1;
    for (word32 i = 0; i < inSz; i++)
        out[i] = in[i] ^ key[0];
    uint8_t tag[16];
    fake_tag(key, assoc, assocSz, nonce, nonceSz, out, inSz, tag);
    return memcmp(tag, siv, 16) ? -1 : 0;
}

// The keys of exchange `gen` in one direction: what both the exporter and the server derive.
static void derive_key(unsigned gen, bool s2c, uint8_t key[NTS_KEY_LEN]) {
    for (unsigned i = 0; i < NTS_KEY_LEN; i++)
        key[i] = (uint8_t)(0x31 + i * 7 + gen * 13 + (s2c ? 0x80u : 0));
}

// --- fake TLS connection: serves an NTS-KE response ----------------------------------------------

struct tls_conn {
    unsigned gen;                   // which exchange (1, 2, ...): keys and cookies follow it
    bool fails;                     // the handshake fails (fake_refuse_dates)
    tls_stats_t stats;
    uint8_t response[1024];
    size_t response_len, read_pos;
    size_t written;
};

static unsigned tls_opens;          // connections opened since the start
static bool fake_dates_unchecked;   // what the next connection's stats will say
static bool fake_refuse_dates;      // the next connection's handshake is refused on dates, unless
                                    // it asked for relax_dates
static bool clock_verified;
bool timesync_clock_verified(void) { return clock_verified; }
static bool fake_untrusted;         // the next connection's handshake finds no trusted root
static const char *fake_unused;     // ... because the approved root list wasn't used
static bool last_relax_dates;       // what the last connection asked for
static unsigned exported;           // keys exported (both directions count)

#define KE_COOKIES 8
#define COOKIE_LEN 100

static void put_record(struct tls_conn *c, unsigned type, bool critical, const void *body,
                       uint16_t len) {
    uint16_t head = (uint16_t)(type | (critical ? 0x8000u : 0));
    uint8_t *p = c->response + c->response_len;
    p[0] = (uint8_t)(head >> 8);
    p[1] = (uint8_t)head;
    p[2] = (uint8_t)(len >> 8);
    p[3] = (uint8_t)len;
    if (len)
        memcpy(p + 4, body, len);
    c->response_len += 4u + len;
}

// A cookie of exchange gen: the first byte names it, the rest is filler that varies.
static void make_cookie(uint8_t cookie[COOKIE_LEN], unsigned gen, unsigned serial) {
    memset(cookie, (int)(0xa0 + serial % 32), COOKIE_LEN);
    cookie[0] = (uint8_t)gen;
}

tls_conn_t *tls_open_ex(const char *host, uint16_t port, const tls_opts_t *o,
                        uint32_t timeout_ms, tls_use_t use) {
    (void)host;
    (void)timeout_ms;
    // tls13_only: NTS-KE never goes below TLS 1.3 (RFC 8915, section 3).
    if (port != NTS_KE_PORT || !o || !o->alpn || strcmp(o->alpn, NTS_KE_ALPN) ||
        use != TLS_SYSTEM || !o->tls13_only)
        return NULL;
    struct tls_conn *c = calloc(1, sizeof(*c));
    if (!c)
        return NULL;
    c->gen = ++tls_opens;
    last_relax_dates = o->relax_dates;
    c->stats.handshake_us = 50000;
    c->stats.chain_from = 1;
    c->stats.chain_until = INT64_MAX;
    c->stats.dates_unchecked = fake_dates_unchecked || (o->relax_dates && fake_refuse_dates);
    if (fake_refuse_dates && !o->relax_dates) {
        c->fails = true;
        c->stats.dates_refused = true;
    }
    if (fake_untrusted)
        c->fails = c->stats.untrusted = true;
    c->stats.roots_unused = fake_unused;
    const uint8_t proto[2] = {0, NTS_PROTOCOL_NTPV4}, aead[2] = {0, NTS_AEAD_AES_SIV_CMAC_256};
    put_record(c, NTS_KE_NEXT_PROTOCOL, true, proto, 2);
    put_record(c, NTS_KE_AEAD, false, aead, 2);
    for (unsigned i = 0; i < KE_COOKIES; i++) {
        uint8_t cookie[COOKIE_LEN];
        make_cookie(cookie, c->gen, i);
        put_record(c, NTS_KE_COOKIE, false, cookie, COOKIE_LEN);
    }
    put_record(c, NTS_KE_END, true, NULL, 0);
    return c;
}

tls_state_t tls_poll(tls_conn_t *c) {
    return c->fails ? TLS_FAILED : TLS_READY;
}

int tls_write(tls_conn_t *c, const void *buf, size_t len) {
    (void)buf;
    c->written += len;
    return (int)len;
}

int tls_read(tls_conn_t *c, void *buf, size_t len) {
    if (c->written == 0)
        return 0;                   // the server answers once the request came
    size_t n = c->response_len - c->read_pos;
    if (n > len)
        n = len;
    memcpy(buf, c->response + c->read_pos, n);
    c->read_pos += n;
    return (int)n;
}

void tls_close(tls_conn_t *c) {
    free(c);
}

const char *tls_error(const tls_conn_t *c) {
    return c->fails ? "certificate expired" : "";
}

const tls_stats_t *tls_stats(const tls_conn_t *c) {
    return &c->stats;
}

WOLFSSL *tls_session(tls_conn_t *c) {
    return (WOLFSSL *)c;
}

int wolfSSL_export_keying_material(WOLFSSL *ssl, unsigned char *out, size_t outLen,
                                   const char *label, size_t labelLen,
                                   const unsigned char *context, size_t contextLen,
                                   int use_context) {
    const struct tls_conn *c = (const struct tls_conn *)ssl;
    if (outLen != NTS_KEY_LEN || strcmp(label, NTS_KE_EXPORTER_LABEL) ||
        labelLen != strlen(NTS_KE_EXPORTER_LABEL) || contextLen != 5 || !use_context)
        return -1;
    derive_key(c->gen, context[4] == 1, out);
    exported++;
    return WOLFSSL_SUCCESS;
}

// --- fake lwIP: DNS answers at once, UDP goes to the fake NTS server ----------------------------

static const ip_addr_t server_addr = {0x0a000005};

err_t dns_gethostbyname(const char *hostname, ip_addr_t *addr, dns_found_callback found,
                        void *callback_arg) {
    (void)hostname;
    (void)found;
    (void)callback_arg;
    *addr = server_addr;
    return ERR_OK;
}

struct pbuf *pbuf_alloc(pbuf_layer layer, u16_t length, pbuf_type type) {
    (void)layer;
    (void)type;
    struct pbuf *p = malloc(sizeof(*p) + length);
    if (!p)
        return NULL;
    p->payload = p + 1;
    p->tot_len = p->len = length;
    return p;
}

u8_t pbuf_free(struct pbuf *p) {
    free(p);
    return 1;
}

u16_t pbuf_copy_partial(const struct pbuf *p, void *dataptr, u16_t len, u16_t offset) {
    if (offset >= p->len)
        return 0;
    u16_t n = (u16_t)(p->len - offset);
    if (n > len)
        n = len;
    memcpy(dataptr, (const uint8_t *)p->payload + offset, n);
    return n;
}

struct udp_pcb {
    udp_recv_fn recv;
    void *arg;
};

static struct udp_pcb *open_pcb;     // at most one at a time

struct udp_pcb *udp_new_ip_type(u8_t type) {
    (void)type;
    if (open_pcb)
        return NULL;
    open_pcb = calloc(1, sizeof(*open_pcb));
    return open_pcb;
}

void udp_recv(struct udp_pcb *pcb, udp_recv_fn recv, void *recv_arg) {
    pcb->recv = recv;
    pcb->arg = recv_arg;
}

// --- the fake NTS server -------------------------------------------------------------------------

static struct {
    bool silent;                    // drop every request (the queries time out)
    unsigned requests, bad_requests, replies;
    unsigned last_gen;              // the exchange the last good request's cookie came from
    uint8_t last_uid[NTS_NTP_UID_LEN];  // the last good request's Unique Identifier
    uint8_t last_xmt[8];            // and its transmit timestamp
    uint8_t reply[NTS_NTP_PACKET_MAX];
    size_t reply_len;               // a reply waiting to be delivered, or 0
} srv;

static uint16_t get16(const uint8_t *p) {
    return (uint16_t)(p[0] << 8 | p[1]);
}

static size_t pad4(size_t n) {
    return (n + 3) & ~(size_t)3;
}

static uint8_t *put_ef(uint8_t *p, uint16_t type, const uint8_t *body, size_t len) {
    size_t total = 4 + pad4(len);
    p[0] = (uint8_t)(type >> 8);
    p[1] = (uint8_t)type;
    p[2] = (uint8_t)(total >> 8);
    p[3] = (uint8_t)total;
    memset(p + 4, 0, total - 4);
    if (len)
        memcpy(p + 4, body, len);
    return p + total;
}

static int64_t real_now_us(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000000 + tv.tv_usec;
}

// Check a request as a server would (the cookie's keys authenticate it) and queue the reply.
static void serve(const uint8_t *req, size_t len) {
    srv.requests++;
    const uint8_t *uid = NULL, *cookie = NULL, *auth = NULL;
    size_t cookie_len = 0, auth_off = 0;
    for (size_t off = NTS_NTP_HEADER_LEN; off + 4 <= len;) {
        uint16_t type = get16(req + off), elen = get16(req + off + 2);
        if (elen < 4 || off + elen > len)
            break;
        if (type == NTS_EF_UNIQUE_ID && elen == 4 + NTS_NTP_UID_LEN)
            uid = req + off + 4;
        if (type == NTS_EF_COOKIE) {
            cookie = req + off + 4;
            cookie_len = elen - 4u;
        }
        if (type == NTS_EF_AUTHENTICATOR) {
            auth = req + off + 4;
            auth_off = off;
        }
        off += elen;
    }
    if (!uid || !cookie || cookie_len != COOKIE_LEN || !auth) {
        srv.bad_requests++;
        return;
    }
    memcpy(srv.last_uid, uid, sizeof(srv.last_uid));
    memcpy(srv.last_xmt, req + 40, sizeof(srv.last_xmt));
    unsigned gen = cookie[0];
    uint8_t c2s[NTS_KEY_LEN], s2c[NTS_KEY_LEN];
    derive_key(gen, false, c2s);
    derive_key(gen, true, s2c);
    size_t nlen = get16(auth), clen = get16(auth + 2);
    uint8_t siv[16], none[1] = {0};
    memcpy(siv, auth + 4 + pad4(nlen), 16);
    if (clen != 16 || wc_AesSivDecrypt(c2s, NTS_KEY_LEN, req, (word32)auth_off, auth + 4,
                                       (word32)nlen, auth + 4 + pad4(nlen) + 16, 0, siv,
                                       none) != 0) {
        srv.bad_requests++;
        return;
    }
    srv.last_gen = gen;
    if (srv.silent)
        return;

    // Header: NTPv4 server, stratum 2, origin = the request's transmit, receive and transmit now.
    uint8_t *pkt = srv.reply;
    memset(pkt, 0, NTS_NTP_HEADER_LEN);
    pkt[0] = (4 << 3) | 4;
    pkt[1] = 2;
    memcpy(pkt + 12, "\x0a\x00\x00\x01", 4);
    memcpy(pkt + 24, req + 40, 8);
    uint64_t t = nts_ntp_from_unix_us(real_now_us());
    for (int i = 0; i < 8; i++)
        pkt[32 + i] = pkt[40 + i] = (uint8_t)(t >> (56 - 8 * i));
    uint8_t *p = put_ef(pkt + NTS_NTP_HEADER_LEN, NTS_EF_UNIQUE_ID, uid, NTS_NTP_UID_LEN);

    // One new cookie of the same exchange, encrypted.
    uint8_t plain[COOKIE_LEN + 4], fresh[COOKIE_LEN];
    make_cookie(fresh, gen, 100 + srv.replies);
    size_t ptlen = (size_t)(put_ef(plain, NTS_EF_COOKIE, fresh, COOKIE_LEN) - plain);
    size_t ad_len = (size_t)(p - pkt), ctlen = 16 + ptlen;
    size_t total = 4 + 4 + NTS_NTP_NONCE_LEN + pad4(ctlen);
    p[0] = NTS_EF_AUTHENTICATOR >> 8;
    p[1] = NTS_EF_AUTHENTICATOR & 0xff;
    p[2] = (uint8_t)(total >> 8);
    p[3] = (uint8_t)total;
    p[4] = 0;
    p[5] = NTS_NTP_NONCE_LEN;
    p[6] = (uint8_t)(ctlen >> 8);
    p[7] = (uint8_t)ctlen;
    uint8_t *nonce = p + 8, *ct = p + 8 + NTS_NTP_NONCE_LEN;
    memset(nonce, 0x77, NTS_NTP_NONCE_LEN);
    memset(ct, 0, total - 8 - NTS_NTP_NONCE_LEN);
    wc_AesSivEncrypt(s2c, NTS_KEY_LEN, pkt, (word32)ad_len, nonce, NTS_NTP_NONCE_LEN, plain,
                     (word32)ptlen, ct, ct + 16);
    srv.reply_len = ad_len + total;
    srv.replies++;
}

// The query's socket is tied to Wi-Fi, whatever the routes.
static struct netif *wifi = (struct netif *)&wifi;
static const struct netif *tied;
struct netif *route_out_wifi(void) { return wifi; }
void udp_bind_netif(struct udp_pcb *pcb, const struct netif *n) {
    CHECK(pcb == open_pcb);
    tied = n;
}
err_t udp_connect(struct udp_pcb *pcb, const ip_addr_t *to, u16_t port) {
    return pcb == open_pcb && ip_addr_cmp(to, &server_addr) && port == NTS_NTP_PORT ? ERR_OK : ERR_VAL;
}
err_t udp_send(struct udp_pcb *pcb, struct pbuf *p) {
    CHECK(pcb == open_pcb && wifi && tied == wifi);
    serve(p->payload, p->len);
    return ERR_OK;
}

void udp_remove(struct udp_pcb *pcb) {
    if (pcb == open_pcb) {
        free(open_pcb);
        open_pcb = NULL;
        srv.reply_len = 0;          // too late for it
    }
}

// --- driving a sync ------------------------------------------------------------------------------

// Deliver a waiting reply, poll, and move the boot timer when the server is silent (so the
// queries time out). Returns the sync's outcome once it's over.
static unsigned sync_flags;          // the last sync's NTS_SYNC_* flags

static bool forget_in_passes;               // someone asks to forget the keys all the time
static nts_sync_state_t run_sync_ex(const char *host, bool relax, const char **error) {
    sync_flags = 0xff;
    if (!nts_sync_start(host, relax))
        return NTS_SYNC_IDLE;
    for (int i = 0; i < 2000; i++) {
        if (srv.reply_len && open_pcb && open_pcb->recv) {
            struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, (u16_t)srv.reply_len, PBUF_RAM);
            memcpy(p->payload, srv.reply, srv.reply_len);
            srv.reply_len = 0;
            open_pcb->recv(open_pcb->arg, open_pcb, p, &server_addr, NTS_NTP_PORT);
        }
        nts_poll();
        if (forget_in_passes)
            nts_forget_keys();
        int64_t offset, delay;
        nts_sync_state_t st = nts_sync_result(&offset, &delay, error, &sync_flags);
        if (st != NTS_SYNC_RUNNING) {
            if (st == NTS_SYNC_OK)
                CHECK(delay >= 0 && delay < 2000000);
            return st;
        }
        if (srv.silent)
            now_us += 250000;
    }
    return NTS_SYNC_RUNNING;            // never finished
}

static nts_sync_state_t run_sync(const char *host, const char **error) {
    return run_sync_ex(host, false, error);
}

static void reset_server(void) {
    memset(&srv, 0, sizeof(srv));
}

// --- tests ---------------------------------------------------------------------------------------

// Keys from an exchange without date checks: the sync works, then they're dropped, and the next
// sync makes a new exchange (and uses its cookies).
TEST(unchecked_keys_dropped_after_sync) {
    const char *error = NULL;
    reset_server();
    log_clear();
    fake_dates_unchecked = true;
    unsigned opens = tls_opens;
    CHECK_EQ(run_sync("a.example", &error), NTS_SYNC_OK);
    CHECK_EQ(tls_opens, opens + 1);
    CHECK_EQ(srv.replies, NTS_SYNC_SAMPLES);
    CHECK_EQ(srv.bad_requests, 0);
    CHECK_EQ(srv.last_gen, opens + 1);
    CHECK(log_has("certificate dates not checked"));
    CHECK(log_has(DROPPED));

    // The clock is set now: the next exchange checks dates.
    fake_dates_unchecked = false;
    log_clear();
    CHECK_EQ(run_sync("a.example", &error), NTS_SYNC_OK);
    CHECK_EQ(tls_opens, opens + 2);
    CHECK_EQ(srv.last_gen, opens + 2);
    CHECK_EQ(srv.replies, 2 * NTS_SYNC_SAMPLES);
    CHECK_EQ(srv.bad_requests, 0);
    CHECK(!log_has(DROPPED));

    // Those keys were checked: the third sync lives on them.
    log_clear();
    CHECK_EQ(run_sync("a.example", &error), NTS_SYNC_OK);
    CHECK_EQ(tls_opens, opens + 2);
    CHECK_EQ(srv.last_gen, opens + 2);
    if (test_failures)
        log_dump();
}

// Keys from a checked exchange are kept: the second sync uses the cookies it has.
TEST(checked_keys_kept) {
    const char *error = NULL;
    reset_server();
    log_clear();
    fake_dates_unchecked = false;
    unsigned opens = tls_opens;
    CHECK_EQ(run_sync("b.example", &error), NTS_SYNC_OK);
    CHECK_EQ(tls_opens, opens + 1);
    CHECK(!log_has("certificate dates not checked"));
    CHECK_EQ(run_sync("b.example", &error), NTS_SYNC_OK);
    CHECK_EQ(tls_opens, opens + 1);
    CHECK_EQ(srv.replies, 2 * NTS_SYNC_SAMPLES);
    CHECK_EQ(srv.bad_requests, 0);
    CHECK_EQ(srv.last_gen, opens + 1);
    CHECK(!log_has(DROPPED));
}

// A sync that fails (no reply) doesn't set the clock, so unchecked keys stay for the next try;
// the first sync that succeeds drops them.
TEST(failed_sync_keeps_unchecked_keys) {
    const char *error = NULL;
    reset_server();
    log_clear();
    fake_dates_unchecked = true;
    unsigned opens = tls_opens;
    srv.silent = true;
    CHECK_EQ(run_sync("c.example", &error), NTS_SYNC_FAILED);
    // The sync's error is the last query's (it was copied onto itself: empty before #487).
    CHECK(error && !strcmp(error, "no reply within 5 s"));
    CHECK(log_has("no reply within 5 s"));
    CHECK_EQ(tls_opens, opens + 1);
    CHECK_EQ(srv.requests, NTS_SYNC_SAMPLES);
    CHECK(!log_has(DROPPED));

    // The server answers again: no new exchange for this sync (same keys, cookies left) ...
    fake_dates_unchecked = false;
    srv.silent = false;
    CHECK_EQ(run_sync("c.example", &error), NTS_SYNC_OK);
    CHECK_EQ(tls_opens, opens + 1);
    CHECK_EQ(srv.last_gen, opens + 1);
    CHECK_EQ(srv.bad_requests, 0);
    CHECK(log_has(DROPPED));

    // ... and the one after it makes one.
    CHECK_EQ(run_sync("c.example", &error), NTS_SYNC_OK);
    CHECK_EQ(tls_opens, opens + 2);
    CHECK_EQ(srv.last_gen, opens + 2);
    if (test_failures)
        log_dump();
}

// A request's Unique Identifier, nonce and transmit timestamp go out in the clear: each is one
// call to random_bytes() (wolfCrypt's DRBG on the board), three per request.
TEST(forgetting_the_keys) {
    const char *error = NULL;
    reset_server();
    fake_dates_unchecked = false;
    memset(wiped, 0, sizeof(wiped));
    // Asked for in every pass of an exchange and its queries, it leaves them their keys.
    forget_in_passes = true;
    CHECK_EQ(run_sync("forget.example", &error), NTS_SYNC_OK);
    forget_in_passes = false;
    // Freed afterwards, and all that held cookies was wiped: the answer, the packets.
    nts_forget_keys();
    CHECK_EQ(heap_tag_used(HEAP_TIME), 0);
    CHECK_EQ(wipes_of(NTS_KE_RESPONSE_MAX), 1);
    CHECK_EQ(wipes_of(2 * NTS_NTP_PACKET_MAX), NTS_SYNC_SAMPLES);
    CHECK_EQ(wipes_of(sizeof(nts_ntp_reply_t)), NTS_SYNC_SAMPLES);
    CHECK(n_wiped > 2 * NTS_SYNC_SAMPLES + 1);
}

TEST(request_fields_come_from_random_bytes) {
    const char *error = NULL;
    reset_server();
    log_clear();
    fake_dates_unchecked = false;
    unsigned calls = random_calls;
    CHECK_EQ(run_sync("e.example", &error), NTS_SYNC_OK);
    CHECK_EQ(random_calls - calls, 3 * srv.requests);
    CHECK(counts_up(srv.last_uid, sizeof(srv.last_uid)));
    CHECK(counts_up(srv.last_xmt, sizeof(srv.last_xmt)));
    // The xmt call follows the nonce's (16 bytes), which follows the uid's.
    CHECK_EQ((uint8_t)(srv.last_xmt[0] - srv.last_uid[0]), NTS_NTP_UID_LEN + NTS_NTP_NONCE_LEN);
}

// No random bytes: each query ends before anything is sent, its cookie unspent, so the next
// sync goes on with the same keys and cookies.
TEST(no_random_bytes_sends_nothing_and_keeps_the_cookies) {
    const char *error = NULL;
    reset_server();
    log_clear();
    fake_dates_unchecked = false;
    CHECK_EQ(run_sync("f.example", &error), NTS_SYNC_OK);    // keys and cookies
    unsigned opens = tls_opens, requests = srv.requests;
    random_fail = true;
    CHECK_EQ(run_sync("f.example", &error), NTS_SYNC_FAILED);
    random_fail = false;
    CHECK(error && !strcmp(error, "no random bytes for the request"));
    CHECK_EQ(srv.requests, requests);
    CHECK_EQ(run_sync("f.example", &error), NTS_SYNC_OK);
    CHECK_EQ(tls_opens, opens);                 // no new exchange: the cookies were kept
    CHECK_EQ(srv.bad_requests, 0);
    if (test_failures)
        log_dump();
}

// #488: a key exchange refused on certificate dates alone fails the sync with
// NTS_SYNC_DATES_REFUSED; the retry with relax_dates makes a new exchange that asks the TLS
// connection for it, succeeds with NTS_SYNC_DATES_UNCHECKED, and its keys are dropped after it.
TEST(dates_refused_then_relaxed) {
    const char *error = NULL;
    reset_server();
    log_clear();
    fake_dates_unchecked = false;
    // Keys from a checked exchange first: the relaxed retry must not live on them.
    CHECK_EQ(run_sync("d.example", &error), NTS_SYNC_OK);
    CHECK_EQ(sync_flags, 0u);
    unsigned opens = tls_opens;

    fake_refuse_dates = true;
    CHECK_EQ(run_sync_ex("e.example", false, &error), NTS_SYNC_FAILED);
    CHECK(sync_flags & NTS_SYNC_DATES_REFUSED);
    CHECK(!last_relax_dates);
    CHECK(error && strstr(error, "certificate expired"));
    CHECK_EQ(tls_opens, opens + 1);

    log_clear();
    CHECK_EQ(run_sync_ex("e.example", true, &error), NTS_SYNC_OK);
    CHECK(last_relax_dates);
    CHECK_EQ(tls_opens, opens + 2);
    CHECK_EQ(sync_flags, NTS_SYNC_DATES_UNCHECKED);
    CHECK(log_has("certificate dates not checked (retry with the clock unverified)"));
    CHECK(log_has(DROPPED));

    // A relaxed start makes a new exchange even with good keys for the host.
    fake_refuse_dates = false;
    CHECK_EQ(run_sync("e.example", &error), NTS_SYNC_OK);      // new keys, checked
    CHECK_EQ(tls_opens, opens + 3);
    CHECK_EQ(sync_flags, 0u);
    CHECK_EQ(run_sync_ex("e.example", true, &error), NTS_SYNC_OK);
    CHECK_EQ(tls_opens, opens + 4);
    CHECK(last_relax_dates);
    // Its chain passed the dates (nothing refused them), yet it was relaxed: never strict, so
    // it can't move the floor.
    CHECK_EQ(sync_flags, NTS_SYNC_DATES_UNCHECKED);

    // A failure that isn't on dates doesn't say dates.
    srv.silent = true;
    CHECK_EQ(run_sync("e.example", &error), NTS_SYNC_FAILED);
    CHECK_EQ(sync_flags & NTS_SYNC_DATES_REFUSED, 0u);
    srv.silent = false;
    if (test_failures)
        log_dump();
}

// #1185: a new board trusts no root. The sync fails, says what adds the server's, and isn't one
// refused on dates, so it is not tried again with dates waived.
TEST(no_trusted_root_says_what_to_run) {
    const char *error = NULL;
    fake_untrusted = true;
    CHECK_EQ(run_sync("u.example", &error), NTS_SYNC_FAILED);
    CHECK(error && strstr(error, "run 'tls roots add u.example:4460' as root") != NULL);
    CHECK_EQ(sync_flags & NTS_SYNC_DATES_REFUSED, 0u);
    // The longest host name still leaves the command whole.
    char host[64];
    memset(host, 'h', sizeof(host) - 1);
    host[sizeof(host) - 1] = '\0';
    CHECK_EQ(run_sync(host, &error), NTS_SYNC_FAILED);
    CHECK(error && strstr(error, "hhh:4460' as root") != NULL);
    // An approved list that wasn't used: the connection's own words, not the advice (#1831).
    fake_unused = "no SD card";
    CHECK_EQ(run_sync("u.example", &error), NTS_SYNC_FAILED);
    CHECK(error && !strstr(error, "tls roots add"));
    fake_unused = NULL;
    // One was left out for its dates: the clock is named too, while nothing has confirmed it. The
    // command stays, whole even with the longest name.
    fake_refuse_dates = true;
    for (int verified = 0; verified < 2; verified++) {
        clock_verified = verified;
        CHECK_EQ(run_sync(host, &error), NTS_SYNC_FAILED);
        CHECK(error && strstr(error, "run 'tls roots add hhh") && strstr(error, "hhh:4460' as root"));
        CHECK_EQ(error && strstr(error, "check the clock") != NULL, !verified);
        CHECK(sync_flags & NTS_SYNC_DATES_REFUSED);
    }
    clock_verified = false;
    fake_refuse_dates = false;
    fake_untrusted = false;
}

TEST_MAIN(
    RUN(no_trusted_root_says_what_to_run);
    RUN(unchecked_keys_dropped_after_sync);
    RUN(dates_refused_then_relaxed);
    RUN(checked_keys_kept);
    RUN(failed_sync_keeps_unchecked_keys);
    RUN(forgetting_the_keys);
    RUN(request_fields_come_from_random_bytes);
    RUN(no_random_bytes_sends_nothing_and_keeps_the_cookies);
)
