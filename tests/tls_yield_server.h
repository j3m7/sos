// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// tests/test_tls_yield.c's server side (also tests/test_tls_keyupdate.c's): a certificate chain
// and a TLS server (1.3 unless told otherwise), both OpenSSL, over memory. In a file of its own because OpenSSL's headers and wolfSSL's can't be
// included together.

#ifndef SOS_TLS_YIELD_SERVER_H
#define SOS_TLS_YIELD_SERVER_H

#include <stdbool.h>

// The certificates: an RSA-2048 root signs a P-384 intermediate (1), which signs a P-384
// intermediate (2), which signs the P-256 leaf for YIELD_HOST. ROOT_OTHER: another root with
// the same name and a different key.
// Cross-signing (WOLFSSL_ALT_CERT_CHAINS, docs/design/tls-roots-add.md §4.2.1): OLD is another
// self-signed root; CROSS has ROOT's name and key but is issued by OLD (as imap.gmail.com sends
// GTS Root R4 issued by GlobalSign Root CA). IMP is a CA named like intermediate 2 with a key of
// its own, issued by ROOT_OTHER, so nothing trusted verifies it; LEAF_IMP is a leaf for
// YIELD_HOST that IMP signs, so its only path goes through IMP.
// Serial number 0 (#1145): ZROOT is a self-signed root with it, as some roots in use have;
// ZLEAF is a leaf for YIELD_HOST that ZROOT signs, ZLEAF0 another one whose own serial is 0.
typedef enum {
    Y_ROOT, Y_ROOT_OTHER, Y_INTER1, Y_INTER2, Y_LEAF,
    Y_OLD, Y_CROSS, Y_IMP, Y_LEAF_IMP,
    Y_ZROOT, Y_ZLEAF, Y_ZLEAF0,
    Y_CERTS
} yield_cert_t;

#define YIELD_HOST "test.sos.example"

// Make the keys and certificates, valid for a day from an hour ago. Exits if it fails.
void yield_chain_make(void);

// A certificate's DER; its length, or 0 if cap is too small.
int yield_cert_der(yield_cert_t which, unsigned char *out, int cap);

typedef struct yield_server yield_server_t;

// A server that sends chain[0..n) (leaf first) with the leaf's key; tamper: one byte of the
// signature of chain[1] flipped.
yield_server_t *yield_server_new(const yield_cert_t *chain, int n, bool tamper);
// What the servers made from now on speak: TLS 1.3 only (as at the start), 1.2 only (a server
// without TLS 1.3, as cdn.kernel.org), both, or 1.1 only (older than anything SOS offers; false
// if this OpenSSL can't). no_ems: a TLS 1.2 server that doesn't take the extended master secret.
typedef enum { Y_V13, Y_V12, Y_V12_13, Y_V11 } yield_versions_t;
bool yield_server_versions(yield_versions_t v, bool no_ems);
void yield_server_step(yield_server_t *s);                         // handshake or nothing
int yield_server_take(yield_server_t *s, char *buf, int sz);        // bytes for the client
int yield_server_give(yield_server_t *s, const char *buf, int sz);  // bytes from the client
int yield_server_send(yield_server_t *s, const char *text);         // application data
int yield_server_send_n(yield_server_t *s, const void *data, int n);    // the same, a record per 16 KB
void yield_server_pad(yield_server_t *s, int to);       // records padded to a multiple of this (TLS
                                                        // 1.3); before the handshake
int yield_server_recv(yield_server_t *s, char *buf, int sz);        // application data read
// A KeyUpdate asking the client for one in return (tests/test_tls_keyupdate.c): 1, or 0 if
// OpenSSL refused.
int yield_server_key_update(yield_server_t *s);
int yield_server_key_update_quiet(yield_server_t *s);       // one that asks for none in return
// One record with n KeyUpdates in it, which OpenSSL itself never sends, in out: the first after the
// handshake of a yield_server_new_plain() server, whose own state isn't changed. Its length.
yield_server_t *yield_server_new_plain(const yield_cert_t *chain, int n);   // no session tickets
int yield_server_packed_updates(yield_server_t *s, int n, unsigned char *out, int cap);
// TLS 1.2: ask the client to negotiate again (a HelloRequest). 1, or 0 if OpenSSL refused.
int yield_server_renegotiate(yield_server_t *s);
void yield_server_free(yield_server_t *s);

#endif
