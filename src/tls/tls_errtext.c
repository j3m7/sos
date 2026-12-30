// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "tls/tls_errtext.h"

#include <stdio.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/ssl.h>
#include <wolfssl/wolfcrypt/error-crypt.h>

static const char no_tls13[] = "the server doesn't accept TLS 1.3, which this connection requires";

// A fatal alert's words; NULL: none of its own.
static const char *alert_text(int alert, bool tls13_only) {
    switch (alert) {
    case wolfssl_alert_protocol_version:
        return tls13_only ? no_tls13 : "the server accepts neither TLS 1.3 nor TLS 1.2";
    case handshake_failure:
        return "the server found no cipher suite, group or signature in common with SOS";
    case unrecognized_name:
        return "the server has no site of this host name";
    default:
        return NULL;
    }
}

static const char *error_text(int err, bool handshake, bool tls13_only) {
    // What isn't a TLS record at all, where a handshake's first answer should be: an SMTP or
    // IMAP greeting, an HTTP reply. Later in a connection these stay numbers.
    if (handshake && (err == UNKNOWN_RECORD_TYPE || err == LENGTH_ERROR))
        return "the server's answer isn't TLS (a STARTTLS or plain-text port?)";
    switch (err) {
    case ASN_NO_SIGNER_E:
        return "the server's certificate isn't signed by a root this firmware trusts";
    case ASN_AFTER_DATE_E:
        return "the server's certificate has expired (or this board's clock is ahead)";
    case ASN_BEFORE_DATE_E:
        return "the server's certificate isn't valid yet (is this board's clock set?)";
    case DOMAIN_NAME_MISMATCH:
        return "the server's certificate is for another host name";
    case ASN_SIG_CONFIRM_E:
    case VERIFY_CERT_ERROR:
        return "the server's certificate failed verification";
    case RSA_KEY_SIZE_E:
    case ECC_KEY_SIZE_E:
        return "a certificate's key is too small (RSA under 2048 bits, ECC under 256)";
    case ASN_SELF_SIGNED_E:
        return "the server's certificate is self-signed";
    case FATAL_ERROR:
        return "the server sent a fatal TLS alert";
    case SOCKET_ERROR_E:
    case SOCKET_PEER_CLOSED_E:
        return "the connection failed or was closed";
    case VERSION_ERROR:
    case UNSUPPORTED_PROTO_VERSION:
        return tls13_only ? no_tls13
                          : "the server's TLS version was refused (older than 1.2, or a downgrade)";
    case EXT_MASTER_SECRET_NEEDED_E:
        return "the server's TLS 1.2 lacks the extended master secret (RFC 7627)";
    case SECURE_RENEGOTIATION_E:
        return "the server's TLS 1.2 lacks renegotiation protection (RFC 5746)";
    case MATCH_SUITE_ERROR:
    case ECC_CURVE_ERROR:
        return "no cipher suite or key exchange group in common with the server";
    case MEMORY_E:
        return "out of memory";
    default:
        return NULL;
    }
}

void tls_error_format(char *out, size_t cap, const char *what, int err, int alert,
                      bool handshake, bool tls13_only) {
    const char *text = error_text(err, handshake, tls13_only);
    // An alert's own words are about a handshake: later (a server that wanted to renegotiate
    // and gave up with handshake_failure, say) the alert is shown by its number.
    const char *named = err == FATAL_ERROR && alert >= 0 && handshake
                            ? alert_text(alert, tls13_only) : NULL;
    if (named)
        snprintf(out, cap, "%s: %s (%d)", what, named, err);
    else if (text && err == FATAL_ERROR && alert >= 0)
        snprintf(out, cap, "%s: %s, number %d (%d)", what, text, alert, err);
    else if (text)
        snprintf(out, cap, "%s: %s (%d)", what, text, err);
    else
        snprintf(out, cap, "%s failed: wolfSSL error %d", what, err);
}

void tls_error_roots_unused(char *out, size_t cap, const char *what, int err, const char *why) {
    snprintf(out, cap, "%s: the approved root list wasn't used (%s); see 'tls roots' (%d)", what, why,
             err);
}

void tls_name_text(char *out, size_t cap, const char *s, size_t n) {
    size_t i = 0;
    for (; i < n && i < cap - 1 && s[i]; i++) {
        unsigned char c = (unsigned char)s[i];
        out[i] = c < 0x20 || c == 0x7f ? '?' : (char)c;
    }
    out[i] = '\0';
}
