// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "time/nts.h"
#include "core/board.h"
#include "core/loopwake.h"
#include "net/resolve.h"
#include "net/route_out.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

#include "pico/cyw43_arch.h"
#include "pico/time.h"
#include "lwip/dns.h"
#include "lwip/udp.h"

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/ssl.h>
#include <wolfssl/wolfcrypt/aes.h>

#include "core/heaptag.h"
#include "core/keyprov.h"
#include "core/log.h"
#include "core/random.h"
#include "core/stackmon.h"
#include "time/nts_ke.h"
#include "time/nts_ntp.h"
#include "time/timesync.h"
#include "time/timetrust.h"
#include "tls/tls.h"

#define KE_TIMEOUT_MS    20000  // whole key exchange: DNS, connect, handshake, records
#define QUERY_TIMEOUT_MS 5000   // NTP query: DNS and reply
#define MAX_DELAY_US     (2 * 1000000LL)    // round trips longer than this aren't trusted

// --- key exchange state --------------------------------------------------------------------------

typedef enum { KE_IDLE, KE_RUNNING, KE_DONE, KE_FAILED } ke_state_t;

static struct {
    ke_state_t state;
    char host[64];
    tls_conn_t *tls;
    uint64_t started_us, finished_us;
    uint8_t request[16];
    size_t request_len, request_sent;
    uint8_t *response;              // NTS_KE_RESPONSE_MAX bytes while running
    size_t response_len;
    tls_stats_t stats;              // copied from the TLS connection when it ends
    bool relax_dates;               // certificate dates unchecked on request (nts_sync_start())
    char error[160];
} ke;

// The outcome of the last successful exchange: keys, NTP server and the cookie jar (used one
// per query, replenished from each reply). 2.3 KB of heap from the start of an exchange until
// forget_keys(); NULL: none.
typedef struct {
    nts_ke_result_t result;
    uint8_t key_c2s[NTS_KEY_LEN], key_s2c[NTS_KEY_LEN];
} nts_keys_t;
static nts_keys_t *keys;
static bool have_keys;                  // the exchange is complete: `keys` can be used

static unsigned cookies(void) {
    return have_keys ? keys->result.cookie_count : 0;
}

// --- query state ---------------------------------------------------------------------------------

typedef enum { Q_IDLE, Q_RESOLVING, Q_WAITING, Q_DONE, Q_FAILED } q_state_t;

static struct {
    q_state_t state;
    char server[NTS_KE_SERVER_MAX + 1];
    uint16_t port;
    uint32_t id;                    // DNS callback matches on it (lookups can't be cancelled)
    struct udp_pcb *pcb;
    uint8_t xmt[8], uid[NTS_NTP_UID_LEN];
    int64_t t1_us;                  // system clock when the request was sent
    uint64_t started_us, finished_us;
    unsigned ignored;               // replies that failed a check (ignored, kept waiting)
    bool nak;                       // an NTS NAK came (unauthenticated): counts if nothing valid does
    const char *last_reason;
    // Results.
    int64_t offset_us, delay_us;
    uint8_t stratum;
    char error[96];

    // Written in lwIP context, read in the main loop.
    volatile bool dns_done, dns_ok;
    bool dns_refused;               // lwIP took no lookup (net_resolve_refused())
    ip_addr_t addr;
    volatile bool got;
    volatile uint64_t rx_boot_us;   // boot timer when the reply arrived
    volatile size_t rx_len;
} q;

// The request and the reply, NTS_NTP_PACKET_MAX bytes each, in one heap block (HEAP_TIME) that
// exists only during a query: q_begin() allocates it and q_finish() frees it. q_rx is written
// by q_udp_recv() in lwIP context, which can only run while the query's pcb exists, and
// q_finish() removes the pcb before it frees the block. Once the request is sent, q_tx is the
// scratch space the reply is decrypted into.
static uint8_t *q_rx;                       // the reply, copied in lwIP context
static uint8_t *q_tx;

// Cookies and keys go wiped.
static void wipe_release(void *p, size_t len) {
    if (p)
        keyprov_wipe(p, len);
    heap_release(HEAP_TIME, p);
}

static void q_free_buffers(void) {
    wipe_release(q_rx, 2 * NTS_NTP_PACKET_MAX);     // one block: q_tx is its second half
    q_rx = q_tx = NULL;
}

// --- AES-SIV-CMAC-256 for nts_ntp.c --------------------------------------------------------------

// AEAD_AES_SIV_CMAC_256 (RFC 5297): two AES-128 keys, and the synthetic IV is one block.
_Static_assert(NTS_KEY_LEN == 2 * AES_128_KEY_SIZE && NTS_NTP_TAG_LEN == WC_AES_BLOCK_SIZE,
               "AES-SIV-CMAC-256 sizes");

static bool siv_seal(void *ctx, const uint8_t *ad, size_t adlen, const uint8_t *nonce,
                     size_t noncelen, const uint8_t *pt, size_t ptlen, uint8_t *out) {
    static const uint8_t none[1];
    return wc_AesSivEncrypt(ctx, NTS_KEY_LEN, ad, (word32)adlen, nonce, (word32)noncelen,
                            pt ? pt : none, (word32)ptlen, out, out + NTS_NTP_TAG_LEN) == 0;
}

static bool siv_open(void *ctx, const uint8_t *ad, size_t adlen, const uint8_t *nonce,
                     size_t noncelen, const uint8_t *ct, size_t ctlen, uint8_t *pt) {
    uint8_t siv[NTS_NTP_TAG_LEN];
    memcpy(siv, ct, sizeof(siv));               // the API takes the tag as non-const
    return wc_AesSivDecrypt(ctx, NTS_KEY_LEN, ad, (word32)adlen, nonce, (word32)noncelen,
                            ct + NTS_NTP_TAG_LEN, (word32)(ctlen - NTS_NTP_TAG_LEN), siv,
                            pt) == 0;
}

static bool sync_active(void);

static void forget_keys(void) {
    wipe_release(keys, sizeof(*keys));
    keys = NULL;
    have_keys = false;
}

void nts_forget_keys(void) {
    if (ke.state != KE_RUNNING && q.state != Q_RESOLVING && q.state != Q_WAITING && !sync_active())
        forget_keys();
}

// --- key exchange --------------------------------------------------------------------------------

static void finish(bool ok) {
    if (ke.tls) {
        ke.stats = *tls_stats(ke.tls);
        tls_close(ke.tls);
        ke.tls = NULL;
    }
    wipe_release(ke.response, NTS_KE_RESPONSE_MAX);
    ke.response = NULL;
    ke.finished_us = time_us_64();
    ke.state = ok ? KE_DONE : KE_FAILED;
}

static void fail(const char *why) {
    snprintf(ke.error, sizeof(ke.error), "%s (sent %u/%u, received %u bytes)", why,
             (unsigned)ke.request_sent, (unsigned)ke.request_len, (unsigned)ke.response_len);
    finish(false);
    forget_keys();                              // what there was of them
    log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING,
            "nts: key exchange with %s failed: %s", ke.host, ke.error);
}

static bool export_key(WOLFSSL *ssl, bool s2c, uint8_t *key) {
    uint8_t ctx[5];
    nts_ke_exporter_context(keys->result.aead, s2c, ctx);
    return wolfSSL_export_keying_material(ssl, key, NTS_KEY_LEN, NTS_KE_EXPORTER_LABEL,
                                          strlen(NTS_KE_EXPORTER_LABEL), ctx, sizeof(ctx),
                                          1) == WOLFSSL_SUCCESS;
}

static void succeed(void) {
    WOLFSSL *ssl = tls_session(ke.tls);
    if (!export_key(ssl, false, keys->key_c2s) || !export_key(ssl, true, keys->key_s2c)) {
        fail("exporting the keys failed");
        return;
    }
    have_keys = true;
    finish(true);                               // copies the connection's stats into ke.stats
    const nts_ke_result_t *got = &keys->result;
    unsigned total = 0;
    for (unsigned i = 0; i < got->cookie_count; i++)
        total += got->cookie_len[i];
    // Two lines: the log truncates at LOG_LINE_MAX (160).
    log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE,
            "nts: key exchange with %s done: %u cookies (%u bytes), NTP at %s:%u",
            ke.host, got->cookie_count, total, got->server[0] ? got->server : ke.host,
            got->port ? got->port : NTS_NTP_PORT);
    log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO,
            "nts: handshake %lu ms, longest step %lu ms, wolfSSL heap peak %u bytes, largest "
            "block %u", (unsigned long)(ke.stats.handshake_us / 1000),
            (unsigned long)(ke.stats.longest_step_us / 1000), (unsigned)ke.stats.heap_peak,
            (unsigned)ke.stats.largest_block);
    if (ke.stats.dates_unchecked)
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "nts: certificate dates not checked (%s)",
                ke.relax_dates ? "retry with the clock unverified" : "clock not set");
}

static bool ke_begin(const char *host, bool relax_dates) {
    if (ke.state == KE_RUNNING || q.state == Q_RESOLVING || q.state == Q_WAITING)
        return false;
    memset(&ke, 0, sizeof(ke));
    forget_keys();
    snprintf(ke.host, sizeof(ke.host), "%s", host ? host : NTS_DEFAULT_SERVER);
    ke.started_us = time_us_64();
    ke.state = KE_RUNNING;
    ke.relax_dates = relax_dates;
    ke.request_len = nts_ke_build_request(ke.request, sizeof(ke.request));
    // cookies and keys: secret (psram.md §3.3)
    keys = heap_zalloc_in(HEAP_TIME, HEAP_INTERNAL, sizeof(*keys));
    ke.response = heap_alloc_in(HEAP_TIME, HEAP_INTERNAL, NTS_KE_RESPONSE_MAX);
    // TLS 1.3 or nothing (RFC 8915, section 3: "Implementations MUST NOT negotiate TLS
    // versions earlier than 1.3"), though the rest of SOS takes TLS 1.2 from a server without 1.3.
    tls_opts_t o = {.alpn = NTS_KE_ALPN, .relax_dates = relax_dates, .tls13_only = true,
                    .over_wifi = true};
    ke.tls = tls_open_ex(ke.host, NTS_KE_PORT, &o, KE_TIMEOUT_MS, TLS_SYSTEM);
    if (!keys || !ke.response || !ke.tls) {
        fail("out of memory");
        return true;
    }
    log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "nts: key exchange with %s:%u%s", ke.host, NTS_KE_PORT,
            relax_dates ? ", certificate dates unchecked" : "");
    return true;
}

bool nts_ke_start(const char *host) {
    return !sync_active() && ke_begin(host, false);
}

static void ke_poll(void) {
    if (ke.state != KE_RUNNING)
        return;
    tls_state_t st = tls_poll(ke.tls);
    if (st == TLS_FAILED) {
#if SOS_HAVE_FILES
        const tls_stats_t *ts = tls_stats(ke.tls);
        // A new board trusts no root: say what adds one. An approved list that wasn't used is
        // another matter, which tls_error() tells.
        // A root left out for its dates may be the one needed, if nothing has confirmed the clock yet.
        if (ts->untrusted && !ts->roots_unused) {
            char why[sizeof(ke.host) + 96];
            bool clock = ts->dates_refused && !timesync_clock_verified();
            snprintf(why, sizeof(why), "no trusted root%s run 'tls roots add %s:%u' as root",
                     clock ? "; one is out of date: check the clock, then" : " (see 'tls roots'):",
                     ke.host, NTS_KE_PORT);
            fail(why);
            return;
        }
#endif
        fail(tls_error(ke.tls));
        return;
    }
    if (time_us_64() - ke.started_us > (uint64_t)KE_TIMEOUT_MS * 1000) {
        fail("timed out");
        return;
    }
    if (st != TLS_READY && st != TLS_CLOSED)
        return;

    while (st == TLS_READY && ke.request_sent < ke.request_len) {
        int n = tls_write(ke.tls, ke.request + ke.request_sent, ke.request_len - ke.request_sent);
        if (n < 0) {
            fail(tls_error(ke.tls));
            return;
        }
        if (n == 0)
            return;                             // again once room wakes the loop (tls.c)
        ke.request_sent += (size_t)n;
    }

    for (;;) {
        int n = 0;
        if (ke.response_len < NTS_KE_RESPONSE_MAX && tls_poll(ke.tls) == TLS_READY)
            n = tls_read(ke.tls, ke.response + ke.response_len,
                         NTS_KE_RESPONSE_MAX - ke.response_len);
        if (n > 0)
            ke.response_len += (size_t)n;
        const char *why = NULL;
        nts_ke_status_t ps = nts_ke_parse(ke.response, ke.response_len, &keys->result, &why);
        if (ps == NTS_KE_OK) {
            succeed();
            return;
        }
        if (ps == NTS_KE_INVALID) {
            fail(why);
            return;
        }
        if (ke.response_len == NTS_KE_RESPONSE_MAX) {
            fail("response too long");
            return;
        }
        if (n > 0)
            continue;                           // more may be buffered already
        tls_state_t now = tls_poll(ke.tls);
        if (n < 0 || now == TLS_CLOSED || now == TLS_FAILED) {
            fail(now == TLS_FAILED ? tls_error(ke.tls)
                                   : "server closed the connection before End of Message");
            return;
        }
        return;                                 // wait for more data
    }
}

// --- NTS-protected NTP query ---------------------------------------------------------------------

static int64_t clock_now_us(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000000 + tv.tv_usec;
}

// lwIP context.
static void q_dns_found(const char *name, const ip_addr_t *addr, void *arg) {
    (void)name;
    if ((uint32_t)(uintptr_t)arg != q.id || q.state != Q_RESOLVING)
        return;
    if (addr)
        q.addr = *addr;
    q.dns_ok = addr != NULL;
    q.dns_done = true;
    loop_wake(WAKE_NET);
}

// lwIP context: keep the first datagram from the server; the main loop checks it.
static void q_udp_recv(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *addr,
                       u16_t port) {
    (void)arg;
    (void)pcb;
    // The newest datagram replaces one not yet checked: a stream of forgeries from the server's
    // address could otherwise hold the slot while the real reply was dropped (#513, audit
    // F135). q_check_reply() copies it out under the lock before it parses.
    if (q.state == Q_WAITING && port == q.port && ip_addr_cmp(addr, &q.addr) &&
        p->tot_len <= NTS_NTP_PACKET_MAX) {
        q.rx_len = pbuf_copy_partial(p, q_rx, p->tot_len, 0);
        q.rx_boot_us = time_us_64();
        q.got = true;
        loop_wake(WAKE_NET);
    }
    pbuf_free(p);
}

static void q_close_pcb(void) {
    cyw43_arch_lwip_begin();
    if (q.pcb) {
        udp_remove(q.pcb);
        q.pcb = NULL;
    }
    cyw43_arch_lwip_end();
}

static void q_finish(bool ok, const char *why) {
    q_close_pcb();                          // no callback after this: the buffers can go
    q_free_buffers();
    q.finished_us = time_us_64();
    q.state = ok ? Q_DONE : Q_FAILED;
    if (!ok) {
        snprintf(q.error, sizeof(q.error), "%s", why);
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "nts: query to %s failed: %s", q.server, why);
    }
}

static const char *q_begin(void) {
    if (!board_radio_ok())
        return "no network: the Wi-Fi chip didn't start";      // no lwIP (#546)
    if (ke.state == KE_RUNNING || q.state == Q_RESOLVING || q.state == Q_WAITING)
        return "busy";
    if (!have_keys)
        return "no NTS keys: run 'nts ke' first";
    if (cookies() == 0)
        return "no cookies left: run 'nts ke' again";
    q_free_buffers();                       // none: the last query freed them when it finished
    // carries cookies: secret (psram.md §3.3)
    q_rx = heap_alloc_in(HEAP_TIME, HEAP_INTERNAL, 2 * NTS_NTP_PACKET_MAX);
    if (!q_rx)
        return "out of memory";
    q_tx = q_rx + NTS_NTP_PACKET_MAX;
    memset(&q, 0, sizeof(q));
    const nts_ke_result_t *from = &keys->result;
    snprintf(q.server, sizeof(q.server), "%s", from->server[0] ? from->server : ke.host);
    q.port = from->port ? from->port : NTS_NTP_PORT;
    q.started_us = time_us_64();
    q.state = Q_RESOLVING;

    static uint32_t next_id = 1;
    cyw43_arch_lwip_begin();
    q.id = next_id++;
    err_t err = net_resolve_wifi(q.server, &q.addr, q_dns_found, (void *)(uintptr_t)q.id);
    if (err == ERR_OK)
        q.dns_ok = q.dns_done = true;
    else if (err != ERR_INPROGRESS)
        q.dns_done = q.dns_refused = true;
    cyw43_arch_lwip_end();
    return NULL;
}

const char *nts_query_start(void) {
    return sync_active() ? "busy (a sync is running)" : q_begin();
}

static void q_send(void) {
    // Use the newest cookie and ask for enough new ones to have NTS_NTP_MAX_COOKIES again, as
    // many as fit in the packet: large cookies with several lost replies overflowed it, and the
    // cookie was spent on a request never sent (#513, audit F144).
    nts_ke_result_t *jar = &keys->result;
    unsigned i = jar->cookie_count - 1;
    unsigned placeholders = NTS_NTP_MAX_COOKIES - 1 - i;
    unsigned fit = nts_ntp_max_placeholders(jar->cookie_len[i], NTS_NTP_PACKET_MAX);
    if (placeholders > fit)
        placeholders = fit;
    // The three go out in the clear: from wolfCrypt's DRBG (core/random.h), like every other
    // random value SOS sends, not from the SDK's generator whose state seeds it.
    uint8_t nonce[NTS_NTP_NONCE_LEN];
    if (!random_bytes(NULL, q.uid, sizeof(q.uid)) || !random_bytes(NULL, nonce, sizeof(nonce)) ||
        !random_bytes(NULL, q.xmt, sizeof(q.xmt))) {    // the real send time stays here (RFC 9109)
        q_finish(false, "no random bytes for the request");     // the cookie is still unused
        return;
    }
    const nts_aead_t aead_c2s = {siv_seal, siv_open, keys->key_c2s};
    size_t len = nts_ntp_build_request(q_tx, NTS_NTP_PACKET_MAX, q.xmt, q.uid, jar->cookies[i],
                                       jar->cookie_len[i], placeholders, nonce, &aead_c2s);
    if (!len) {
        q_finish(false, "building the request failed");     // the cookie is still unused
        return;
    }
    jar->cookie_count = i;                      // a cookie is used only once
    memset(jar->cookies[i], 0, sizeof(jar->cookies[i]));

    cyw43_arch_lwip_begin();
    struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, (u16_t)len, PBUF_RAM);
    q.pcb = udp_new_ip_type(IP_GET_TYPE(&q.addr));
    err_t err = ERR_MEM;
    struct netif *wifi = route_out_wifi();      // whatever the routes: a tunnel waits for the time
    if (p && q.pcb && wifi) {
        memcpy(p->payload, q_tx, len);
        udp_recv(q.pcb, q_udp_recv, NULL);
        udp_bind_netif(q.pcb, wifi);
        q.state = Q_WAITING;                    // before sending: the reply may come at once
        q.t1_us = clock_now_us();
        err = udp_connect(q.pcb, &q.addr, q.port);
        if (err == ERR_OK)
            err = udp_send(q.pcb, p);
    }
    if (p)
        pbuf_free(p);
    cyw43_arch_lwip_end();
    if (err != ERR_OK)
        q_finish(false, "sending the request failed");
}

static void q_check_reply(void) {
    // The parsed reply and a copy of the datagram, in one block (freed together).
    // cookies: secret (psram.md §3.3)
    nts_ntp_reply_t *r = heap_alloc_in(HEAP_TIME, HEAP_INTERNAL, sizeof(*r) + NTS_NTP_PACKET_MAX);
    if (!r) {
        q_finish(false, "out of memory");
        return;
    }
    uint8_t *rx = (uint8_t *)(r + 1);
    // Copied under the lock: lwIP context may put a newer datagram in q_rx meanwhile.
    cyw43_arch_lwip_begin();
    size_t rx_len = q.rx_len;
    uint64_t rx_boot_us = q.rx_boot_us;
    memcpy(rx, q_rx, rx_len);
    q.got = false;
    cyw43_arch_lwip_end();
    // T4: the clock now, minus the time since the reply arrived.
    int64_t t4 = clock_now_us() - (int64_t)(time_us_64() - rx_boot_us);
    const char *why = NULL;
    const nts_aead_t aead_s2c = {siv_seal, siv_open, keys->key_s2c};
    // The request has been sent: its buffer is free to decrypt the reply into.
    nts_ntp_status_t st = nts_ntp_parse_reply(rx, rx_len, q.xmt, q.uid, &aead_s2c, q_tx,
                                              NTS_NTP_PACKET_MAX, r, &why);
    if (st == NTS_NTP_INVALID) {
        // Not ours or not authentic: ignore it and keep waiting, so a forged packet can't
        // end the query.
        q.ignored++;
        q.last_reason = why;
        log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "nts: ignored a reply from %s: %s", q.server, why);
        wipe_release(r, sizeof(*r));
        return;
    }
    if (st == NTS_NTP_NAK) {
        // A NAK isn't authenticated, so anyone who saw the request can send one. Keep waiting
        // for an authentic reply (RFC 8915 5.7); q_poll() acts on the NAK at the timeout.
        q.nak = true;
        wipe_release(r, sizeof(*r));
        return;
    }

    // Authentic: take the new cookies whatever the time says.
    nts_ke_result_t *jar = &keys->result;
    for (unsigned i = 0; i < r->cookie_count && jar->cookie_count < NTS_KE_MAX_COOKIES; i++) {
        unsigned n = jar->cookie_count++;
        memcpy(jar->cookies[n], r->cookies[i], r->cookie_len[i]);
        jar->cookie_len[n] = r->cookie_len[i];
    }

    int64_t t2 = nts_ntp_to_unix_us(r->receive), t3 = nts_ntp_to_unix_us(r->transmit);
    const char *bad = NULL;
    if (r->leap == 3)
        bad = "server not synchronised (leap indicator 3)";
    else if (r->stratum == 0 || r->stratum > 15)
        bad = "bad stratum";
    else if (!r->receive || !r->transmit || t3 < t2)
        bad = "bad server timestamps";
    q.stratum = r->stratum;
    wipe_release(r, sizeof(*r));
    if (bad) {
        q_finish(false, bad);
        return;
    }
    nts_ntp_offset(q.t1_us, t2, t3, t4, &q.offset_us, &q.delay_us);
    if (q.delay_us < 0 || q.delay_us > MAX_DELAY_US) {
        q_finish(false, "round trip out of range");
        return;
    }
    q_finish(true, NULL);
    // Sign printed separately: for |offset| < 1 s the whole-seconds part is 0 and loses it.
    int64_t a = q.offset_us < 0 ? -q.offset_us : q.offset_us;
    log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE,
            "nts: authenticated time from %s: offset %c%lld.%03lld s, delay %lld ms, stratum %u, "
            "%u cookies",
            q.server, q.offset_us < 0 ? '-' : '+', (long long)(a / 1000000),
            (long long)(a % 1000000 / 1000), (long long)(q.delay_us / 1000), q.stratum,
            jar->cookie_count);
}

static void q_poll(void) {
    if (q.state != Q_RESOLVING && q.state != Q_WAITING)
        return;
    if (time_us_64() - q.started_us > (uint64_t)QUERY_TIMEOUT_MS * 1000) {
        char why[96];
        if (q.state == Q_RESOLVING)
            snprintf(why, sizeof(why), "DNS lookup timed out");
        else if (q.nak) {
            forget_keys();
            snprintf(why, sizeof(why), "server rejected the cookie (NTS NAK); run 'nts ke' again");
        }
        else if (q.ignored)
            snprintf(why, sizeof(why), "no valid reply (%u ignored, last: %s)", q.ignored,
                     q.last_reason);
        else
            snprintf(why, sizeof(why), "no reply within %d s", QUERY_TIMEOUT_MS / 1000);
        q_finish(false, why);
        return;
    }
    if (q.state == Q_RESOLVING) {
        if (!q.dns_done)
            return;
        if (!q.dns_ok) {
            q_finish(false, q.dns_refused ? net_resolve_refused() : "DNS lookup failed");
            return;
        }
        q_send();
        return;
    }
    if (q.got)
        q_check_reply();
}

// --- sync: key exchange if needed, then several queries ------------------------------------------

static struct {
    bool active;
    nts_sync_state_t outcome;       // reported once by nts_sync_result()
    enum { SY_KE, SY_QUERY } phase;
    char host[64];
    bool relax_dates;               // nts_sync_start()'s
    unsigned flags;                 // NTS_SYNC_*, for nts_sync_result()
    bool ke_retried;                // after an NTS NAK
    unsigned samples, ok;
    int64_t best_offset_us, best_delay_us;
    char error[160];
} sy;

static bool sync_active(void) {
    return sy.active;
}

static void sync_finish(bool ok, const char *why) {
    sy.active = false;
    // The time must be one at which the certificates that vouch for it are valid.
    if (ok && !timetrust_in_dates((clock_now_us() + sy.best_offset_us) / 1000000,
                                  ke.stats.chain_from, ke.stats.chain_until)) {
        why = ke.stats.chain_until ? "the time is outside the dates of the server's certificates"
                                   : "the dates of the server's certificates couldn't be read";
        forget_keys();
        ok = false;
    }
    // A relaxed sync is never strict, even if its chain passed the dates anyway: its roots were
    // loaded without date checks (Reviewer, #638).
    // Nor is one whose exchange skipped the dates (the clock wasn't set). Asked of the exchange, not
    // of the keys: a NAK may have dropped those already.
    if (ok && (ke.stats.dates_unchecked || sy.relax_dates)) {
        sy.flags |= NTS_SYNC_DATES_UNCHECKED;   // not a strict sync: timesync checks the floor
        // This sync sets the clock: the next one makes a new exchange, with dates checked,
        // instead of living on keys and cookies whose certificate was never date-checked.
        forget_keys();
        log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO,
                "nts: keys from an exchange without date checks dropped; the next sync makes a "
                "new one");
    }
    sy.outcome = ok ? NTS_SYNC_OK : NTS_SYNC_FAILED;
    // Cut to fit on purpose (a query's error can be longer); the bounded format says so. `why`
    // may be sy.error itself (sync_poll()): copying it onto itself is undefined, and came out
    // empty on the host (test_nts_sync).
    if (!ok && why != sy.error)
        snprintf(sy.error, sizeof(sy.error), "%.*s", (int)sizeof(sy.error) - 1, why);
}

static void sync_query(void) {
    const char *err = q_begin();
    if (err)
        sync_finish(false, err);
    else
        sy.phase = SY_QUERY;
}

static void sync_ke(void) {
    if (!ke_begin(sy.host, sy.relax_dates))
        sync_finish(false, "busy");
    else
        sy.phase = SY_KE;
}

bool nts_sync_start(const char *host, bool relax_dates) {
    if (sy.active || ke.state == KE_RUNNING || q.state == Q_RESOLVING || q.state == Q_WAITING)
        return false;
    memset(&sy, 0, sizeof(sy));
    sy.active = true;
    sy.outcome = NTS_SYNC_RUNNING;
    sy.relax_dates = relax_dates;
    snprintf(sy.host, sizeof(sy.host), "%s", host ? host : NTS_DEFAULT_SERVER);
    // Keys outlive neither their cookies nor the certificates they came with.
    if (relax_dates || cookies() == 0 || strcmp(ke.host, sy.host) ||
        !timetrust_in_dates(clock_now_us() / 1000000, ke.stats.chain_from, ke.stats.chain_until))
        sync_ke();
    else
        sync_query();
    return true;
}

static void sync_poll(void) {
    if (!sy.active)
        return;
    if (sy.phase == SY_KE) {
        if (ke.state == KE_RUNNING)
            return;
        if (ke.state != KE_DONE) {
            if (ke.stats.dates_refused)
                sy.flags |= NTS_SYNC_DATES_REFUSED;
            sync_finish(false, ke.error);
            return;
        }
        sync_query();
        return;
    }
    if (q.state == Q_RESOLVING || q.state == Q_WAITING)
        return;
    sy.samples++;
    if (q.state == Q_DONE) {
        if (sy.ok == 0 || q.delay_us < sy.best_delay_us) {
            sy.best_delay_us = q.delay_us;
            sy.best_offset_us = q.offset_us;
        }
        sy.ok++;
    } else {
        snprintf(sy.error, sizeof(sy.error), "%s", q.error);
        if (!have_keys && !sy.ke_retried) {     // NTS NAK: new keys and cookies, once
            sy.ke_retried = true;
            sy.samples = sy.ok = 0;             // a time counts under its own exchange only
            sync_ke();
            return;
        }
    }
    if (sy.samples < NTS_SYNC_SAMPLES && cookies() > 0) {
        sync_query();
        return;
    }
    if (sy.ok)
        sync_finish(true, NULL);
    else
        sync_finish(false, sy.error[0] ? sy.error : "no reply");
}

nts_sync_state_t nts_sync_result(int64_t *offset_us, int64_t *delay_us, const char **error,
                                 unsigned *flags) {
    nts_sync_state_t st = sy.active ? NTS_SYNC_RUNNING : sy.outcome;
    if (st == NTS_SYNC_OK || st == NTS_SYNC_FAILED)
        *flags = sy.flags;
    if (st == NTS_SYNC_OK) {
        *offset_us = sy.best_offset_us;
        *delay_us = sy.best_delay_us;
    } else if (st == NTS_SYNC_FAILED) {
        *error = sy.error;
    }
    if (st == NTS_SYNC_OK || st == NTS_SYNC_FAILED)
        sy.outcome = NTS_SYNC_IDLE;
    return st;
}

void nts_poll(void) {
    ke_poll();
    q_poll();
    int ke_was = ke.state, q_was = q.state;
    bool sync_was = sy.active;
    sync_poll();
    // The sync's next step started (its first poll), or it ended: timesync_poll(), earlier in the
    // pass, takes the result in the next one.
    if ((int)ke.state != ke_was || (int)q.state != q_was || sy.active != sync_was)
        loop_due_now();
    // Answers wake the loop (WAKE_NET); the timeouts don't.
    if (ke.state == KE_RUNNING)
        loop_due(ke.started_us + (uint64_t)KE_TIMEOUT_MS * 1000 + 1);
    if (q.state == Q_RESOLVING || q.state == Q_WAITING)
        loop_due(q.started_us + (uint64_t)QUERY_TIMEOUT_MS * 1000 + 1);
}

// --- status --------------------------------------------------------------------------------------

static void print_ago(shell_t *sh, uint64_t since_us) {
    uint64_t s = (time_us_64() - since_us) / 1000000;
    if (s < 120)
        shell_printf(sh, "%llus ago", (unsigned long long)s);
    else
        shell_printf(sh, "%llum ago", (unsigned long long)(s / 60));
}

static void query_status(shell_t *sh) {
    switch (q.state) {
    case Q_IDLE:
        shell_printf(sh, "query:     not run ('nts query')\n");
        break;
    case Q_RESOLVING:
    case Q_WAITING:
        shell_printf(sh, "query:     running with %s\n", q.server);
        break;
    case Q_FAILED:
        shell_printf(sh, "query:     %s failed ", q.server);
        print_ago(sh, q.finished_us);
        shell_printf(sh, ": %s\n", q.error);
        break;
    case Q_DONE: {
        int64_t a = q.offset_us < 0 ? -q.offset_us : q.offset_us;
        shell_printf(sh, "query:     %s ok, ", q.server);
        print_ago(sh, q.finished_us);
        shell_printf(sh, " (authenticated)\n");
        shell_printf(sh, "offset:    %s%lld.%06lld s (server minus local clock)\n",
                     q.offset_us < 0 ? "-" : "+", (long long)(a / 1000000),
                     (long long)(a % 1000000));
        shell_printf(sh, "delay:     %lld.%03lld ms, stratum %u\n",
                     (long long)(q.delay_us / 1000), (long long)(q.delay_us % 1000), q.stratum);
        break;
    }
    }
}

void nts_status(shell_t *sh) {
    switch (ke.state) {
    case KE_IDLE:
        shell_printf(sh, "nts-ke:    not run ('nts ke [host]' to try one)\n");
        return;
    case KE_RUNNING:
        shell_printf(sh, "nts-ke:    running with %s\n", ke.host);
        return;
    case KE_FAILED:
        shell_printf(sh, "nts-ke:    %s failed ", ke.host);
        print_ago(sh, ke.finished_us);
        shell_printf(sh, ": %s\n", ke.error);
        break;
    case KE_DONE:
        shell_printf(sh, "nts-ke:    %s ok, ", ke.host);
        print_ago(sh, ke.finished_us);
        shell_printf(sh, "\n");
        break;
    }
    if (have_keys) {
        unsigned total = 0;
        const nts_ke_result_t *k = &keys->result;
        for (unsigned i = 0; i < k->cookie_count; i++)
            total += k->cookie_len[i];
        shell_printf(sh, "cookies:   %u (%u bytes)\n", k->cookie_count, total);
        shell_printf(sh, "ntp:       %s:%u, AES-SIV-CMAC-256\n",
                     k->server[0] ? k->server : ke.host, k->port ? k->port : NTS_NTP_PORT);
    } else if (ke.state == KE_DONE) {
        shell_printf(sh, "keys:      not kept\n");
    }
    if (ke.stats.handshake_us)
        shell_printf(sh, "handshake: %lu ms, longest step %lu ms, wolfSSL heap peak %u bytes, "
                     "largest block %u\n", (unsigned long)(ke.stats.handshake_us / 1000),
                     (unsigned long)(ke.stats.longest_step_us / 1000),
                     (unsigned)ke.stats.heap_peak, (unsigned)ke.stats.largest_block);
    if (ke.stats.dates_unchecked)
        shell_printf(sh, "note:      certificate dates not checked (clock was not set)\n");
    query_status(sh);
    shell_printf(sh, "stack:     %u peak of %u bytes (since boot)\n", (unsigned)stackmon_peak(),
                 (unsigned)stackmon_size());
}
