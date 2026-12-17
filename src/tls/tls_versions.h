// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_TLS_VERSIONS_H
#define SOS_TLS_VERSIONS_H

#include <stdbool.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/ssl.h>

// The wolfSSL context of one client connection, set to the TLS versions it may use (tls.c's
// setup_session()). NULL: out of memory. Apart from tls.c so the host tests make their
// handshakes with the same context the firmware does (tests/test_tls_yield.c).
//
// TLS 1.3, and for a server without it TLS 1.2 (#1326): nothing older. TLS 1.2 only with the
// extended master secret (RFC 7627, section 5.2; RFC 9325, section 3.5): a server without it
// is refused (EXT_MASTER_SECRET_NEEDED_E). What else holds TLS 1.2 to today's practice is the
// build's (config/user_settings.h): the suites, the renegotiation_info check, no SHA-1
// signatures.
// That a server which has TLS 1.3 isn't talked down to 1.2 by someone in the middle is
// wolfSSL's check of the ServerHello's downgrade mark (RFC 8446, section 4.1.3), which gives
// VERSION_ERROR.
//
// tls13_only: TLS 1.3 and nothing else, for a protocol whose standard forbids older versions:
// NTS-KE (RFC 8915, section 3: "Implementations MUST NOT negotiate TLS versions earlier than
// 1.3").
WOLFSSL_CTX *tls_versions_ctx_new(bool tls13_only);

#endif
