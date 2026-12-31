// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// TLS client connections over lwIP (raw TCP API), using wolfSSL with custom I/O callbacks: TLS
// 1.3, or TLS 1.2 with a server that has no 1.3 (#1326) unless the connection was opened with
// tls_opts_t.tls13_only.
// Non-blocking: tls_open() starts DNS, TCP connect and the handshake, and tls_poll(), called
// from the main loop, advances them. Main loop only (lwIP callbacks only buffer data).
//
// The server certificate is checked against the approved
// /certs/roots.pem (certstore.h) and the host name; each connection has its own trust anchors
// (trust.h).
// Certificate dates are checked only when the clock is set (timesync); before that, a chain
// that is otherwise valid is accepted and the fact is logged, since the clock may be what this
// connection is about to set (NTS). The system's connection may also ask for that on a set clock
// (tls_opts_t.relax_dates).
//
// tls_open_plain() opens the same kind of connection without TLS (plain TCP, for plain http in
// fetch): the same DNS, connect, timeouts, receive buffering and flow control, and the same
// connection slots (tls_admit.h), so the transport under net/http.c is one interface.

#ifndef SOS_TLS_H
#define SOS_TLS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "tls/tls_admit.h"

typedef struct WOLFSSL WOLFSSL;

typedef enum {
    TLS_RESOLVING,      // DNS lookup
    TLS_CONNECTING,     // TCP connect
    TLS_CLEAR,          // connected, TLS not begun (tls_opts_t.clear_first only): tls_clear_read()
                        // and tls_clear_write(), then tls_start_tls()
    TLS_HANDSHAKE,      // TLS handshake and certificate check
    TLS_READY,          // tls_read()/tls_write() can be used
    TLS_CLOSED,         // the server closed the connection cleanly: close_notify, or for a plain
                        // connection the TCP close (FIN) once everything before it was read
    TLS_FAILED,         // see tls_error(); for a plain connection also a reset
} tls_state_t;

typedef struct {
    uint64_t handshake_us;      // TCP connected -> handshake done
    uint32_t longest_step_us;   // longest single wolfSSL call (main loop blocked that long)
    size_t heap_peak;           // most wolfSSL heap in use at once since tls_open()
    size_t largest_block;       // the largest single wolfSSL/wolfSSH block made meanwhile (#687)
    bool tls12;                 // the handshake ended in TLS 1.2: the server has no TLS 1.3
    bool dates_unchecked;       // certificate dates waived (clock not set, or relax_dates), whether or not
                                // they fit the clock
    // The handshake was refused on certificate dates alone (ASN_BEFORE_DATE_E or
    // ASN_AFTER_DATE_E, and no other certificate error): what NTS retries with dates relaxed. For a
    // TLS_SYSTEM connection also when no root was found while one was left out for its own dates.
    bool dates_refused;
    bool no_memory;                 // the handshake failed for want of memory: nothing is known of the certificate
    // The server's own certificate (the chain's leaf), once the handshake accepted it. cert_known
    // is false if it couldn't be read; then the rest is empty.
    bool cert_known;
    int64_t cert_not_before;    // valid from, seconds since 1970 (UTC); 0 if unreadable
    int64_t cert_not_after;     // valid until
    // The time in which the certificates that vouch for the server are valid, for the system's
    // connection (NTS-KE) only; both 0 if unknown. A time sync stays inside it.
    int64_t chain_from, chain_until;
    // The names here are one line each: an ASCII control character in one is '?' (tls_name_text()).
    char cert_subject[64];      // its common name ("letsencrypt.org")
    char cert_issuer[128];      // the issuer's name, as wolfSSL writes it ("/C=US/O=.../CN=R11",
                                // a slash, plus or backslash in a name after a backslash), cut at 127
                                // characters (a long name may end mid-component)
    // The handshake failed because a certificate in the server's chain isn't signed by any
    // trusted root (ASN_NO_SIGNER_E): untrusted is set, and untrusted_issuer names the issuer
    // of the highest certificate the server sent, as cert_issuer is written, or
    // is empty if it couldn't be read. That's the root to add (`tls roots approve`).
    bool untrusted;
    char untrusted_issuer[128];
    // With untrusted: why none of the card's approved roots were in use ("no SD card"), so that adding
    // the server's root isn't the remedy; tls_error() says it. NULL: they were, or none are approved,
    // or the connection had an extra root (tls_opts_t), which is then what it was refused by.
    const char *roots_unused;
} tls_stats_t;

typedef struct tls_conn tls_conn_t;

// Keep each connection's wolfSSL heap peak (tls_stats_t.heap_peak) from core/cryptoheap.h's
// count, which covers every wolfSSL user (SSH sessions too). Call once in main().
void tls_init(void);

// The server's certificate chain as received, one certificate per call (index i of count; 0 is
// the server's own), DER. Called during the handshake, before wolfSSL's verdict, once per
// connection; the bytes are valid only during the call.
typedef void (*tls_chain_fn)(void *arg, unsigned i, unsigned count, const uint8_t *der,
                             size_t len);

#define TLS_EXTRA_ROOT_MAX 8192         // tls_opts_t.extra_root's largest size

// tls_open_ex()'s options. Zero means none.
typedef struct {
    const char *alpn;           // NULL: none
    // One more trust anchor (DER) for this connection only: copied, and loaded into this
    // connection's own WOLFSSL_CTX next to the usual roots, never into another's (tls roots
    // add's second handshake, docs/design/tls-roots-add.md §4.3).
    const uint8_t *extra_root;
    size_t extra_root_len;
    tls_chain_fn chain_fn;      // gets the chain the server sent (tls roots add, §4.1)
    void *chain_arg;
    // Check no certificate dates, as while the clock isn't set: the chain's, and the roots' own
    // while loading them for this connection. Honoured only for TLS_SYSTEM (tls_dates_waived()):
    // NTS-KE's one retry after a refusal on dates with the clock unverified
    // (docs/design/time-trust.md §3.2). Signatures and the host name are still checked.
    bool relax_dates;
    // TLS 1.3 or nothing: a server that offers only TLS 1.2 is refused. NTS-KE sets it (RFC
    // 8915, section 3: no TLS version earlier than 1.3 may be negotiated).
    bool tls13_only;
    // The TCP receive window in bytes, and so this connection's receive buffer: 0 for
    // SOS_TCP_WND_SMALL (8 segments), as most connections have; at most TCP_WND (bulk
    // downloads: fetch, #678). The buffer is allocated with the connection.
    uint32_t rx_window;
    // Once connected, wait in TLS_CLEAR for tls_start_tls() instead of beginning the handshake:
    // for a protocol that asks for TLS on the connection itself (SMTP's STARTTLS,
    // docs/design/email.md §10.2). In every other way a TLS connection from the start:
    // admission, the clock, the host name and the roots are checked before it connects.
    bool clear_first;
    // The lookup and the connection go over Wi-Fi whatever the routes say: NTS-KE sets it, as a
    // tunnel waits for the time (docs/design/routing.md §5).
    bool over_wifi;
} tls_opts_t;

// Start a connection. alpn may be NULL. `use` says whose it is: ordinary users' connections (TLS_USER)
// leave one of the slots to root's (TLS_ROOT), and all of these one to the system's (NTS)
// (tls_admit.h). Returns NULL if out of memory; otherwise check tls_poll() for progress, which
// may fail at once if the connection isn't admitted. timeout_ms covers DNS, connect and
// handshake together.
tls_conn_t *tls_open(const char *host, uint16_t port, const char *alpn, uint32_t timeout_ms,
                     tls_use_t use);

// tls_open() with options (tls_opts_t; o may be NULL).
tls_conn_t *tls_open_ex(const char *host, uint16_t port, const tls_opts_t *o,
                        uint32_t timeout_ms, tls_use_t use);

// The same, without TLS: plain TCP to host:port. Never TLS_HANDSHAKE; TLS_READY once connected.
// tls_stats() gives nothing of interest (no handshake, no certificate) and tls_session() NULL.
// Of the options (o may be NULL) only rx_window applies.
tls_conn_t *tls_open_plain(const char *host, uint16_t port, const tls_opts_t *o,
                           uint32_t timeout_ms, tls_use_t use);

// True if c was opened by tls_open_plain().
bool tls_is_plain(const tls_conn_t *c);

// Advance the connection; returns its state.
tls_state_t tls_poll(tls_conn_t *c);

// Its state as it is. tls_poll() may do a step of a handshake each time it is called: once in a pass is enough.
tls_state_t tls_state(const tls_conn_t *c);

// The main loop, every pass: counts the connections still opening again for the heap's reserve
// (#763), so one whose job is stopped stops counting once its deadline has passed.
void tls_tick(void);

// TLS_CLEAR only (-1 in any other state): bytes over the connection as they are, for the few lines
// that ask the server for TLS. Nothing secret may go out here, and nothing read here is to be
// believed later. Returns as tls_read() and tls_write(); after -1 the connection has failed.
int tls_clear_read(tls_conn_t *c, void *buf, size_t len);
int tls_clear_write(tls_conn_t *c, const void *buf, size_t len);

// TLS_CLEAR: the server has agreed, so begin the handshake; tls_poll() carries it on. Fails the
// connection if the server has sent anything that wasn't read: a server that agreed waits for
// our hello, and what someone put in between must not pass for part of the TLS session. False if
// it failed.
bool tls_start_tls(tls_conn_t *c);

// TLS_CLEAR: give up, with `why` as tls_error(): the server won't do TLS.
void tls_clear_fail(tls_conn_t *c, const char *why);

// Read up to len bytes. Returns the number read, 0 if nothing is available yet, or -1 when the
// connection is closed or failed (then see tls_poll()). In one pass of the main loop the calls take
// 32 whole TLS records and 64 KB at most, and fewer without data (TLS_PASS_TAKES, tls.c); if more may
// have arrived, 0 comes with a wake (WAKE_NET) for the next pass.
int tls_read(tls_conn_t *c, void *buf, size_t len);

// Write len bytes. Returns the number accepted (may be fewer), 0 if it would block, -1 on error.
int tls_write(tls_conn_t *c, const void *buf, size_t len);

// Close (sending close_notify when possible) and free everything. c may be NULL.
void tls_close(tls_conn_t *c);

// Why the connection failed, or "" if it hasn't.
const char *tls_error(const tls_conn_t *c);

const tls_stats_t *tls_stats(const tls_conn_t *c);

// The wolfSSL session, for protocol-specific calls (e.g. the keying-material exporter) once
// TLS_READY. NULL before the handshake starts.
WOLFSSL *tls_session(tls_conn_t *c);

#endif
