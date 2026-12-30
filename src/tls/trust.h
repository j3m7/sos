// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The trust anchors of one TLS connection. Every connection gets a WOLFSSL_CTX of its own
// (tls.c), and wolfSSL keeps CAs per CTX, so what's loaded here is that connection's alone: the
// approved roots file on the card (certstore.h; the built-in roots, tls_roots.h, in a build
// without a card), and optionally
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
// The same, the root's own dates ignored also on a set clock if `dates_ok` (a connection with
// dates relaxed: tls_dates_waived()).
int tls_load_root_ex(struct WOLFSSL_CTX *ctx, const uint8_t *der, size_t len, bool dates_ok);

// Both return MEMORY_E for a root that didn't load because an allocation failed, whatever wolfSSL
// made of it.

// Why tls_load_root() refused a root, for people: "expired", "not valid yet", "not a CA
// certificate", "out of memory", the key too small (RSA under 2048 bits, ECC under 256), an
// unsupported ECC curve, "can't be parsed as a certificate", or "unsupported key type or
// size?" for anything else.
const char *tls_root_error(int r);
// Whether that error is about the root's own dates.
bool tls_root_undated(int r);

// Load a new connection's trust anchors into `ctx`: the approved card file (a missing or changed
// file only logs) and `extra` (extra_len bytes of DER) if not NULL. With no root at all this
// still succeeds, and the handshake then refuses every server for want of a trusted root. A build
// without a card loads the built-in roots instead: one that can't be loaded (expired, with the
// clock set) is skipped and logged once by name, and none at all is an error. `dates_ok`: every root's own dates are ignored, as while the clock isn't
// set (the connection's dates are waived: tls_dates_waived()). Returns WOLFSSL_SUCCESS; or,
// with *what naming it, the wolfSSL error of the last built-in root if no root loaded at all
// ("loading root certificate"), or of the extra root ("loading the extra root"), or MEMORY_E if
// memory ran out while the roots loaded ("loading the trusted roots"). *unused: why
// none of an approved card file's roots were loaded, else NULL (certstore_load()). *undated: some root
// was left out whose only fault is its own dates, so a clock that is wrong may be why a server isn't
// trusted; never with `dates_ok`.
int tls_trust_load(struct WOLFSSL_CTX *ctx, const uint8_t *extra, size_t extra_len, bool dates_ok,
                   const char **what, const char **unused, bool *undated);

#endif
