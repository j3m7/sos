// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Several time syncs one after another: src/time/timesync.c over the real nts.c, nts_ke.c,
// nts_ntp.c, timetrust.c, tls/tls_admit.c and core/history.c (docs/design/time-trust.md §3.3).
//
// The fakes: a TLS connection that decides on the certificate's dates as tls.c's verify_cb() does,
// an NTS server that gives the time a test chooses, and the history sector in RAM. A board
// without the RTC. timesync.c keeps its state, so the tests run in order, each from the last's end.

#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#include "core/heaptag.h"
#include "core/keyprov.h"
#include "core/board.h"
#include "core/history.h"
#include "core/log.h"
#include "core/random.h"
#include "core/settings.h"
#include "core/stackmon.h"
#include "lwip/dns.h"
#include "lwip/udp.h"
#include "net/resolve.h"
#include "net/route_out.h"
#include "pico/aon_timer.h"
#include "pico/time.h"
#include "time/nts.h"
#include "time/nts_ke.h"
#include "time/nts_ntp.h"
#include "time/rtc.h"
#include "time/timeconv.h"
#include "time/timesync.h"
#include "time/timetrust.h"
#include "time/tzzone.h"
#include "tls/tls.h"
#include <wolfssl/ssl.h>
#include <wolfssl/wolfcrypt/aes.h>

#include "test.h"

// --- the dates (Unix seconds, UTC) -------------------------------------------------------------

#define DAY       86400LL
#define BUILD     1790812800LL  // 2026-10-01 00:00: SOS_BUILD_EPOCH (set in CMake to the same)
#define FLOOR     1797724800LL  // 2026-12-20 00:00: the last verified time
#define TRUE_NOW  1798027200LL  // 2026-12-23 12:00: the real time
#define NEW_FROM  1794700800LL  // 2026-11-15 00:00: the server's certificate
#define NEW_UNTIL 1802476800LL  // 2027-02-13 00:00

_Static_assert(SOS_BUILD_EPOCH == BUILD, "the build time of the story");

// --- clocks ---------------------------------------------------------------------------------------

void keyprov_wipe(void *p, size_t len) { memset(p, 0, len); }

static uint64_t boot_us = 5 * 1000000;      // the boot timer
static bool wall_set;
static int64_t wall_at_set_us;              // the wall clock when it was set...
static uint64_t boot_at_set_us;             // ...and the boot timer then

uint64_t time_us_64(void) {
    return boot_us;
}

void busy_wait_us(uint64_t us) {
    boot_us += us;
}

// timesync.c and nts.c are compiled with gettimeofday/settimeofday renamed to these (CMake).
int fake_gettimeofday(struct timeval *tv, void *tz) {
    (void)tz;
    int64_t t = wall_set ? wall_at_set_us + (int64_t)(boot_us - boot_at_set_us) : (int64_t)boot_us;
    tv->tv_sec = (time_t)(t / 1000000);
    tv->tv_usec = (suseconds_t)(t % 1000000);
    return 0;
}

int fake_settimeofday(const struct timeval *tv, const struct timezone *tz) {
    (void)tz;
    wall_set = true;
    wall_at_set_us = (int64_t)tv->tv_sec * 1000000 + tv->tv_usec;
    boot_at_set_us = boot_us;
    return 0;
}

static int64_t board_clock_s(void) {
    struct timeval tv;
    fake_gettimeofday(&tv, NULL);
    return tv.tv_sec;
}

// The always-on timer: whole milliseconds, and a warm restart leaves it running.
static bool aon_running;
static int64_t aon_at_set_ms;
static uint64_t aon_boot_at_set_us;
bool aon_timer_is_running(void) { return aon_running; }
bool aon_timer_set_time(const struct timespec *ts) {
    aon_at_set_ms = (int64_t)ts->tv_sec * 1000 + ts->tv_nsec / 1000000;
    aon_boot_at_set_us = boot_us;
    return true;
}
bool aon_timer_start(const struct timespec *ts) { aon_running = true; return aon_timer_set_time(ts); }
bool aon_timer_get_time(struct timespec *ts) {
    int64_t ms = aon_at_set_ms + (int64_t)(boot_us - aon_boot_at_set_us) / 1000;
    ts->tv_sec = (time_t)(ms / 1000);
    ts->tv_nsec = (long)(ms % 1000) * 1000000;
    return true;
}

// --- the board: no RTC, default settings, a history sector ---------------------------------------

bool rtc_init(void) { return false; }
rtc_status_t rtc_read(int64_t *t) { (void)t; return RTC_ABSENT; }
bool rtc_write(int64_t t) { (void)t; return false; }
bool rtc_bus_pulled_up(void) { return false; }
bool rtc_battery_low(void) { return false; }
bool rtc_read_offset(int *steps) { (void)steps; return false; }
bool rtc_write_offset(int steps) { (void)steps; return false; }
uint8_t rtc_load(void) { return 0; }
uint8_t rtc_load_found(void) { return 0; }
uint8_t rtc_load_board(void) { return 0; }
const char *rtc_status_str(rtc_status_t st) { (void)st; return "no rtc"; }

static sos_config_t cfg;                    // ntp_sync_hours 0 (the default), no server set
const sos_config_t *settings(void) { return &cfg; }
bool board_radio_ok(void) { return true; }
void tzzone_print_local(shell_t *sh, int64_t t) { (void)sh; (void)t; }
size_t stackmon_peak(void) { return 0; }
size_t stackmon_size(void) { return 0; }

// The history sector: RAM, with flash's rules, through the real history_append().
static uint8_t sector[HISTORY_SECTOR];
static const uint8_t *store_read(void *ctx) { (void)ctx; return sector; }
static bool store_program(void *ctx, unsigned page, const uint8_t *data) {
    (void)ctx;
    for (unsigned i = 0; i < HISTORY_PAGE; i++)
        sector[page * HISTORY_PAGE + i] &= data[i];
    return true;
}
static bool store_erase(void *ctx) { (void)ctx; memset(sector, 0xff, sizeof(sector)); return true; }
static const history_store_t store = {NULL, store_read, store_program, store_erase};

const uint8_t *history_sector(void) { return sector; }
int history_rtc_begin(uint32_t t, int cal_steps, uint8_t load) {
    history_rec_t rec = {.kind = HISTORY_KIND_RTC, .cal_steps = (int8_t)cal_steps, .rtc_load = load,
                         .wall = t};
    return history_append(&store, &rec);
}
void history_rtc_done(int slot) { if (slot >= 0) history_confirm(&store, (unsigned)slot); }
void history_rtc_by_hand(uint32_t t, int cal_steps, uint8_t load) {
    history_rec_t rec = {.kind = HISTORY_KIND_RTC, .cal_steps = (int8_t)cal_steps, .rtc_load = load,
                         .uptime_s = HISTORY_RTC_BY_HAND, .wall = t};
    history_append(&store, &rec);
}
bool history_nts_floor(uint32_t t, bool reset) {        // as src/core/history_board.c
    history_rec_t rec = {.kind = HISTORY_KIND_NTS, .uptime_s = reset ? HISTORY_NTS_RESET : 0,
                         .wall = t};
    return history_append(&store, &rec) >= 0;
}

static int64_t flash_floor(void) {          // the newest NTS floor record in the sector
    history_rec_t r;
    return history_list(sector, HISTORY_KIND_NTS, &r, 1) == 1 ? (int64_t)r.wall : 0;
}

// --- output ---------------------------------------------------------------------------------------

void log_msg(int priority, const char *fmt, ...) {
    (void)priority;
    va_list ap;
    va_start(ap, fmt);
    printf("    log: ");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
}

static bool at_line_start = true;
void shell_printf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    for (const char *p = buf; *p; p++) {
        if (at_line_start)
            printf("    timectl> ");
        putchar(*p);
        at_line_start = *p == '\n';
    }
}

// --- nts.c's other needs (as tests/test_nts_sync.c) ----------------------------------------------

err_t net_resolve_wifi(const char *name, ip_addr_t *addr, dns_found_callback found, void *arg) {
    return dns_gethostbyname(name, addr, found, arg);
}
const char *net_resolve_refused(void) { return "DNS lookup refused"; }

static uint8_t random_next;
bool random_bytes(void *ctx, uint8_t *out, size_t len) {
    (void)ctx;
    for (size_t i = 0; i < len; i++)
        out[i] = random_next++;
    return true;
}

static void fake_tag(const uint8_t *key, const uint8_t *ad, size_t adlen, const uint8_t *nonce,
                     size_t nlen, const uint8_t *pt, size_t ptlen, uint8_t tag[16]) {
    uint64_t h = 1469598103934665603ULL;
    const uint8_t *parts[4] = {key, ad, nonce, pt};
    size_t lens[4] = {NTS_KEY_LEN, adlen, nlen, ptlen};
    for (int k = 0; k < 4; k++) {
        for (size_t i = 0; i < lens[k]; i++)
            h = (h ^ parts[k][i]) * 1099511628211ULL;
        h = (h ^ 0xff) * 1099511628211ULL;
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

static void derive_key(unsigned gen, bool s2c, uint8_t key[NTS_KEY_LEN]) {
    for (unsigned i = 0; i < NTS_KEY_LEN; i++)
        key[i] = (uint8_t)(0x31 + i * 7 + gen * 13 + (s2c ? 0x80u : 0));
}

// --- who answers: the peer's certificate and the time its NTS server gives ------------------------

static struct {
    int64_t not_before, not_after;  // the certificate (chain) it shows
    int64_t time_s;                 // what its NTS server answers; 0: the real time
    bool unreadable;                // its dates can't be read
    unsigned nak_at;                // the request, counted from 1, that gets an NTS NAK...
    bool silent;                    // no query is answered
    unsigned nak_again;             // (then the one, counted from there, that gets another)
    int64_t next_time_s;            // ...and the time served after it (same rule)
} peer;

static int64_t true_now_us(void) {
    return TRUE_NOW * 1000000 + (int64_t)boot_us;
}

// --- fake TLS: tls.c's date decision (verify_cb()) over the server's certificate ------

struct tls_conn {
    unsigned gen;
    bool fails;
    tls_stats_t stats;
    uint8_t response[1024];
    size_t response_len, read_pos;
    size_t written;
};

static unsigned tls_opens;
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

static void make_cookie(uint8_t cookie[COOKIE_LEN], unsigned gen, unsigned serial) {
    memset(cookie, (int)(0xa0 + serial % 32), COOKIE_LEN);
    cookie[0] = (uint8_t)gen;
}

tls_conn_t *tls_open_ex(const char *host, uint16_t port, const tls_opts_t *o,
                        uint32_t timeout_ms, tls_use_t use) {
    (void)host;
    (void)timeout_ms;
    if (port != NTS_KE_PORT || !o || use != TLS_SYSTEM || !o->tls13_only)
        return NULL;
    struct tls_conn *c = calloc(1, sizeof(*c));
    if (!c)
        return NULL;
    c->gen = ++tls_opens;
    c->stats.handshake_us = 50000;
    c->stats.chain_from = peer.unreadable ? 0 : peer.not_before;
    c->stats.chain_until = peer.unreadable ? 0 : peer.not_after;
    // wolfSSL compares the dates with the board's clock (time(): 1970 while it isn't set).
    int64_t clock = board_clock_s();
    bool date_error = clock < peer.not_before || clock > peer.not_after;
    bool waived = tls_dates_waived(use, timesync_clock_set(), o->relax_dates);    // the real one
    c->stats.dates_unchecked = waived;
    if (date_error && !waived) {
        c->fails = true;
        c->stats.dates_refused = true;
    }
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

tls_state_t tls_poll(tls_conn_t *c) { return c->fails ? TLS_FAILED : TLS_READY; }
int tls_write(tls_conn_t *c, const void *buf, size_t len) { (void)buf; c->written += len; return (int)len; }
int tls_read(tls_conn_t *c, void *buf, size_t len) {
    if (c->written == 0)
        return 0;
    size_t n = c->response_len - c->read_pos;
    if (n > len)
        n = len;
    memcpy(buf, c->response + c->read_pos, n);
    c->read_pos += n;
    return (int)n;
}
void tls_close(tls_conn_t *c) { free(c); }
const char *tls_error(const tls_conn_t *c) { return c->fails ? "certificate expired" : ""; }
const tls_stats_t *tls_stats(const tls_conn_t *c) { return &c->stats; }
WOLFSSL *tls_session(tls_conn_t *c) { return (WOLFSSL *)c; }

int wolfSSL_export_keying_material(WOLFSSL *ssl, unsigned char *out, size_t outLen,
                                   const char *label, size_t labelLen,
                                   const unsigned char *context, size_t contextLen,
                                   int use_context) {
    (void)label; (void)labelLen; (void)use_context;
    const struct tls_conn *c = (const struct tls_conn *)ssl;
    if (outLen != NTS_KEY_LEN || contextLen != 5)
        return -1;
    derive_key(c->gen, context[4] == 1, out);
    return WOLFSSL_SUCCESS;
}

// --- fake lwIP and the NTS server (as tests/test_nts_sync.c; the time is the peer's) --------------

static const ip_addr_t server_addr = {0x0a000005};

err_t dns_gethostbyname(const char *hostname, ip_addr_t *addr, dns_found_callback found,
                        void *callback_arg) {
    (void)hostname; (void)found; (void)callback_arg;
    *addr = server_addr;
    return ERR_OK;
}

struct pbuf *pbuf_alloc(pbuf_layer layer, u16_t length, pbuf_type type) {
    (void)layer; (void)type;
    struct pbuf *p = malloc(sizeof(*p) + length);
    if (!p)
        return NULL;
    p->payload = p + 1;
    p->tot_len = p->len = length;
    return p;
}
u8_t pbuf_free(struct pbuf *p) { free(p); return 1; }
u16_t pbuf_copy_partial(const struct pbuf *p, void *dataptr, u16_t len, u16_t offset) {
    if (offset >= p->len)
        return 0;
    u16_t n = (u16_t)(p->len - offset);
    if (n > len)
        n = len;
    memcpy(dataptr, (const uint8_t *)p->payload + offset, n);
    return n;
}

struct udp_pcb { udp_recv_fn recv; void *arg; };
static struct udp_pcb *open_pcb;
struct udp_pcb *udp_new_ip_type(u8_t type) {
    (void)type;
    if (open_pcb)
        return NULL;
    open_pcb = calloc(1, sizeof(*open_pcb));
    return open_pcb;
}
void udp_recv(struct udp_pcb *pcb, udp_recv_fn recv, void *recv_arg) { pcb->recv = recv; pcb->arg = recv_arg; }

static uint8_t srv_reply[NTS_NTP_PACKET_MAX];
static size_t srv_reply_len;
static unsigned srv_replies;

static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static size_t pad4(size_t n) { return (n + 3) & ~(size_t)3; }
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

static void serve(const uint8_t *req, size_t len) {
    if (peer.silent)
        return;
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
    if (!uid || !cookie || cookie_len != COOKIE_LEN || !auth)
        return;
    unsigned gen = cookie[0];
    uint8_t c2s[NTS_KEY_LEN], s2c[NTS_KEY_LEN];
    derive_key(gen, false, c2s);
    derive_key(gen, true, s2c);
    size_t nlen = get16(auth), clen = get16(auth + 2);
    uint8_t siv[16], none[1] = {0};
    memcpy(siv, auth + 4 + pad4(nlen), 16);
    if (clen != 16 || wc_AesSivDecrypt(c2s, NTS_KEY_LEN, req, (word32)auth_off, auth + 4,
                                       (word32)nlen, auth + 4 + pad4(nlen) + 16, 0, siv,
                                       none) != 0)
        return;

    uint8_t *pkt = srv_reply;
    memset(pkt, 0, NTS_NTP_HEADER_LEN);
    pkt[0] = (4 << 3) | 4;
    pkt[1] = 2;
    memcpy(pkt + 12, "\x0a\x00\x00\x01", 4);
    memcpy(pkt + 24, req + 40, 8);
    if (peer.nak_at && --peer.nak_at == 0) {
        peer.nak_at = peer.nak_again;
        peer.nak_again = 0;
        pkt[1] = 0;
        memcpy(pkt + 12, "NTSN", 4);
        srv_reply_len = (size_t)(put_ef(pkt + NTS_NTP_HEADER_LEN, NTS_EF_UNIQUE_ID, uid,
                                        NTS_NTP_UID_LEN) - pkt);
        peer.time_s = peer.next_time_s;
        peer.not_before = NEW_FROM;
        peer.not_after = NEW_UNTIL;
        return;
    }
    // The time: the peer's choice, or the real time.
    int64_t answer_us = peer.time_s ? peer.time_s * 1000000 : true_now_us();
    uint64_t t = nts_ntp_from_unix_us(answer_us);
    for (int i = 0; i < 8; i++)
        pkt[32 + i] = pkt[40 + i] = (uint8_t)(t >> (56 - 8 * i));
    uint8_t *p = put_ef(pkt + NTS_NTP_HEADER_LEN, NTS_EF_UNIQUE_ID, uid, NTS_NTP_UID_LEN);

    uint8_t plain[COOKIE_LEN + 4], fresh[COOKIE_LEN];
    make_cookie(fresh, gen, 100 + srv_replies);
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
    srv_reply_len = ad_len + total;
    srv_replies++;
}

// The query's socket is tied to Wi-Fi, whatever the routes.
static struct netif *wifi = (struct netif *)&wifi;
static const struct netif *tied;
struct netif *route_out_wifi(void) { return wifi; }
static unsigned default_route = FW_WIFI;
unsigned route_out_default(void) { return default_route; }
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
        srv_reply_len = 0;
    }
}

// --- the main loop, until the running sync is over ------------------------------------------------

static void run_until_idle(void) {
    for (int i = 0; i < 20000; i++) {        // 20 s: a request for new keys is acted on after 5
        if (srv_reply_len && open_pcb && open_pcb->recv) {
            struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, (u16_t)srv_reply_len, PBUF_RAM);
            memcpy(p->payload, srv_reply, srv_reply_len);
            srv_reply_len = 0;
            open_pcb->recv(open_pcb->arg, open_pcb, p, &server_addr, NTS_NTP_PORT);
        }
        timesync_poll();                    // main.c's order: timesync, then nts
        nts_poll();
        timesync_info_t info;
        timesync_info(&info);
        if (!info.syncing) {
            timesync_poll();
            return;
        }
        boot_us += peer.silent ? 250000 : 1000;
    }
    printf("    (the sync never ended)\n");
    test_failures++;
}

static bool sync_from(int64_t from, int64_t until, int64_t time_s) {
    peer.not_before = from;
    peer.not_after = until;
    peer.time_s = time_s;
    boot_us += 60 * 1000000ull;
    if (!timesync_request_nts())
        return false;
    run_until_idle();
    timesync_info_t info;
    timesync_info(&info);
    return !info.failed_why || !*info.failed_why;
}

static bool failed_with(const char *part) {
    timesync_info_t info;
    timesync_info(&info);
    return info.failed_why && strstr(info.failed_why, part);
}

static bool clock_near(int64_t t) {
    return board_clock_s() >= t && board_clock_s() < t + 600;
}

// A boot with the always-on timer stopped (power was off), or running at `t` and 250 ms.
static void boot_with_aon(bool running, int64_t t) {
    wall_set = false;                       // gettimeofday() starts again from 1970
    aon_running = running;
    aon_timer_set_time(&(struct timespec){.tv_sec = (time_t)t, .tv_nsec = 250 * 1000000});
    timesync_boot();
}

// Without an RTC a warm restart goes on from the time before it, to the millisecond, and the clock
// counts as not set all the same. A stopped timer or an impossible time gives nothing.
TEST(a_warm_restart_keeps_the_time_unconfirmed) {
    struct timeval tv;
    boot_with_aon(false, TRUE_NOW);
    CHECK(!wall_set && !timesync_clock_set());
    boot_with_aon(true, BUILD - 1);
    CHECK(!wall_set && !timesync_clock_set());
    boot_with_aon(true, TIMETRUST_LATEST + 1);
    CHECK(!wall_set && !timesync_clock_set());
    boot_with_aon(true, TRUE_NOW);
    fake_gettimeofday(&tv, NULL);
    CHECK_EQ(tv.tv_sec, TRUE_NOW);
    CHECK_EQ(tv.tv_usec, 250000);
    CHECK(!timesync_clock_set() && !timesync_clock_checked() && !timesync_clock_verified());
    timesync_info_t info;
    timesync_info(&info);
    CHECK(!info.source);
}

// A clock that is set is kept in the always-on timer too, for the next restart.
TEST(a_set_clock_outlives_a_warm_restart) {
    int64_t before = board_clock_s();
    wall_set = false;
    boot_us += 3000000;
    timesync_boot();
    CHECK(board_clock_s() >= before + 2 && board_clock_s() <= before + 3);
}

// The clock isn't set, so dates aren't checked: the time is taken, and the floor stays.
TEST(the_first_sync_sets_the_clock_only) {
    memset(sector, 0xff, sizeof(sector));
    history_nts_floor((uint32_t)FLOOR, false);
    boot_with_aon(true, FLOOR + DAY / 8);   // a warm restart: a time that fits, but not a set clock
    CHECK(!timesync_clock_set());
    CHECK_EQ(timesync_floor(), FLOOR);
    // Also when the server asks for new keys twice meanwhile.
    peer.nak_at = 2;
    peer.nak_again = 2;
    peer.next_time_s = FLOOR + DAY / 4;
    CHECK(sync_from(NEW_FROM, NEW_UNTIL, FLOOR + DAY / 4));
    CHECK_EQ(tls_opens, 2);
    CHECK(clock_near(FLOOR + DAY / 4));
    CHECK_EQ(timesync_floor(), FLOOR);
    CHECK_EQ(flash_floor(), FLOOR);
}

// A story from a board's start: timesync.c's own variables are as at power-up only until a sync, so
// each runs in a process of its own, forked before the first.
static void in_a_child(void (*story)(void)) {
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        test_failures = 0;
        story();
        fflush(stdout);
        _exit(test_failures ? 1 : 0);
    }
    int status = -1;
    CHECK(pid > 0 && waitpid(pid, &status, 0) == pid);
    CHECK_EQ(status, 0);
}

// One pass of the main loop with the network up, and the sync it starts, if any. The key exchanges.
static unsigned network_pass(void) {
    unsigned opens = tls_opens;
    timesync_network_up();
    run_until_idle();
    return tls_opens - opens;
}

// One pass that starts no sync, with kept keys neither.
static bool asks_nothing(void) {
    timesync_info_t info;
    timesync_network_up();
    timesync_info(&info);
    return !info.syncing;
}

// Started by the board itself: the sync that sets the clock, then one with dates checked, which
// moves the floor, and no third.
static void story_a_second_sync_checks_the_dates(void) {
    memset(sector, 0xff, sizeof(sector));
    history_nts_floor((uint32_t)FLOOR, false);
    CHECK(timesync_floor_reset());              // as if never synced
    boot_with_aon(false, 0);
    peer.not_before = NEW_FROM;
    peer.not_after = NEW_UNTIL;
    peer.time_s = TRUE_NOW;
    CHECK_EQ(network_pass(), 1);
    CHECK(timesync_clock_set() && clock_near(TRUE_NOW));
    CHECK_EQ(timesync_floor(), BUILD);
    CHECK_EQ(network_pass(), 1);
    CHECK(timesync_floor() >= TRUE_NOW && flash_floor() >= TRUE_NOW);
    timeconv_drift_t d;
    timesync_drift(&d);
    CHECK(!d.xosc);                             // nothing measured over the seconds between the two
    boot_us += 3600 * 1000000ull;
    CHECK(asks_nothing());
}
TEST(a_second_sync_checks_the_dates) { in_a_child(story_a_second_sync_checks_the_dates); }

// The second sync fails: the clock stays set, the floor where it was, and it isn't tried again.
static void story_a_second_sync_that_fails_is_let_be(void) {
    CHECK(timesync_floor_reset());
    boot_with_aon(false, 0);
    peer.not_before = NEW_FROM;
    peer.not_after = NEW_UNTIL;
    peer.time_s = TRUE_NOW;
    CHECK_EQ(network_pass(), 1);
    peer.not_after = TRUE_NOW - DAY;
    CHECK_EQ(network_pass(), 1);
    CHECK(failed_with("certificate expired"));
    CHECK(timesync_clock_set() && timesync_clock_verified() && clock_near(TRUE_NOW));
    CHECK_EQ(timesync_floor(), BUILD);
    boot_us += 3600 * 1000000ull;
    CHECK(asks_nothing());
}
TEST(a_second_sync_that_fails_is_let_be) { in_a_child(story_a_second_sync_that_fails_is_let_be); }

// A sync asked for between the two checks the dates itself: no other follows.
static void story_a_sync_asked_for_is_the_second_one(void) {
    boot_with_aon(false, 0);
    peer.not_before = NEW_FROM;
    peer.not_after = NEW_UNTIL;
    peer.time_s = TRUE_NOW;
    CHECK_EQ(network_pass(), 1);
    CHECK(sync_from(NEW_FROM, NEW_UNTIL, TRUE_NOW + 60));
    CHECK(timesync_floor() >= TRUE_NOW);
    CHECK(asks_nothing());
}
TEST(a_sync_asked_for_is_the_second_one) { in_a_child(story_a_sync_asked_for_is_the_second_one); }

// One asked for while the second runs takes it over; asked again, that one is running already.
static void story_a_sync_asked_for_takes_the_second_over(void) {
    boot_with_aon(false, 0);
    peer.not_before = NEW_FROM;
    peer.not_after = NEW_UNTIL;
    peer.time_s = TRUE_NOW;
    CHECK_EQ(network_pass(), 1);
    timesync_network_up();
    CHECK(timesync_request_nts());
    CHECK(!timesync_request_nts());
    run_until_idle();
    CHECK(timesync_floor() >= TRUE_NOW);
    CHECK(asks_nothing());
}
TEST(a_sync_asked_for_takes_the_second_over) { in_a_child(story_a_sync_asked_for_takes_the_second_over); }

// The retry with dates unchecked, of a clock that was set, is followed by none.
static void story_a_relaxed_retry_has_no_second_sync(void) {
    boot_with_aon(false, 0);
    CHECK_EQ(timesync_set_by_hand(NEW_UNTIL + 30 * DAY), TIMESYNC_SET_NO_RTC);
    CHECK(sync_from(NEW_FROM, NEW_UNTIL, TRUE_NOW));
    CHECK(timesync_clock_verified() && clock_near(TRUE_NOW));
    CHECK(asks_nothing());
}
TEST(a_relaxed_retry_has_no_second_sync) { in_a_child(story_a_relaxed_retry_has_no_second_sync); }

// A time set by hand between the two isn't replaced at once.
static void story_a_time_set_by_hand_ends_the_second_sync(void) {
    boot_with_aon(false, 0);
    peer.not_after = NEW_UNTIL;
    CHECK_EQ(network_pass(), 1);
    CHECK_EQ(timesync_set_by_hand(TRUE_NOW + DAY), TIMESYNC_SET_NO_RTC);
    CHECK(asks_nothing());
}
TEST(a_time_set_by_hand_ends_the_second_sync) { in_a_child(story_a_time_set_by_hand_ends_the_second_sync); }

// A time at which the server's certificate isn't valid is refused, before it and after it, and one
// whose dates aren't known.
TEST(a_time_outside_the_certificates_dates) {
    CHECK(!sync_from(FLOOR, FLOOR + DAY, FLOOR - 60));
    CHECK(failed_with("outside the dates"));
    CHECK(!sync_from(FLOOR, FLOOR + DAY, FLOOR + DAY + 60));
    CHECK(failed_with("outside the dates"));
    peer.unreadable = true;
    CHECK(!sync_from(FLOOR, FLOOR + DAY, FLOOR + DAY / 2));
    CHECK(failed_with("couldn't be read"));
    peer.unreadable = false;
    CHECK(clock_near(FLOOR + DAY / 4));
    CHECK_EQ(timesync_floor(), FLOOR);
    CHECK_EQ(flash_floor(), FLOOR);
}

// The server asks for new keys during a sync: only the times got with those count.
TEST(new_keys_start_the_samples_again) {
    unsigned opens = tls_opens;
    peer.nak_at = 2;
    peer.next_time_s = FLOOR + DAY / 3;
    CHECK(sync_from(FLOOR, FLOOR + DAY, FLOOR + 20 * DAY));
    CHECK_EQ(tls_opens, opens + 2);
    CHECK(clock_near(FLOOR + DAY / 3));
    CHECK_EQ(flash_floor(), FLOOR);
}

// With the dates checked and the keys kept, too.
TEST(the_floor_holds_with_dates_checked) {
    CHECK(!sync_from(NEW_FROM, NEW_UNTIL, FLOOR - 2 * DAY));
    CHECK(failed_with("more than a day before the last verified time"));
    CHECK(clock_near(FLOOR + DAY / 3));
}

TEST(a_good_sync_moves_the_floor) {
    CHECK(sync_from(NEW_FROM, NEW_UNTIL, TRUE_NOW));
    CHECK(clock_near(TRUE_NOW));
    CHECK(timesync_floor() >= TRUE_NOW);
    CHECK(flash_floor() >= TRUE_NOW);
}

// Without a periodic sync nothing will use the keys again: they are freed after a sync, one that
// failed too. With one they are kept, until it is turned off.
TEST(keys_are_kept_for_a_periodic_sync_only) {
    CHECK_EQ(cfg.ntp_sync_hours, 0);
    unsigned opens = tls_opens;
    CHECK(sync_from(NEW_FROM, NEW_UNTIL, TRUE_NOW + 60));
    CHECK_EQ(tls_opens, opens + 1);
    CHECK_EQ(heap_tag_used(HEAP_TIME), 0);
    CHECK(!sync_from(NEW_FROM, NEW_UNTIL, FLOOR - 2 * DAY));
    CHECK_EQ(heap_tag_used(HEAP_TIME), 0);
    cfg.ntp_sync_hours = 24;
    CHECK(sync_from(NEW_FROM, NEW_UNTIL, TRUE_NOW + 120));
    CHECK_EQ(tls_opens, opens + 3);
    CHECK(heap_tag_used(HEAP_TIME) >= sizeof(nts_ke_result_t));
    CHECK(sync_from(NEW_FROM, NEW_UNTIL, TRUE_NOW + 180));
    CHECK_EQ(tls_opens, opens + 3);
    timesync_poll();
    CHECK(heap_tag_used(HEAP_TIME) > 0);
    cfg.ntp_sync_hours = 0;                     // `timectl auto off`
    timesync_poll();
    CHECK_EQ(heap_tag_used(HEAP_TIME), 0);
}

// A clock with no time is synced again after a failure: with the keys there are, if the exchange
// worked. A time set by hand ends that wait.
static void story_keys_are_kept_for_a_retry(void) {
    boot_with_aon(false, 0);
    peer.silent = true;
    CHECK(!sync_from(NEW_FROM, NEW_UNTIL, TRUE_NOW));
    CHECK(heap_tag_used(HEAP_TIME) >= sizeof(nts_ke_result_t));
    timesync_poll();
    CHECK(heap_tag_used(HEAP_TIME) > 0);
    CHECK_EQ(timesync_set_by_hand(TRUE_NOW), TIMESYNC_SET_NO_RTC);
    timesync_poll();
    CHECK_EQ(heap_tag_used(HEAP_TIME), 0);
}
TEST(keys_are_kept_for_a_retry) { in_a_child(story_keys_are_kept_for_a_retry); }

// Everyone but root, and scripts, start one sync in five minutes at most; root's doesn't count.
TEST(a_sync_without_root_has_a_gap) {
    CHECK(sync_from(NEW_FROM, NEW_UNTIL, TRUE_NOW + 240));
    CHECK(timesync_request_nts_limited() == NULL);
    const char *why = timesync_request_nts_limited();
    CHECK(why && strstr(why, "0 s ago"));
    run_until_idle();
    boot_us += (TIMESYNC_GAP_S - 1) * 1000000ull;
    CHECK(timesync_request_nts_limited() != NULL);
    CHECK(sync_from(NEW_FROM, NEW_UNTIL, TRUE_NOW + 300));  // root's, at any time
    boot_us += 60 * 1000000ull;
    CHECK(timesync_request_nts());
    why = timesync_request_nts_limited();
    CHECK(why && !strcmp(why, "a sync is already running"));
    run_until_idle();
    CHECK(timesync_request_nts_limited() == NULL);          // the refused one didn't count
    CHECK(timesync_nts_ke_limited() != NULL);               // `nts ke` shares the interval
    run_until_idle();
    boot_us += TIMESYNC_GAP_S * 1000000ull;
    unsigned opens = tls_opens;
    CHECK(timesync_nts_ke_limited() == NULL);
    CHECK_EQ(tls_opens, opens + 1);
    CHECK(timesync_request_nts_limited() != NULL);
    for (int i = 0; i < 500; i++, boot_us += 1000)
        nts_poll();
    nts_forget_keys();
}

// Keys are kept for the next sync, but not past their certificate's end: then new ones are got.
TEST(keys_end_with_their_certificate) {
    cfg.ntp_sync_hours = 24;
    CHECK(sync_from(NEW_FROM, NEW_UNTIL, TRUE_NOW + 540));
    unsigned opens = tls_opens;
    CHECK(sync_from(NEW_FROM, NEW_UNTIL, TRUE_NOW + 600));
    CHECK_EQ(tls_opens, opens);
    boot_us += (uint64_t)(NEW_UNTIL + DAY - board_clock_s()) * 1000000;
    CHECK(sync_from(NEW_UNTIL - DAY, NEW_UNTIL + 90 * DAY, NEW_UNTIL + DAY));
    CHECK_EQ(tls_opens, opens + 1);
    CHECK(clock_near(NEW_UNTIL + DAY));
    cfg.ntp_sync_hours = 0;
    timesync_poll();
}

// Root forgets a floor that is wrong; a sync refused because of it works again.
// lwIP's client can't be tied to Wi-Fi.
TEST(no_sntp_through_a_tunnel) {
    default_route = FW_WG;
    const char *why = timesync_request_sntp();
    CHECK(why && strstr(why, "default route isn't Wi-Fi's"));
    default_route = FW_WIFI;
}

TEST(a_reset_forgets_the_floor) {
    CHECK_EQ(timesync_set_by_hand(TRUE_NOW), TIMESYNC_SET_NO_RTC);
    CHECK(!sync_from(NEW_FROM, NEW_UNTIL, TRUE_NOW));
    CHECK(failed_with("more than a day before the last verified time"));
    CHECK(timesync_floor_reset());
    CHECK_EQ(timesync_floor(), BUILD);
    CHECK_EQ(flash_floor(), BUILD);             // so the next boot reads it as none
    history_rec_t r;
    CHECK(history_list(sector, HISTORY_KIND_NTS, &r, 1) == 1 && r.uptime_s == HISTORY_NTS_RESET);
    CHECK(sync_from(NEW_FROM, NEW_UNTIL, TRUE_NOW));
    CHECK(clock_near(TRUE_NOW));
    CHECK(flash_floor() >= TRUE_NOW);
}

TEST_MAIN(
    RUN(a_warm_restart_keeps_the_time_unconfirmed);
    RUN(a_second_sync_checks_the_dates);
    RUN(a_second_sync_that_fails_is_let_be);
    RUN(a_time_set_by_hand_ends_the_second_sync);
    RUN(a_sync_asked_for_is_the_second_one);
    RUN(a_sync_asked_for_takes_the_second_over);
    RUN(keys_are_kept_for_a_retry);
    RUN(a_relaxed_retry_has_no_second_sync);
    RUN(the_first_sync_sets_the_clock_only);
    RUN(a_time_outside_the_certificates_dates);
    RUN(new_keys_start_the_samples_again);
    RUN(the_floor_holds_with_dates_checked);
    RUN(a_good_sync_moves_the_floor);
    RUN(keys_are_kept_for_a_periodic_sync_only);
    RUN(a_sync_without_root_has_a_gap);
    RUN(keys_end_with_their_certificate);
    RUN(no_sntp_through_a_tunnel);
    RUN(a_reset_forgets_the_floor);
    RUN(a_set_clock_outlives_a_warm_restart);
)
