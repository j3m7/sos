// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "tls/tls.h"
#include "core/loopwake.h"
#include "core/meter.h"
#include "net/resolve.h"
#include "net/route_out.h"
#include "net/tcpwnd.h"
#if SOS_HAVE_WIREGUARD
#include "net/wg.h"
#endif

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/cyw43_arch.h"
#include "pico/time.h"
#include "lwip/dns.h"
#include "lwip/tcp.h"

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/ssl.h>
#include <wolfssl/wolfcrypt/error-crypt.h>
#include <wolfssl/wolfcrypt/asn.h>
#include <wolfssl/wolfcrypt/asn_public.h>

#include "pico-sshd/ringbuffer.h"

#include "core/board.h"
#include "core/cryptoheap.h"
#include "core/heap.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "time/timeconv.h"
#include "time/timesync.h"
#include "time/timetrust.h"
#include "tls/certread.h"
#if SOS_HAVE_FILES
#include "tls/certstore.h"
#endif
#include "tls/tls_errtext.h"
#include "tls/tls_versions.h"
#include "tls/trust.h"

#ifdef SOS_TLS_PROFILE
#include <wolfssl/internal.h>           // ssl->options.connectState
#include "core/heaptag.h"
#include "tls/tls_profile.h"

// One handshake's profile (tls_profile.h), logged when it ends (prof_report()).
#define TLS_PROF_STEPS 16
typedef struct {
    tls_prof_ops_t all;                 // the whole handshake
    tls_prof_ops_t step;                // the running wolfSSL_connect() call
    tls_prof_ops_t longest;             // the longest call's
    uint32_t step_us[TLS_PROF_STEPS];   // each call's time, in order (the first TLS_PROF_STEPS)
    uint32_t step_bytes[TLS_PROF_STEPS]; // and the bytes io_recv() handed wolfSSL during it
    uint16_t step_yielded;              // bit i: call i ended in a certificate yield
    unsigned steps;                     // calls made, even past TLS_PROF_STEPS
    unsigned yields;                    // calls that ended in a certificate yield
    uint32_t bytes;                     // io_recv() bytes in the running call
    uint32_t longest_us;
    unsigned longest_step;              // 1-based
    uint8_t longest_from, longest_to;   // wolfSSL's connectState before and after it
    bool reported;
    char chain[80];                     // the certificates' key and signature types, leaf first
} tls_prof_t;
#endif

// The most pieces of data that the calls into wolfSSL take from a connection in one pass of the main
// loop (io_recv()): a record is two, its header and the rest, or more if it is still arriving. Then
// they return with what there is, and the next pass carries on where they stopped (step_begin(),
// step_end()). Those that brought the caller data are counted against TLS_PASS_DATA_TAKES first, so a
// download gets more of them: 32 whole records in all.
#define TLS_PASS_TAKES      16
#define TLS_PASS_DATA_TAKES 48
// And the most bytes, as decrypting takes its time by the byte: four whole records of the largest
// size, with what the pass before had of the first. More than the receive buffer holds.
#define TLS_PASS_BYTES      65536

#define TLS_HOST_MAX  63
#define TLS_ALPN_MAX  31

struct tls_conn {
    tls_state_t state;
    uint32_t id;                    // DNS callbacks find the connection by id (see conns[])
    char host[TLS_HOST_MAX + 1];
    char alpn[TLS_ALPN_MAX + 1];    // "" = none
    uint16_t port;
    tls_use_t use;
    bool plain;                     // plain TCP (tls_open_plain()): no wolfSSL at all
    bool clear_first;               // tls_opts_t.clear_first: TLS_CLEAR before the handshake
    uint64_t deadline_us;
    uint64_t connected_us;

    // Written in lwIP context (interrupt), read in the main loop under the lwIP lock.
    volatile bool dns_done, dns_ok;
    bool dns_refused;                   // lwIP took no lookup (net_resolve_refused() says why)
    ip_addr_t addr;
    volatile bool connected, peer_closed, tcp_failed;
    volatile err_t tcp_err;
    uint64_t tcp_connected_us;      // when the server accepted (its timeouts count from here)
    uint64_t tcp_closed_us;         // when the server closed or the connection failed
    struct tcp_pcb *pcb;
    ssh_ringbuffer_t rx;            // TCP payload not yet taken by wolfSSL; rx_window bytes
    uint32_t rx_window;             // the TCP receive window (net/tcpwnd.h)
    uint32_t takes_pass;            // the pass (loop_pass_now()) that the next three are for
    uint32_t bytes_left;            // what io_recv() may still take in it (TLS_PASS_BYTES)
    uint8_t takes_left;             // io_recv() calls that may still have data from it (TLS_PASS_TAKES)
    uint8_t data_takes_left;        // how many of them bringing data may still be given back
    uint8_t takes_were;             // takes_left as the running step began
    bool took_all;                  // the running step asked for more than that

    // tls_open_ex()'s options: one extra trust anchor for this connection's context only (a
    // copy, freed with it), and who gets the server's chain.
    uint8_t *extra_root;
    size_t extra_root_len;
    tls_chain_fn chain_fn;
    void *chain_arg;
    bool chain_given;               // chain_fn has been called (once per connection)
    bool relax_dates;               // tls_opts_t.relax_dates (honoured for TLS_SYSTEM only)
    bool tls13_only;                // tls_opts_t.tls13_only: no TLS 1.2 for this one (NTS-KE)
    bool over_wifi;                 // tls_opts_t.over_wifi
    bool roots_undated;             // a root was left out for its own dates (tls_trust_load())
    bool refused_dates, refused_other;  // verify_cb() refused a certificate: on dates, otherwise

    WOLFSSL_CTX *ctx;
    WOLFSSL *ssl;
    int64_t heap_base;
    tls_stats_t stats;
    char error[TLS_ERROR_MAX];
#ifdef SOS_TLS_PROFILE
    tls_prof_t prof;
#endif
};

// Live connections, for the DNS callback (lwIP can't cancel a lookup, so its answer may arrive
// after tls_close()). Changed and searched only with the lwIP lock held.
static tls_conn_t *conns[TLS_MAX_CONNS];
static uint32_t next_id = 1;

// The connection whose handshake is running, for the certificate verify callback.
static tls_conn_t *verifying;

// --- heap accounting (core/cryptoheap.h counts all wolfSSL/wolfSSH allocations) -------------

// Raise each open connection's peak to what's in use now, counted from its tls_open(), and its
// largest block to `block`. Each connection keeps its own, so two at once (NTS and HTTPS) don't
// reset each other's; a block made while two are open counts for both.
static void note_peak(int64_t heap_now, size_t block) {
    for (unsigned i = 0; i < TLS_MAX_CONNS; i++) {
        tls_conn_t *c = conns[i];
        if (!c)
            continue;
        if (heap_now - c->heap_base > (int64_t)c->stats.heap_peak)
            c->stats.heap_peak = (size_t)(heap_now - c->heap_base);
        if (block > c->stats.largest_block)
            c->stats.largest_block = block;
    }
}

void tls_init(void) {
    cryptoheap_watch(note_peak);
}

// --- helpers -------------------------------------------------------------------------------------

static void fail(tls_conn_t *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void fail(tls_conn_t *c, const char *fmt, ...) {
    if (c->state == TLS_FAILED)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(c->error, sizeof(c->error), fmt, ap);
    va_end(ap);
    c->state = TLS_FAILED;
    // No handshake follows: its roots go now, not when the owner closes it.
    if (c->ctx)
        wolfSSL_CTX_UnloadCAs(c->ctx);
}

// The words are tls_errtext.c's. A fatal alert is told by what the server sent, which wolfSSL
// keeps: a server with no TLS version in common answers the hello with one.
static void wolf_error(tls_conn_t *c, const char *what, int err) {
    int alert = -1;
    WOLFSSL_ALERT_HISTORY seen;
    if (err == FATAL_ERROR && c->ssl && wolfSSL_get_alert_history(c->ssl, &seen) == WOLFSSL_SUCCESS)
        alert = seen.last_rx.code;
    char words[sizeof(c->error)];
    if (err == ASN_NO_SIGNER_E && c->stats.roots_unused)
        tls_error_roots_unused(words, sizeof(words), what, err, c->stats.roots_unused);
    else
        tls_error_format(words, sizeof(words), what, err, alert, c->state == TLS_HANDSHAKE,
                         c->tls13_only);
    fail(c, "%s", words);
    // Servers give up on slow clients (time.cloudflare.com: 2 s without progress), so say how
    // long this one waited. A time at such a limit means our side stalled: a lost packet not
    // yet resent (see LWIP_TCP_RTO_TIME in lwipopts.h), or a blocked main loop.
    cyw43_arch_lwip_begin();
    uint64_t connected = c->tcp_connected_us, closed = c->tcp_closed_us;
    bool reset = c->tcp_failed;
    err_t tcp_err = c->tcp_err;
    cyw43_arch_lwip_end();
    if (closed && connected && reset)       // with lwIP's error code: the callback doesn't log it
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING,
                "tls: %s reset the connection (tcp error %d) %lu ms after "
                "accepting it", c->host, (int)tcp_err,
                (unsigned long)((closed - connected) / 1000));
    else if (closed && connected)
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING,
                "tls: %s closed the connection %lu ms after accepting it",
                c->host, (unsigned long)((closed - connected) / 1000));
}

// --- lwIP side (interrupt context: no heap, no logging; the main loop reads what they set) -------

static tls_conn_t *find_conn(uint32_t id) {
    for (unsigned i = 0; i < TLS_MAX_CONNS; i++)
        if (conns[i] && conns[i]->id == id)
            return conns[i];
    return NULL;
}

static void dns_found(const char *name, const ip_addr_t *addr, void *arg) {
    (void)name;
    tls_conn_t *c = find_conn((uint32_t)(uintptr_t)arg);
    if (!c)
        return;                                 // closed while resolving
    if (addr)
        c->addr = *addr;
    c->dns_ok = addr != NULL;
    c->dns_done = true;
    loop_wake(WAKE_NET);
}

static err_t tcp_connected_cb(void *arg, struct tcp_pcb *pcb, err_t err) {
    (void)pcb;
    tls_conn_t *c = arg;
    if (err == ERR_OK) {
        c->tcp_connected_us = time_us_64();
        c->connected = true;
    }
    loop_wake(WAKE_NET);
    return ERR_OK;
}

static err_t tcp_recv_cb(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err) {
    (void)pcb;
    tls_conn_t *c = arg;
    if (!p || err != ERR_OK) {              // the main loop logs it (io_recv)
        if (p)
            pbuf_free(p);
        if (!c->tcp_closed_us)
            c->tcp_closed_us = time_us_64();
        c->peer_closed = true;
        loop_wake(WAKE_NET);
        return ERR_OK;
    }
    // The window only reopens as wolfSSL takes data (tcp_recved in io_recv), and rx holds
    // the whole window (rx_window), so this fits; if not, ERR_MEM makes lwIP keep the data and
    // offer it again.
    if (p->tot_len > ssh_ringbuffer_free(&c->rx))
        return ERR_MEM;
    for (struct pbuf *q = p; q; q = q->next)
        ssh_ringbuffer_add(&c->rx, q->payload, q->len, false);
    pbuf_free(p);
    loop_wake(WAKE_NET);
    return ERR_OK;
}

// Output room: the server acknowledged data. Nothing to do here but wake the loop, so a writer
// that found no room tries again (wake-on-event.md §3.3).
static err_t tcp_sent_cb(void *arg, struct tcp_pcb *pcb, u16_t len) {
    (void)arg;
    (void)pcb;
    (void)len;
    loop_wake(WAKE_NET);
    return ERR_OK;
}

static void tcp_err_cb(void *arg, err_t err) {
    tls_conn_t *c = arg;
    c->pcb = NULL;                              // lwIP has freed it
    c->tcp_err = err;
    if (!c->tcp_closed_us)
        c->tcp_closed_us = time_us_64();
    c->tcp_failed = true;
    loop_wake(WAKE_NET);
}

// --- wolfSSL I/O callbacks (main loop) -------------------------------------------------------

static int io_recv(WOLFSSL *ssl, char *buf, int sz, void *ctx) {
    (void)ssl;
    tls_conn_t *c = ctx;
    if (!c->takes_left || !c->bytes_left) {
        c->took_all = true;
        return WOLFSSL_CBIO_ERR_WANT_READ;
    }
    cyw43_arch_lwip_begin();
    size_t n = ssh_ringbuffer_used(&c->rx);
    if (n == 0) {
        bool fin = c->peer_closed, failed = c->tcp_failed;
        err_t tcp_err = c->tcp_err;
        cyw43_arch_lwip_end();
        bool closed = fin || failed;
        // What the callbacks saw, said here: they run in interrupt context and don't log.
        if (closed)
            log_msg(SOS_LOG_DAEMON | SOS_LOG_DEBUG,
                    "tls: recv: closed (peer_closed %d, tcp_failed %d, tcp error %d)", fin, failed,
                    (int)tcp_err);
        return closed ? WOLFSSL_CBIO_ERR_CONN_CLOSE : WOLFSSL_CBIO_ERR_WANT_READ;
    }
    if (n > (size_t)sz)
        n = (size_t)sz;
    if (n > c->bytes_left)
        n = c->bytes_left;
    ssh_ringbuffer_read(&c->rx, (uint8_t *)buf, n);
    if (c->pcb)
        tcp_recved(c->pcb, (u16_t)n);           // n <= rx size < 64K
    cyw43_arch_lwip_end();
    c->takes_left--;
    c->bytes_left -= (uint32_t)n;
#ifdef SOS_TLS_PROFILE
    c->prof.bytes += (uint32_t)n;
#endif
    meter_net_in((uint32_t)n);
    return (int)n;
}

static void takes_begin(tls_conn_t *c, uint32_t pass) {
    c->takes_pass = pass;
    c->takes_left = TLS_PASS_TAKES;
    c->data_takes_left = TLS_PASS_DATA_TAKES;
    c->bytes_left = TLS_PASS_BYTES;
}

// Around each call into wolfSSL that reads: what they take in a pass is limited (TLS_PASS_TAKES). If one
// wanted more, no event will come for what has arrived already, so the step wakes the loop itself.
static void step_begin(tls_conn_t *c) {
    uint32_t pass = loop_pass_now();
    if (c->takes_pass != pass)
        takes_begin(c, pass);
    c->takes_were = c->takes_left;
    c->took_all = false;
}

// `data`: the call gave its caller some. The record that it was in is given back while there is an
// allowance for that; the records without data before it aren't.
static void step_end(tls_conn_t *c, bool data) {
    unsigned took = (unsigned)(c->takes_were - c->takes_left);     // 0: it was in wolfSSL's buffer
    if (data) {
        unsigned back = took < 2 ? took : 2;
        if (back > c->data_takes_left)
            back = c->data_takes_left;
        c->data_takes_left = (uint8_t)(c->data_takes_left - back);
        c->takes_left = (uint8_t)(c->takes_left + back);
    }
    if (c->took_all)
        loop_wake(WAKE_NET);
}

static int io_send(WOLFSSL *ssl, char *buf, int sz, void *ctx) {
    (void)ssl;
    tls_conn_t *c = ctx;
    cyw43_arch_lwip_begin();
    if (!c->pcb) {
        cyw43_arch_lwip_end();
        return WOLFSSL_CBIO_ERR_CONN_CLOSE;
    }
    // Queue what fits; wolfSSL calls again with the rest.
    u16_t len = tcp_sndbuf(c->pcb);
    if ((int)len > sz)
        len = (u16_t)sz;
    err_t err = len ? tcp_write(c->pcb, buf, len, TCP_WRITE_FLAG_COPY) : ERR_MEM;
    if (err == ERR_OK)
        tcp_output(c->pcb);
    cyw43_arch_lwip_end();
    if (err == ERR_OK)
        meter_net_out(len);
    return err == ERR_OK ? (int)len : WOLFSSL_CBIO_ERR_WANT_WRITE;
}

// Certificate dates can only be checked against a clock that is set. Before that (e.g. NTS
// setting the clock for the first time) accept a chain whose only fault is its dates; the
// signatures and the host name are still checked.
// A certificate date (ASN.1, as DecodedCert keeps it) as seconds since 1970; 0 if unreadable.
static int64_t cert_date(const byte *raw, int raw_len) {
    const byte *date;
    byte format;
    int len;
    struct tm tm;
    if (!raw || wc_GetDateInfo(raw, raw_len, &date, &format, &len) != 0 ||
        wc_GetDateAsCalendarTime(date, len, format, &tm) != 0)
        return 0;
    return timeconv_from_tm(tm.tm_year, tm.tm_mon, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
}

// Note when the certificates that vouch for the server are valid (tls_stats_t.chain_from): its own,
// whose dates the caller has noted, and the others it sent that the date check relied on. With
// dates unchecked, its own alone. `dc` is scratch.
static void note_chain_dates(tls_stats_t *s, const WOLFSSL_X509_STORE_CTX *store, DecodedCert *dc) {
    int64_t from = s->cert_not_before, until = s->cert_not_after;
    for (int i = 1; i < store->totalCerts && !s->dates_unchecked; i++) {
        wc_InitDecodedCert(dc, store->certs[i].buffer, store->certs[i].length, NULL);
        int err = certread(dc);
        if (err == 0)
            timetrust_narrow(&from, &until, cert_date(dc->beforeDate, dc->beforeDateLen),
                             cert_date(dc->afterDate, dc->afterDateLen), time(NULL));
        wc_FreeDecodedCert(dc);
        if (err == MEMORY_E)
            return;                             // not known: the sync fails, and says so
    }
    s->chain_from = from;
    s->chain_until = until;
}

// Note the accepted leaf certificate's names and dates in the connection's stats (for scripts:
// sos.http's tls.cert). Read from the DER the store holds; nothing here affects the verdict.
static void note_leaf(tls_conn_t *c, const WOLFSSL_X509_STORE_CTX *store) {
    if (!store->certs || store->totalCerts < 1)
        return;
    DecodedCert *dc = heap_alloc(HEAP_NET, sizeof(*dc));     // about 1 KB, briefly
    if (!dc)
        return;
    wc_InitDecodedCert(dc, store->certs[0].buffer, store->certs[0].length, NULL);
    if (certread(dc) == 0) {
        tls_stats_t *s = &c->stats;
        s->cert_known = true;
        s->cert_not_before = cert_date(dc->beforeDate, dc->beforeDateLen);
        s->cert_not_after = cert_date(dc->afterDate, dc->afterDateLen);
        size_t n = dc->subjectCN && dc->subjectCNLen > 0 ? (size_t)dc->subjectCNLen : 0;
        tls_name_text(s->cert_subject, sizeof(s->cert_subject), n ? dc->subjectCN : "", n);
        tls_name_text(s->cert_issuer, sizeof(s->cert_issuer), dc->issuer, sizeof(dc->issuer));
    }
    wc_FreeDecodedCert(dc);
    if (c->use == TLS_SYSTEM)
        note_chain_dates(&c->stats, store, dc);
    heap_release(HEAP_NET, dc);
}

// A certificate in the chain has no trusted signer: note its issuer (the first one wolfSSL
// reports, which is the highest in the chain, as it checks from the top down), so a failure can
// say which root is missing. store->certs[error_depth] is the certificate being checked (0: the
// leaf).
static void note_untrusted(tls_conn_t *c, const WOLFSSL_X509_STORE_CTX *store) {
    tls_stats_t *s = &c->stats;
    if (s->untrusted)
        return;
    s->untrusted = true;
    // The root to add is the issuer of the highest certificate the server sent. With
    // WOLFSSL_ALT_CERT_CHAINS (config/user_settings.h) an unverifiable CA certificate is skipped
    // and the failure comes at the leaf, so the failing certificate's issuer would name an
    // intermediate.
    // store->certs has MAX_CHAIN_DEPTH entries (config/user_settings.h; ProcessPeerCerts()).
    if (!store->certs || store->totalCerts <= 0 || store->totalCerts > MAX_CHAIN_DEPTH)
        return;
    int depth = store->totalCerts - 1;
    DecodedCert *dc = heap_alloc(HEAP_NET, sizeof(*dc));
    if (!dc)
        return;
    wc_InitDecodedCert(dc, store->certs[depth].buffer, store->certs[depth].length, NULL);
    if (certread(dc) == 0) {
        tls_name_text(s->untrusted_issuer, sizeof(s->untrusted_issuer), dc->issuer,
                       sizeof(dc->issuer));
    }
    wc_FreeDecodedCert(dc);
    heap_release(HEAP_NET, dc);
}

#ifdef SOS_TLS_PROFILE
// --- handshake profile (SOS_TLS_PROFILE; tls_profile.h) ---------------------------------------

static const char *prof_sig_name(word32 oid) {
    switch (oid) {
    case CTC_SHA256wRSA: return "rsa256";
    case CTC_SHA384wRSA: return "rsa384";
    case CTC_SHA512wRSA: return "rsa512";
    case CTC_RSASSAPSS: return "pss";
    case CTC_SHA256wECDSA: return "ecdsa256";
    case CTC_SHA384wECDSA: return "ecdsa384";
    case CTC_ED25519: return "ed25519";
    default: return NULL;
    }
}

// One certificate's key ("rsa2048", "p256") and signature ("ecdsa384") for prof.chain.
static void prof_cert(char *out, size_t cap, const DecodedCert *dc) {
    char key[16];
    if (dc->keyOID == RSAk) {
        word32 idx = 0, n_len = 0, e_len = 0;
        const byte *n = NULL, *e = NULL;
        if (wc_RsaPublicKeyDecode_ex(dc->publicKey, &idx, dc->pubKeySize, &n, &n_len, &e,
                                     &e_len) == 0 && n) {
            while (n_len && *n == 0) {
                n++;
                n_len--;
            }
            snprintf(key, sizeof(key), "rsa%lu", (unsigned long)n_len * 8);
        } else {
            snprintf(key, sizeof(key), "rsa?");
        }
    } else if (dc->keyOID == ECDSAk) {
        snprintf(key, sizeof(key), "%s", dc->pkCurveOID == ECC_SECP256R1_OID ? "p256"
                                         : dc->pkCurveOID == ECC_SECP384R1_OID ? "p384"
                                                                               : "ec?");
    } else if (dc->keyOID == ED25519k) {
        snprintf(key, sizeof(key), "ed25519");
    } else {
        snprintf(key, sizeof(key), "k%lu", (unsigned long)dc->keyOID);
    }
    const char *sig = prof_sig_name(dc->signatureOID);
    if (sig)
        snprintf(out, cap, "%s/%s", key, sig);
    else
        snprintf(out, cap, "%s/s%lu", key, (unsigned long)dc->signatureOID);
}

// Note the chain the server sent (store->certs, leaf first), once per handshake. Its own time is
// counted as TLS_PROF_CHAIN_DECODE, so it can be told apart from wolfSSL's.
static void prof_chain(tls_conn_t *c, const WOLFSSL_X509_STORE_CTX *store) {
    if (c->prof.chain[0] || !store->certs)
        return;
    uint64_t t0 = time_us_64();
    DecodedCert *dc = heap_alloc(HEAP_NET, sizeof(*dc));
    if (!dc)
        return;
    size_t len = 0;
    for (int i = 0; i < store->totalCerts && len + 1 < sizeof(c->prof.chain); i++) {
        char one[32] = "?";
        wc_InitDecodedCert(dc, store->certs[i].buffer, store->certs[i].length, NULL);
        if (certread(dc) == 0)
            prof_cert(one, sizeof(one), dc);
        wc_FreeDecodedCert(dc);
        int w = snprintf(c->prof.chain + len, sizeof(c->prof.chain) - len, "%s%s",
                         i ? " " : "", one);
        if (w < 0)
            break;
        len += (size_t)w;
    }
    heap_release(HEAP_NET, dc);
    if (tls_prof_current) {
        tls_prof_current->n[TLS_PROF_CHAIN_DECODE]++;
        tls_prof_current->us[TLS_PROF_CHAIN_DECODE] += (uint32_t)(time_us_64() - t0);
    }
}

// Before a wolfSSL_connect() call: start the step's table; returns the connect state.
static uint8_t prof_begin(tls_conn_t *c) {
    memset(&c->prof.step, 0, sizeof(c->prof.step));
    c->prof.bytes = 0;
    tls_prof_current = &c->prof.step;
    return c->ssl->options.connectState;
}

// After it: add the step to the handshake's totals. yielded: it returned between two
// certificates of the chain (WC_PENDING_E, see handshake_step()).
static void prof_end(tls_conn_t *c, uint8_t from, uint32_t dt, bool yielded) {
    tls_prof_current = NULL;
    tls_prof_t *p = &c->prof;
    if (p->steps < TLS_PROF_STEPS) {
        p->step_us[p->steps] = dt;
        p->step_bytes[p->steps] = p->bytes;
        if (yielded)
            p->step_yielded |= (uint16_t)(1u << p->steps);
    }
    p->steps++;
    if (yielded)
        p->yields++;
    for (unsigned i = 0; i < TLS_PROF_OPS; i++) {
        p->all.n[i] += p->step.n[i];
        p->all.us[i] += p->step.us[i];
    }
    if (dt >= p->longest_us) {
        p->longest_us = dt;
        p->longest_step = p->steps;
        p->longest = p->step;
        p->longest_from = from;
        p->longest_to = c->ssl->options.connectState;
    }
}

// Log the handshake's profile, once, when it ends (done, failed, timed out or closed):
//   tls prof <host> <outcome>: steps ms/B <ms>/<bytes>[y] ...; longest #<n> state <a>-><b>;
//       <n> yields; wolf heap peak <bytes>, net tag peak <bytes>
// (the net tag holds no certificate store buffers since #1120: those are HEAP_CERTS's)
// (y: the call ended in a certificate yield)
//   tls prof ops count:ms[:ms in the longest step]: <op> <n>:<ms>:<ms> ...
//   tls prof chain <key>/<signature> ... (leaf first)
static void prof_report(tls_conn_t *c, const char *outcome) {
    tls_prof_t *p = &c->prof;
    if (p->reported || !p->steps)
        return;
    p->reported = true;
    char line[LOG_LINE_MAX + 1];
    size_t len = 0;
#define PROF_ADD(...)                                                                            \
    do {                                                                                         \
        if (len < sizeof(line)) {                                                                \
            int w = snprintf(line + len, sizeof(line) - len, __VA_ARGS__);                       \
            if (w > 0)                                                                           \
                len += (size_t)w;                                                                \
        }                                                                                        \
    } while (0)
    PROF_ADD("tls prof %s %s: steps ms/B", c->host, outcome);
    unsigned shown = p->steps < TLS_PROF_STEPS ? p->steps : TLS_PROF_STEPS;
    for (unsigned i = 0; i < shown; i++)
        PROF_ADD(" %lu/%lu%s", (unsigned long)((p->step_us[i] + 500) / 1000),
                 (unsigned long)p->step_bytes[i], p->step_yielded & (1u << i) ? "y" : "");
    if (p->steps > shown)
        PROF_ADD(" +%u", p->steps - shown);
    PROF_ADD("; longest #%u state %u->%u; %u yields; wolf heap peak %lu, net tag peak %lu",
             p->longest_step, p->longest_from, p->longest_to, p->yields,
             (unsigned long)c->stats.heap_peak, (unsigned long)heap_tag_peak(HEAP_NET));
    log_msg(SOS_LOG_DAEMON | SOS_LOG_DEBUG, "%s", line);

    len = 0;
    PROF_ADD("tls prof ops n:ms:longest:");
    for (unsigned i = 0; i < TLS_PROF_OPS; i++)
        if (p->all.n[i])
            PROF_ADD(" %s %lu:%lu:%lu", tls_prof_op_names[i], (unsigned long)p->all.n[i],
                     (unsigned long)((p->all.us[i] + 500) / 1000),
                     (unsigned long)((p->longest.us[i] + 500) / 1000));
    log_msg(SOS_LOG_DAEMON | SOS_LOG_DEBUG, "%s", line);
#undef PROF_ADD
    if (p->chain[0])
        log_msg(SOS_LOG_DAEMON | SOS_LOG_DEBUG, "tls prof chain %s", p->chain);
}
#endif

// Hand the chain the server sent to the connection's chain_fn, once: the first time verify_cb
// runs, which is before wolfSSL decides (the leaf always reaches it: WOLFSSL_ALWAYS_VERIFY_CB).
static void give_chain(tls_conn_t *c, const WOLFSSL_X509_STORE_CTX *store) {
    if (!c->chain_fn || c->chain_given || !store->certs)
        return;
    c->chain_given = true;
    unsigned n = store->totalCerts > 0 ? (unsigned)store->totalCerts : 0;
    for (unsigned i = 0; i < n; i++)
        c->chain_fn(c->chain_arg, i, n, store->certs[i].buffer, store->certs[i].length);
}

// wolfSSL calls this for every certificate that fails, and (WOLFSSL_ALWAYS_VERIFY_CB) for the
// leaf even when it passed. The verdict is wolfSSL's, except that dates are let through for the
// system's own connection (NTS-KE) while the clock isn't set, or when it asked for that
// (relax_dates). The leaf, if accepted, is noted for the stats. A refusal is noted as one on
// dates alone or not (stats.dates_refused), for NTS's relaxed retry.
static int verify_cb(int preverify, WOLFSSL_X509_STORE_CTX *store) {
    int ok = preverify;
    if (verifying)
        give_chain(verifying, store);
    bool date_error = store->error == ASN_BEFORE_DATE_E || store->error == ASN_AFTER_DATE_E;
    // Only the system's connection (NTS-KE, which sets the clock): a TLS_USER one isn't even
    // started while the clock is unset (tls_admit_clock(), #487), and can't relax dates.
    if (!ok && date_error && verifying &&
        tls_dates_waived(verifying->use, timesync_clock_set(), verifying->relax_dates)) {
        verifying->stats.dates_unchecked = true;
        ok = 1;
    }
    if (!ok && verifying) {
        // For the system's connection, a server without a root while one was left out for its dates
        // counts as refused on dates: the clock may be what is wrong. It is refused all the same.
        if (date_error || (store->error == ASN_NO_SIGNER_E && verifying->use == TLS_SYSTEM &&
                           verifying->roots_undated))
            verifying->refused_dates = true;
        else
            verifying->refused_other = true;
        verifying->stats.dates_refused = verifying->refused_dates && !verifying->refused_other;
    }
    if (ok && verifying && store->error_depth == 0)
        note_leaf(verifying, store);
#ifdef SOS_TLS_PROFILE
    if (verifying)
        prof_chain(verifying, store);
#endif
    if (!ok && verifying && store->error == ASN_NO_SIGNER_E)
        note_untrusted(verifying, store);
    return ok;
}

// --- connection steps (main loop) ------------------------------------------------------------

static bool wolf_initialised;

static bool setup_session(tls_conn_t *c);

static void start_connect(tls_conn_t *c) {
    // Everything slow comes first (trusted roots, the SD card's root file): a server starts
    // timing us when it accepts the connection, so the ClientHello must follow at once.
    uint64_t t0 = time_us_64();
    if (!c->plain) {
        if (!setup_session(c))
            return;
        log_msg(SOS_LOG_DAEMON | SOS_LOG_DEBUG,
                "tls: session setup %lu ms", (unsigned long)((time_us_64() - t0) / 1000));
    }
#if SOS_HAVE_WIREGUARD
    // The tunnel's queue holds a small window, not fetch's (net/wg_if.h).
    if (!c->over_wifi && wg_covers(&c->addr) && c->rx_window > SOS_TCP_WND_SMALL)
        c->rx_window = SOS_TCP_WND_SMALL;
#endif
    if (ssh_ringbuffer_init(&c->rx, NULL, c->rx_window) != 0) {
        fail(c, "out of memory");
        return;
    }
    cyw43_arch_lwip_begin();
    const struct netif *wifi = c->over_wifi ? route_out_wifi() : NULL;
    bool route = c->over_wifi ? wifi != NULL : route_out_reaches(&c->addr);
    struct tcp_pcb *pcb = route ? tcp_new_ip_type(IP_GET_TYPE(&c->addr)) : NULL;
    if (pcb) {
        tcp_arg(pcb, c);
        tcp_recv(pcb, tcp_recv_cb);
        tcp_sent(pcb, tcp_sent_cb);
        tcp_err(pcb, tcp_err_cb);
        // TLS records are written whole; with Nagle, a record waits for the previous one to be
        // acknowledged (e.g. the first request behind the handshake's Finished). A plain
        // request is written whole too.
        tcp_nagle_disable(pcb);
        if (wifi)
            tcp_bind_netif(pcb, wifi);
        if (tcp_connect(pcb, &c->addr, c->port, tcp_connected_cb) != ERR_OK) {
            tcp_abort(pcb);
            pcb = NULL;
        } else {
            tcpwnd_hold(pcb, c->rx_window);     // nothing received yet: the SYN just went
        }
    }
    c->pcb = pcb;
    cyw43_arch_lwip_end();
    if (!pcb) {
        fail(c, "%s", route ? "can't open a TCP connection" : "no route to host");
        return;
    }
    c->state = TLS_CONNECTING;
}

// Create the wolfSSL session and load the trust anchors. False if it failed (see c->error).
static bool setup_session(tls_conn_t *c) {
    if (!wolf_initialised) {
        if (wolfSSL_Init() != WOLFSSL_SUCCESS) {
            fail(c, "wolfSSL init failed");
            return false;
        }
        wolf_initialised = true;
    }
    // TLS 1.3, and for a server without it TLS 1.2, unless this connection must not go below
    // 1.3 (NTS-KE): tls_versions.h.
    c->ctx = tls_versions_ctx_new(c->tls13_only);
    if (!c->ctx) {
        fail(c, "out of memory");
        return false;
    }
    // This connection's own context, so its CAs are its own: the approved card file
    // (without a card, the built-in roots), and the extra root if tls_open_ex() was given one (trust.h).
    const char *what = "loading root certificate";
    // Waived dates count as unchecked even if they turn out to fit the clock: nothing vouches for it.
    bool waived = tls_dates_waived(c->use, timesync_clock_set(), c->relax_dates);
    c->stats.dates_unchecked = waived;
    const char *unused;
    int r = tls_trust_load(c->ctx, c->extra_root, c->extra_root_len, waived, &what, &unused,
                           &c->roots_undated);
    c->stats.roots_unused = c->extra_root ? NULL : unused;
    if (r != WOLFSSL_SUCCESS) {
        // No built-in root is in its dates (a build without a card).
        c->stats.dates_refused = c->use == TLS_SYSTEM && c->roots_undated && tls_root_undated(r);
        wolf_error(c, what, r);
        return false;
    }
    wolfSSL_CTX_set_verify(c->ctx, WOLFSSL_VERIFY_PEER, verify_cb);
    wolfSSL_CTX_SetIORecv(c->ctx, io_recv);
    wolfSSL_CTX_SetIOSend(c->ctx, io_send);

    c->ssl = wolfSSL_new(c->ctx);
    if (!c->ssl) {
        fail(c, "out of memory");
        return false;
    }
    wolfSSL_SetIOReadCtx(c->ssl, c);
    wolfSSL_SetIOWriteCtx(c->ssl, c);
    // Keep the handshake secrets until close: the keying-material exporter (NTS) needs them.
    wolfSSL_KeepArrays(c->ssl);
    // Key exchange: only groups with fast code here (X25519, P-256: ~0.1 s), and an X25519
    // share up front so there's no HelloRetryRequest. Offering everything let servers pick
    // P-521, which takes ~1.4 s per operation on generic math: time.cloudflare.com closed the
    // connection before such a handshake finished.
    int groups[] = {WOLFSSL_ECC_X25519, WOLFSSL_ECC_SECP256R1};
    if (wolfSSL_set_groups(c->ssl, groups, 2) != WOLFSSL_SUCCESS ||
        wolfSSL_UseKeyShare(c->ssl, WOLFSSL_ECC_X25519) != WOLFSSL_SUCCESS) {
        fail(c, "setting the key exchange groups failed");
        return false;
    }
    if (wolfSSL_UseSNI(c->ssl, WOLFSSL_SNI_HOST_NAME, c->host, (word16)strlen(c->host)) !=
            WOLFSSL_SUCCESS ||
        wolfSSL_check_domain_name(c->ssl, c->host) != WOLFSSL_SUCCESS ||
        (c->alpn[0] && wolfSSL_UseALPN(c->ssl, c->alpn, (word32)strlen(c->alpn),
                                       WOLFSSL_ALPN_FAILED_ON_MISMATCH) != WOLFSSL_SUCCESS)) {
        fail(c, "setting up the TLS session failed");
        return false;
    }
    return true;
}

static void handshake_step(tls_conn_t *c) {
#ifdef SOS_TLS_PROFILE
    uint8_t prof_from = prof_begin(c);
#endif
    uint64_t t0 = time_us_64();
    verifying = c;
    step_begin(c);
    uint32_t refused = cryptoheap_refused();
    int r = wolfSSL_connect(c->ssl);
    step_end(c, false);
    verifying = NULL;
    uint32_t dt = (uint32_t)(time_us_64() - t0);
    if (dt > c->stats.longest_step_us)
        c->stats.longest_step_us = dt;
    int err = r == WOLFSSL_SUCCESS ? 0 : wolfSSL_get_error(c->ssl, r);
#ifdef SOS_TLS_PROFILE
    prof_end(c, prof_from, dt, err == WC_PENDING_E);
#endif
    if (r == WOLFSSL_SUCCESS) {
        if (c->alpn[0]) {
            char *proto = NULL;
            word16 len = 0;
            if (wolfSSL_ALPN_GetProtocol(c->ssl, &proto, &len) != WOLFSSL_SUCCESS ||
                len != strlen(c->alpn) || memcmp(proto, c->alpn, len)) {
                fail(c, "server didn't accept ALPN '%s'", c->alpn);
                return;
            }
        }
        c->stats.handshake_us = time_us_64() - c->connected_us;
        c->stats.tls12 = wolfSSL_GetVersion(c->ssl) == WOLFSSL_TLSV1_2;
        // Said in the log each time: a server without TLS 1.3 is one to know about.
        if (c->stats.tls12)
            log_msg(SOS_LOG_DAEMON | SOS_LOG_INFO, "tls: %s has no TLS 1.3: connected with "
                    "TLS 1.2", c->host);
        const char *group = wolfSSL_get_curve_name(c->ssl);
        log_msg(SOS_LOG_DAEMON | SOS_LOG_DEBUG, "tls: handshake done, TLS 1.%c, key exchange "
                "group %s, wolfSSL heap peak %u, largest block %u", c->stats.tls12 ? '2' : '3',
                group ? group : "?", (unsigned)c->stats.heap_peak,
                (unsigned)c->stats.largest_block);
        c->state = TLS_READY;
        // The roots, and what the server's chain added to them, have done their work: nothing
        // checks a certificate after the handshake (no renegotiation, no resumption, no
        // certificate request later: config/user_settings.h). About 11 KB for tools/root-bundle.sh's
        // 24 roots, in SRAM on every board.
        wolfSSL_CTX_UnloadCAs(c->ctx);
#ifdef SOS_TLS_PROFILE
        prof_report(c, "done");
#endif
        return;
    }
    // WC_PENDING_E: wolfSSL stopped between two certificates of the server's chain
    // (WOLFSSL_ASYNC_CERT_YIELD, config/user_settings.h) so that the main loop runs: one
    // signature check per call instead of the whole chain. Nothing is pending anywhere; the next
    // call (next pass of the main loop) carries on with the next certificate.
    // No event will come for it (wake-on-event.md §3.3): its own wake, so a job that called
    // tls_poll() in its step and waits for WAKE_NET (fetch, http) is stepped again at once.
    if (err == WC_PENDING_E)
        loop_wake(WAKE_NET);
    if (err == WOLFSSL_ERROR_WANT_READ || err == WOLFSSL_ERROR_WANT_WRITE || err == WC_PENDING_E)
        return;
    if (cryptoheap_refused() != refused) {
        // wolfSSL has other errors for some of these, a bad certificate among them. The certificate
        // may not have been checked to the end, so nothing is said about it.
        err = MEMORY_E;
        c->stats.no_memory = true;
        c->stats.untrusted = false;
        c->stats.dates_refused = false;
    }
    wolf_error(c, "TLS handshake", err);
#ifdef SOS_TLS_PROFILE
    prof_report(c, "failed");
#endif
}

static bool still_opening(const tls_conn_t *c, uint64_t now_us) {
    tls_state_t st = c->state;                      // its handshake's peak still to come
    return tls_counts_as_opening(c->plain,
                                 st == TLS_RESOLVING || st == TLS_CONNECTING ||
                                     st == TLS_CLEAR || st == TLS_HANDSHAKE,
                                 now_us, c->deadline_us);
}

// Tell the heap how many TLS connections are still opening, so the reserve buffers and scripts
// leave grows by what tls_admit() let each of them in on (#763). The same count tls_admit() takes.
static void count_opening(void) {
    uint64_t now = time_us_64();
    unsigned n = 0;
    for (unsigned i = 0; i < TLS_MAX_CONNS; i++)
        if (conns[i] && still_opening(conns[i], now)) {
            n++;
            loop_due(conns[i]->deadline_us + 1);    // then it no longer counts, or times out
        }
    heap_reserve_opening(n);
}

void tls_tick(void) {
    count_opening();
}

// --- public --------------------------------------------------------------------------------------

static tls_conn_t *conn_open(const char *host, uint16_t port, const tls_opts_t *o,
                             uint32_t timeout_ms, tls_use_t use, bool plain) {
    const char *alpn = o ? o->alpn : NULL;
    size_t free_heap = heap_free();         // before this connection's own allocation
    size_t largest = heap_largest_free();   // ...and in one block (#687)
    // TLS state: secret (psram.md §3.3)
    tls_conn_t *c = heap_zalloc_in(HEAP_NET, HEAP_INTERNAL, sizeof(*c));
    if (!c)
        return NULL;
    snprintf(c->host, sizeof(c->host), "%s", host);
    snprintf(c->alpn, sizeof(c->alpn), "%s", alpn ? alpn : "");
    c->port = port;
    c->use = use;
    c->plain = plain;
    c->deadline_us = time_us_64() + (uint64_t)timeout_ms * 1000;
    c->heap_base = cryptoheap_in_use();
    c->state = TLS_RESOLVING;
    takes_begin(c, loop_pass_now());
    if (strlen(host) > TLS_HOST_MAX || (alpn && strlen(alpn) > TLS_ALPN_MAX)) {
        fail(c, "host name or ALPN too long");
        return c;
    }
    if (!plain && tls_host_is_ip(host)) {
        fail(c, "%s", TLS_IP_HOST);
        return c;
    }
    if (!board_radio_ok()) {            // no lwIP: the Wi-Fi chip didn't start (#546)
        fail(c, "no network: the Wi-Fi chip didn't start");
        return c;
    }
    const char *no_clock = tls_admit_clock(use, plain, timesync_clock_set());
    if (no_clock) {
        fail(c, "%s", no_clock);
        return c;
    }
    if (o && o->extra_root) {
        if (!o->extra_root_len || o->extra_root_len > TLS_EXTRA_ROOT_MAX) {
            fail(c, "extra root certificate too large");
            return c;
        }
        c->extra_root = heap_alloc(HEAP_NET, o->extra_root_len);
        if (!c->extra_root) {
            fail(c, "out of memory");
            return c;
        }
        memcpy(c->extra_root, o->extra_root, o->extra_root_len);
        c->extra_root_len = o->extra_root_len;
    }
    c->rx_window = tcpwnd_pick(o ? o->rx_window : 0);
    if (o) {
        c->chain_fn = o->chain_fn;
        c->chain_arg = o->chain_arg;
        c->relax_dates = o->relax_dates;
        c->tls13_only = o->tls13_only;
        c->over_wifi = o->over_wifi;
        c->clear_first = o->clear_first;
    }

#if SOS_HAVE_FILES
    size_t setup = plain ? 0 : certstore_setup_cost();     // the card's roots, loaded at setup
#else
    size_t setup = 0;                                       // no card: the built-in roots only
#endif

    cyw43_arch_lwip_begin();
    unsigned slot = TLS_MAX_CONNS, open = 0, open_user = 0, open_root = 0, opening = 0;
    for (unsigned i = 0; i < TLS_MAX_CONNS; i++) {
        if (!conns[i]) {
            if (slot == TLS_MAX_CONNS)
                slot = i;
        } else {
            open++;
            open_user += conns[i]->use == TLS_USER;
            open_root += conns[i]->use == TLS_ROOT;
            opening += still_opening(conns[i], time_us_64());
        }
    }
    const char *refused = tls_admit(open, open_user, open_root, opening, use, plain, free_heap, largest,
                                    c->rx_window);
    if (!refused)
        refused = tls_admit_setup(opening, plain, setup, free_heap, largest);
    if (refused)
        slot = TLS_MAX_CONNS;
    if (slot < TLS_MAX_CONNS) {
        c->id = next_id++;
        conns[slot] = c;
        err_t err = (c->over_wifi ? net_resolve_wifi : net_resolve)(
            c->host, &c->addr, dns_found, (void *)(uintptr_t)c->id);
        if (err == ERR_OK)
            c->dns_ok = c->dns_done = true;     // cached, or an IP address
        else if (err != ERR_INPROGRESS)
            c->dns_done = c->dns_refused = true;    // dns_ok stays false
    }
    cyw43_arch_lwip_end();
    if (slot == TLS_MAX_CONNS)
        fail(c, "%s", refused ? refused : "too many TLS connections open");
    else
        count_opening();
    return c;
}

tls_conn_t *tls_open(const char *host, uint16_t port, const char *alpn, uint32_t timeout_ms,
                     tls_use_t use) {
    tls_opts_t o = {.alpn = alpn};
    return conn_open(host, port, &o, timeout_ms, use, false);
}

tls_conn_t *tls_open_ex(const char *host, uint16_t port, const tls_opts_t *o,
                        uint32_t timeout_ms, tls_use_t use) {
    return conn_open(host, port, o, timeout_ms, use, false);
}

tls_conn_t *tls_open_plain(const char *host, uint16_t port, const tls_opts_t *o,
                           uint32_t timeout_ms, tls_use_t use) {
    tls_opts_t only = {.rx_window = o ? o->rx_window : 0};
    return conn_open(host, port, &only, timeout_ms, use, true);
}

bool tls_is_plain(const tls_conn_t *c) {
    return c->plain;
}

tls_state_t tls_state(const tls_conn_t *c) {
    return c->state;
}

tls_state_t tls_poll(tls_conn_t *c) {
    switch (c->state) {
    case TLS_RESOLVING:
        if (c->dns_done) {
            if (!c->dns_ok && c->dns_refused)
                fail(c, "%s", net_resolve_refused());
            else if (!c->dns_ok)
                fail(c, "DNS lookup of %s failed", c->host);
            else
                start_connect(c);
        }
        break;
    case TLS_CONNECTING:
        if (c->tcp_failed) {
            fail(c, "TCP connect to %s:%u failed (%d)", c->host, c->port, (int)c->tcp_err);
        } else if (c->connected) {
            cyw43_arch_lwip_begin();
            c->connected_us = c->tcp_connected_us;
            cyw43_arch_lwip_end();
            if (c->plain) {
                c->state = TLS_READY;           // nothing to negotiate
                break;
            }
            if (c->clear_first) {
                c->state = TLS_CLEAR;           // until tls_start_tls()
                break;
            }
            c->state = TLS_HANDSHAKE;
            handshake_step(c);
        }
        break;
    case TLS_HANDSHAKE:
        handshake_step(c);
        break;
    default:
        break;
    }
    if (c->state < TLS_READY && time_us_64() > c->deadline_us) {
        static const char *const what[] = {
            [TLS_RESOLVING] = "DNS lookup", [TLS_CONNECTING] = "TCP connect",
            [TLS_CLEAR] = "asking for TLS (STARTTLS)", [TLS_HANDSHAKE] = "TLS handshake"};
        fail(c, "%s timed out", what[c->state]);
    }
    count_opening();
    return c->state;
}

// --- plain connections (main loop): the TCP payload as it is ------------------------------------

// Take what has arrived, reopening the window by as much (pull, not push: what isn't taken stays
// in rx, and the server waits once rx is full). With rx empty, the end: the FIN once everything
// before it has been read (TLS_CLOSED), or a reset or other error (TLS_FAILED).
static int plain_read(tls_conn_t *c, uint8_t *buf, size_t len) {
    cyw43_arch_lwip_begin();
    size_t n = ssh_ringbuffer_used(&c->rx);
    if (n > len)
        n = len;
    if (n) {
        ssh_ringbuffer_read(&c->rx, buf, n);
        if (c->pcb)
            tcp_recved(c->pcb, (u16_t)n);       // n <= rx size < 64K
        cyw43_arch_lwip_end();
        meter_net_in((uint32_t)n);
        return (int)n;
    }
    bool fin = c->peer_closed, failed = c->tcp_failed;
    err_t tcp_err = c->tcp_err;
    cyw43_arch_lwip_end();
    if (failed) {
        fail(c, "the connection was reset or failed (tcp error %d)", (int)tcp_err);
        return -1;
    }
    if (fin) {
        c->state = TLS_CLOSED;
        return -1;
    }
    return 0;
}

static int plain_write(tls_conn_t *c, const uint8_t *buf, size_t len) {
    cyw43_arch_lwip_begin();
    if (!c->pcb) {
        err_t tcp_err = c->tcp_err;
        cyw43_arch_lwip_end();
        fail(c, "the connection was reset or failed (tcp error %d)", (int)tcp_err);
        return -1;
    }
    u16_t room = tcp_sndbuf(c->pcb);
    u16_t n = len < room ? (u16_t)len : room;
    err_t err = n ? tcp_write(c->pcb, buf, n, TCP_WRITE_FLAG_COPY) : ERR_MEM;
    if (err == ERR_OK)
        tcp_output(c->pcb);
    cyw43_arch_lwip_end();
    if (err == ERR_OK) {
        meter_net_out(n);
        return n;
    }
    if (err == ERR_MEM)
        return 0;                               // queue full: try again later
    fail(c, "TCP write failed (%d)", (int)err);
    return -1;
}

// --- before the handshake (tls_opts_t.clear_first) ----------------------------------------------

int tls_clear_read(tls_conn_t *c, void *buf, size_t len) {
    if (c->state != TLS_CLEAR)
        return -1;
    int n = plain_read(c, buf, len);
    if (c->state == TLS_CLOSED)                 // a FIN: no clean end, as TLS never began
        fail(c, "the server closed the connection before TLS began");
    return n;
}

int tls_clear_write(tls_conn_t *c, const void *buf, size_t len) {
    if (c->state != TLS_CLEAR)
        return -1;
    return plain_write(c, buf, len);
}

bool tls_start_tls(tls_conn_t *c) {
    if (c->state != TLS_CLEAR)
        return false;
    cyw43_arch_lwip_begin();
    size_t left = ssh_ringbuffer_used(&c->rx);
    cyw43_arch_lwip_end();
    if (left) {
        fail(c, "the server sent something in the clear after agreeing to TLS");
        return false;
    }
    // From here every byte that comes goes to wolfSSL: one sent in the clear isn't a TLS record,
    // and ends the handshake.
    c->connected_us = time_us_64();             // the handshake's own time (stats.handshake_us)
    c->state = TLS_HANDSHAKE;
    handshake_step(c);
    return c->state != TLS_FAILED;
}

void tls_clear_fail(tls_conn_t *c, const char *why) {
    if (c->state == TLS_CLEAR)
        fail(c, "%s", why);
}

int tls_read(tls_conn_t *c, void *buf, size_t len) {
    if (c->state != TLS_READY)
        return -1;
    if (c->plain)
        return plain_read(c, buf, len);
    step_begin(c);
    int r = wolfSSL_read(c->ssl, buf, (int)len);
    step_end(c, r > 0);
    if (r > 0)
        return r;
    int err = wolfSSL_get_error(c->ssl, r);
    if (err == WOLFSSL_ERROR_WANT_READ || err == WOLFSSL_ERROR_WANT_WRITE)
        return 0;
    if (err == WOLFSSL_ERROR_ZERO_RETURN)
        c->state = TLS_CLOSED;                  // close_notify
    else
        wolf_error(c, "TLS read", err);
    return -1;
}

int tls_write(tls_conn_t *c, const void *buf, size_t len) {
    if (c->state != TLS_READY)
        return -1;
    if (c->plain)
        return plain_write(c, buf, len);
    int r = wolfSSL_write(c->ssl, buf, (int)len);
    if (r > 0)
        return r;
    int err = wolfSSL_get_error(c->ssl, r);
    if (err == WOLFSSL_ERROR_WANT_READ || err == WOLFSSL_ERROR_WANT_WRITE)
        return 0;
    wolf_error(c, "TLS write", err);
    return -1;
}

void tls_close(tls_conn_t *c) {
    if (!c)
        return;
#ifdef SOS_TLS_PROFILE
    if (c->ssl)
        prof_report(c, "unfinished");       // timed out, or closed during the handshake
#endif
    if (c->ssl)                                 // what the whole connection took (#687)
        log_msg(SOS_LOG_DAEMON | SOS_LOG_DEBUG, "tls: %s closed, wolfSSL heap peak %u, largest "
                "block %u", c->host, (unsigned)c->stats.heap_peak,
                (unsigned)c->stats.largest_block);
    if (c->ssl && c->state == TLS_READY)
        wolfSSL_shutdown(c->ssl);               // one attempt at close_notify; don't wait
    if (c->ssl)
        wolfSSL_free(c->ssl);
    if (c->ctx)
        wolfSSL_CTX_free(c->ctx);

    // Without the Wi-Fi chip's driver (#546) its lock doesn't exist and no pcb was made.
    bool radio = board_radio_ok();
    if (radio)
        cyw43_arch_lwip_begin();
    for (unsigned i = 0; i < TLS_MAX_CONNS; i++)
        if (conns[i] == c)
            conns[i] = NULL;
    if (c->pcb) {
        tcp_arg(c->pcb, NULL);
        tcp_recv(c->pcb, NULL);
        tcp_sent(c->pcb, NULL);
        tcp_err(c->pcb, NULL);
        tcpwnd_give_back(c->pcb, c->rx_window);  // a FIN when everything was taken
        if (tcp_close(c->pcb) != ERR_OK)
            tcp_abort(c->pcb);
        c->pcb = NULL;
    }
    if (radio)
        cyw43_arch_lwip_end();
    count_opening();

    if (c->rx.buf)
        ssh_ringbuffer_destroy(&c->rx);
    heap_release(HEAP_NET, c->extra_root);
    heap_release(HEAP_NET, c);
}

const char *tls_error(const tls_conn_t *c) {
    return c->error;
}

const tls_stats_t *tls_stats(const tls_conn_t *c) {
    return &c->stats;
}

WOLFSSL *tls_session(tls_conn_t *c) {
    return c->ssl;
}
