// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Checks on single certificates and links, for `tls roots add` (docs/design/tls-roots-add.md
// §4.2): what a certificate says about itself (names, CA, self-signed, dates, key, the AIA
// caIssuers URL, fingerprint), and whether one certificate issued another. wolfSSL, with the
// firmware's settings; host-tested (tests/test_certchain.c) and fuzzed (fuzz_certchain).
//
// Every certificate here is someone else's: names and URLs are copied as printable ASCII only,
// and nothing is trusted because of what these functions say. Trust comes from the person at
// the console (§5.1).

#ifndef SOS_CERTCHECK_H
#define SOS_CERTCHECK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/sha256.h>

#define CERTCHECK_NAME_MAX 63           // a common name, as shown
#define CERTCHECK_URL_MAX 255           // an AIA caIssuers URL (HTTP_URL_MAX in net/http.h)

typedef struct {
    char subject_cn[CERTCHECK_NAME_MAX + 1];    // "" if none; non-printable bytes as '?'
    char issuer_cn[CERTCHECK_NAME_MAX + 1];
    bool ca;                    // basicConstraints CA:TRUE
    bool self_issued;           // subject name = issuer name
    bool self_signed;           // a self-issued CA whose own key verifies its signature
    int64_t not_before;         // seconds since 1970 (UTC); 0 if unreadable
    int64_t not_after;
    const char *key_type;       // "RSA", "ECDSA", "Ed25519" or "other"
    unsigned key_bits;          // 0 if not known
    // The first AIA caIssuers URI that is a plain "http://" or "https://" URL of printable
    // ASCII and fits; "" if none. aia_skipped: there was a caIssuers entry not taken.
    char aia_url[CERTCHECK_URL_MAX + 1];
    bool aia_skipped;
    uint8_t sha256[WC_SHA256_DIGEST_SIZE];  // of the DER: the fingerprint shown before 'yes'
} certcheck_info_t;

// Read one DER certificate. False (and *why) if wolfSSL can't parse it or there's no memory.
// Signature checks other than self_signed's aren't made here.
bool certcheck_info(const uint8_t *der, size_t len, certcheck_info_t *out, const char **why);

// A certificate's date (UTCTime, 13 bytes, or GeneralizedTime, 15, ending in Z; with or without
// its tag and length) as Unix time in *t. False, *t 0, for any other form: wolfSSL accepts a
// few more, and such a date is then shown as unknown rather than as 1970 (#534, audit F141).
bool certcheck_date(const uint8_t *d, int n, int64_t *t);

// Does `issuer` issue `cert`? True only if `issuer` parses and is a CA, `cert`'s issuer name is
// `issuer`'s subject name, and wolfSSL verifies `cert` with only `issuer` trusted (as
// wolfSSL_CertManagerVerifyBuffer() does, but parsing a CA `cert` as a chain CA): its signature,
// and also `cert`'s validity dates and `issuer`'s path length limit (a CA below a pathlen:0 CA
// fails; VerifyBuffer alone doesn't check that). `issuer`'s own dates don't count
// here: it is checked as a link, and the second handshake checks the whole chain (§4.3). The
// dates need the clock set: `tls roots add` refuses to start without it. False with *why, a short
// reason naming what failed, otherwise.
bool certcheck_link(const uint8_t *issuer, size_t issuer_len, const uint8_t *cert,
                    size_t cert_len, const char **why);

#endif
