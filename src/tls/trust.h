// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The trust anchors of one TLS connection. Every connection gets a WOLFSSL_CTX of its own
// (tls.c), and wolfSSL keeps CAs per CTX, so what's loaded here is that connection's alone: the
// built-in roots (tls_roots.h), the approved /certs/roots.pem (certstore.h), and optionally
// one extra root for that connection only, which `tls roots add` uses to prove a candidate
// root before anyone trusts it (docs/design/tls-roots-add.md §4.3). Host-tested
// (tests/test_certchain.c) with the firmware's wolfSSL settings.

#ifndef SOS_TLS_TRUST_H
#define SOS_TLS_TRUST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct WOLFSSL_CTX;

// Whether a certificate (DER) can be a trust anchor: it parses, says CA:TRUE, and its key usage,
// if it has one, includes keyCertSign. wolfSSL doesn't check either for roots loaded here, so
// a device's own CA:FALSE certificate would otherwise vouch for any host name (#489).
bool tls_root_is_ca(const uint8_t *der, size_t len);

// Add a trust anchor (DER) to a TLS context: NOT_CA_ERROR if it parses but isn't a CA by
// tls_root_is_ca()'s rules, and nothing is loaded without that check. While the
// clock isn't set, a root's own dates can't be checked, so they're ignored then, as tls.c's
// verify_cb() does for the chain. Returns the wolfSSL result (WOLFSSL_SUCCESS).
int tls_load_root(struct WOLFSSL_CTX *ctx, const uint8_t *der, size_t len);

// Load a new connection's trust anchors into `ctx`: the built-in roots, the approved card file
// (if any; a missing or changed file only logs), and `extra` (extra_len bytes of DER) if not
// NULL. Returns WOLFSSL_SUCCESS, or the wolfSSL error of the first anchor that failed, with
// *what naming it ("loading root certificate", "loading the extra root").
int tls_trust_load(struct WOLFSSL_CTX *ctx, const uint8_t *extra, size_t extra_len,
                   const char **what);

#endif
