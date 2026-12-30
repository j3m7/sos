// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "tls/trust.h"

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/ssl.h>
#include <wolfssl/wolfcrypt/asn.h>
#include <wolfssl/error-ssl.h>
#include <wolfssl/wolfcrypt/ecc.h>
#include <wolfssl/wolfcrypt/error-crypt.h>

#include "core/cryptoheap.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "time/timesync.h"
#include "tls/certread.h"
#if SOS_HAVE_FILES
#include "tls/certstore.h"
#endif
#include "tls/tls_roots.h"

// 0 if the SubjectPublicKeyInfo holds an ECC key of at least WOLFSSL_MIN_ECC_BITS, else
// ECC_KEY_SIZE_E, or the decoding error: curves under that size aren't built at all
// (ECC_MIN_KEY_SZ follows it), so a P-224 key fails as an unknown curve.
static int ecc_size_check(const byte *spki, word32 len) {
    // a key: internal (psram.md §3.3)
    ecc_key *k = heap_alloc_in(HEAP_NET, HEAP_INTERNAL, sizeof(*k));
    if (!k)
        return MEMORY_E;
    word32 idx = 0;
    int r = wc_ecc_init(k);
    if (r == 0) {
        r = wc_EccPublicKeyDecode(spki, &idx, k, len);
        if (r == 0 && wc_ecc_size(k) * 8 < WOLFSSL_MIN_ECC_BITS)
            r = ECC_KEY_SIZE_E;
        wc_ecc_free(k);
    }
    heap_release(HEAP_NET, k);
    return r;
}

// 0 if `der` can be a trust anchor, NOT_CA_ERROR if it parses but can't, or the error that
// stopped the check (MEMORY_E, a parse error): never 0 without having looked.
static int ca_check(const uint8_t *der, size_t len) {
    if (!len || len > 0xffff)
        return ASN_PARSE_E;
    DecodedCert *dc = heap_alloc(HEAP_NET, sizeof(*dc));
    if (!dc)
        return MEMORY_E;
    wc_InitDecodedCert(dc, der, (word32)len, NULL);
    int r = certread(dc);
    if (r == 0 && (!dc->isCA || (dc->extKeyUsageSet && !(dc->extKeyUsage & KEYUSE_KEY_CERT_SIGN))))
        r = NOT_CA_ERROR;
    // wolfSSL's own ECC minimum for CAs compares the key's SubjectPublicKeyInfo length (91
    // bytes for P-256, 80 for P-224) with the minimum in bytes (32), so it never refuses one:
    // the key's real size is checked here (#499; upstream draft in the PR). RSA's check works.
    if (r == 0 && dc->keyOID == ECDSAk)
        r = ecc_size_check(dc->publicKey, dc->pubKeySize);
    wc_FreeDecodedCert(dc);
    heap_release(HEAP_NET, dc);
    return r;
}

bool tls_root_is_ca(const uint8_t *der, size_t len) {
    return ca_check(der, len) == 0;
}

// `r`, but MEMORY_E for a failure in which an allocation failed since cryptoheap_refused() said
// `before`: wolfSSL returns a parse error, or one of the key, for some of those.
static int memory_or(int r, uint32_t before) {
    return r != WOLFSSL_SUCCESS && cryptoheap_refused() != before ? MEMORY_E : r;
}

// Add a root without the CA check (the built-in ones are known to be CAs). Its own dates are
// ignored while the clock isn't set, or if `dates_ok`.
static int load_root(struct WOLFSSL_CTX *ctx, const uint8_t *der, size_t len, bool dates_ok) {
    word32 flags = timesync_clock_set() && !dates_ok ? WOLFSSL_LOAD_VERIFY_DEFAULT_FLAGS
                                                     : WOLFSSL_LOAD_FLAG_DATE_ERR_OKAY;
    uint32_t before = cryptoheap_refused();
    int r = wolfSSL_CTX_load_verify_buffer_ex(ctx, der, (long)len, WOLFSSL_FILETYPE_ASN1, 0, flags);
    return memory_or(r, before);
}

int tls_load_root_ex(struct WOLFSSL_CTX *ctx, const uint8_t *der, size_t len, bool dates_ok) {
    // wolfSSL adds these as WOLFSSL_USER_CA, which it doesn't check for CA:TRUE, and it never
    // looks at a signer's basicConstraints when building a path: a device certificate loaded
    // here would sign for any host name (audit F124, #489).
    uint32_t before = cryptoheap_refused();
    int r = ca_check(der, len);
    return r ? memory_or(r, before) : load_root(ctx, der, len, dates_ok);
}

int tls_load_root(struct WOLFSSL_CTX *ctx, const uint8_t *der, size_t len) {
    return tls_load_root_ex(ctx, der, len, false);
}

bool tls_root_undated(int r) {
    return r == ASN_AFTER_DATE_E || r == ASN_BEFORE_DATE_E;
}

const char *tls_root_error(int r) {
    switch (r) {
    case ASN_AFTER_DATE_E:
        return "expired";
    case ASN_BEFORE_DATE_E:
        return "not valid yet";
    case NOT_CA_ERROR:
        return "not a CA certificate";
    case MEMORY_E:
        return "out of memory";
    case ASN_OBJECT_ID_E:
    case ECC_CURVE_OID_E:
        return "unsupported ECC curve (P-256 or larger only)";
    case RSA_KEY_SIZE_E:
        return "RSA key smaller than 2048 bits";
    case ECC_KEY_SIZE_E:
        return "ECC key smaller than 256 bits";
    case ASN_PARSE_E:
    case BUFFER_E:
        return "can't be parsed as a certificate";
    default:
        return "unsupported key type or size?";
    }
}

int tls_trust_load(struct WOLFSSL_CTX *ctx, const uint8_t *extra, size_t extra_len, bool dates_ok,
                   const char **what, const char **unused, bool *undated) {
    *unused = NULL;
    *undated = false;
#if TLS_BUILTIN_ROOTS
    // A built-in root that fails is skipped, logged once, and the others still load: ISRG Root
    // X1 expires in 2035 while the root NTS needs runs to 2041, and a clock set years ahead
    // must not take every root with it (#487).
    static uint32_t logged;                     // bit i: tls_roots[i]'s failure was logged
    unsigned loaded = 0;
    int last = WOLFSSL_FAILURE;
    for (unsigned i = 0; i < tls_root_count; i++) {
        int r = load_root(ctx, tls_roots[i].der, tls_roots[i].len, dates_ok);
        uint32_t bit = i < 32 ? 1u << i : 0;
        if (r == WOLFSSL_SUCCESS) {
            loaded++;
            logged &= ~bit;
            continue;
        }
        if (r == MEMORY_E) {                    // not the root's fault: this connection fails
            *what = "loading the trusted roots";
            return r;
        }
        last = r;
        *undated |= tls_root_undated(r);
        if (!(logged & bit))
            log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "tls: built-in root %s not used: %s",
                    tls_roots[i].name, tls_root_error(r));
        logged |= bit;
    }
    if (!loaded) {
        *what = "loading root certificate";
        return last;
    }
#endif
#if SOS_HAVE_FILES
    // The card's approved roots. None is not an error here: with no CA in its context the
    // handshake refuses every server (ASN_NO_SIGNER_E), which names the root to add, and gives
    // `tls roots add` the chain it needs to add the first one (#1185). Out of memory halfway is:
    // a handshake with some of the roots would name one as missing that the file has.
    int n = certstore_load(ctx, dates_ok, unused, undated);
    if (n < 0) {
        *what = "loading the trusted roots";
        return n;
    }
#endif
    if (extra) {
        int r = tls_load_root_ex(ctx, extra, extra_len, dates_ok);
        if (r != WOLFSSL_SUCCESS) {
            *what = "loading the extra root";
            return r;
        }
    }
    return WOLFSSL_SUCCESS;
}
