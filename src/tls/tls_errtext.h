// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_TLS_ERRTEXT_H
#define SOS_TLS_ERRTEXT_H

#include <stdbool.h>
#include <stddef.h>

// A connection's error text is kept in this many bytes (tls.c): the words below are written to
// fit after "TLS handshake: ", with the error number.
#define TLS_ERROR_MAX 200         // a mail server's refusal of STARTTLS is a sentence or two

// What a failed wolfSSL call is reported as (tls.c's wolf_error()). Pure C over wolfSSL's error
// and alert numbers, host tested (tests/test_tls_yield.c).
//
// The errors a person meets and can act on get words: "<what>: <words> (<err>)". Any other is
// "<what> failed: wolfSSL error <err>", the number being what wolfSSL's documentation lists.
// wolfSSL's own table of error texts is not built (NO_ERROR_STRINGS in config/user_settings.h:
// about 20 KB for some hundreds of messages, nearly all about things this firmware doesn't do).
//
// alert: when err is FATAL_ERROR (the server ended the handshake with a fatal alert), the
// alert's description as received (wolfSSL_get_alert_history()'s last_rx.code), else -1. The
// alert says why, and the ones that mean "this server and SOS have nothing in common" get words
// of their own, since no root certificate helps there and the bare "fatal alert" was taken for
// a trust problem:
// - protocol_version (70): the server has none of the versions offered. SOS offers TLS 1.3 and
//   1.2 (#1326), so the server is older than both; with tls13_only (NTS-KE, tls_opts_t), where
//   only 1.3 was offered, it is a server without TLS 1.3.
// - handshake_failure (40): no cipher suite, group or signature algorithm in common: a server
//   with only CBC suites, RSA key exchange or finite-field Diffie-Hellman, none of which SOS
//   has.
// - unrecognized_name (112): the server has no site of that host name.
// Any other alert is reported with its number (RFC 8446, section 6).
//
// Errors of wolfSSL's own that are about versions and TLS 1.2: a ServerHello of a version not
// offered, or one that carries TLS 1.3's downgrade mark (VERSION_ERROR), and a TLS 1.2 server
// without the extended master secret or the renegotiation_info answer, both of which this
// build requires (config/user_settings.h).
//
// handshake: the call that failed was the handshake's. Only then do an alert's own words apply,
// and only then is an answer that isn't a TLS record at all (UNKNOWN_RECORD_TYPE, LENGTH_ERROR:
// a STARTTLS port's greeting, plain HTTP) called that; in a read or write both stay numbers.
void tls_error_format(char *out, size_t cap, const char *what, int err, int alert,
                      bool handshake, bool tls13_only);

// ASN_NO_SIGNER_E when a root list is approved and wasn't used (tls_stats_t.roots_unused, `why`):
// the server's root may well be in it, so the text is about the list. It fits HTTP_ERROR_MAX,
// net/http.h's, with the longest reason (CERTSTORE_UNUSED_MAX).
void tls_error_roots_unused(char *out, size_t cap, const char *what, int err, const char *why);

// A name from a certificate (n bytes, or up to a NUL) as one line of text, cut to fit cap: a line
// break, a tab or another ASCII control character is '?'. Other bytes are as they came.
void tls_name_text(char *out, size_t cap, const char *s, size_t n);

#endif
