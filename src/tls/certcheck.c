// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "tls/certcheck.h"

#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/ssl.h>
#include <wolfssl/wolfcrypt/asn.h>
#include <wolfssl/wolfcrypt/error-crypt.h>
#include <wolfssl/wolfcrypt/hash.h>
#include <wolfssl/wolfcrypt/rsa.h>

#include "core/heaptag.h"
#include "time/timeconv.h"
#include "tls/certread.h"

// Copy n bytes of someone else's text as printable ASCII ('?' for anything else), cut to fit.
static void copy_printable(char *out, size_t cap, const char *s, size_t n) {
    if (n > cap - 1)
        n = cap - 1;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        out[i] = c >= 0x20 && c <= 0x7e ? (char)c : '?';
    }
    out[n] = '\0';
}

// One parser for a certificate's date, shared with certstore.c (#534, audit F141).
bool certcheck_date(const uint8_t *d, int n, int64_t *t) {
    *t = 0;
    if (!d)
        return false;
    if (n > 2 && (d[0] == 0x17 || d[0] == 0x18) && d[1] == n - 2) {
        d += 2;
        n -= 2;
    }
    int digits = n == 13 ? 12 : n == 15 ? 14 : 0;
    if (!digits || d[n - 1] != 'Z')
        return false;
    for (int i = 0; i < digits; i++)
        if (d[i] < '0' || d[i] > '9')
            return false;
    int v[6], k;
    if (digits == 12) {
        int yy = (d[0] - '0') * 10 + (d[1] - '0');
        v[0] = yy < 50 ? 2000 + yy : 1900 + yy;     // RFC 5280's UTCTime window
        k = 2;
    } else {
        v[0] = (d[0] - '0') * 1000 + (d[1] - '0') * 100 + (d[2] - '0') * 10 + (d[3] - '0');
        k = 4;
    }
    for (int i = 1; i < 6; i++, k += 2)
        v[i] = (d[k] - '0') * 10 + (d[k + 1] - '0');
    timeconv_cal_t cal = {.year = v[0], .month = v[1], .day = v[2], .hour = v[3], .min = v[4],
                          .sec = v[5]};
    return timeconv_from_cal(&cal, t);
}

// A date as Unix time; 0 if it can't be read.
static int64_t cert_date(const uint8_t *d, int n) {
    int64_t t;
    return certcheck_date(d, n, &t) ? t : 0;
}

// The CN in a name as wolfSSL writes it ("/C=US/O=Org/CN=Name"): the last "/CN=" component. Inside
// a component a slash, plus or backslash has a backslash before it, which is left out here.
static void name_cn(const char *name, char *out, size_t cap) {
    const char *cn = NULL;
    for (const char *p = name; *p; p++) {
        if (*p == '\\' && p[1])
            p++;
        else if (!strncmp(p, "/CN=", 4))
            cn = p + 4;
    }
    size_t n = 0;
    for (; cn && *cn && *cn != '/' && n < cap - 1; cn++) {
        if (*cn == '\\' && cn[1])
            cn++;
        copy_printable(out + n, 2, cn, 1);
        n++;
    }
    out[n] = '\0';
}

static bool is_web_url(const uint8_t *u, word32 n) {
    size_t skip = n >= 7 && !memcmp(u, "http://", 7) ? 7 : n >= 8 && !memcmp(u, "https://", 8) ? 8 : 0;
    if (!skip || n == skip || n > CERTCHECK_URL_MAX)
        return false;
    for (word32 i = 0; i < n; i++)
        if (u[i] <= 0x20 || u[i] > 0x7e)
            return false;
    return true;
}

static unsigned rsa_bits(const DecodedCert *dc) {
    // a key: internal (psram.md §3.3)
    RsaKey *key = heap_alloc_in(HEAP_NET, HEAP_INTERNAL, sizeof(*key));
    if (!key)
        return 0;
    unsigned bits = 0;
    word32 idx = 0;
    if (wc_InitRsaKey(key, NULL) == 0) {
        if (wc_RsaPublicKeyDecode(dc->publicKey, &idx, key, dc->pubKeySize) == 0) {
            int sz = wc_RsaEncryptSize(key);
            bits = sz > 0 ? (unsigned)sz * 8 : 0;
        }
        wc_FreeRsaKey(key);
    }
    heap_release(HEAP_NET, key);
    return bits;
}

static void key_info(const DecodedCert *dc, certcheck_info_t *out) {
    out->key_type = "other";
    out->key_bits = 0;
    if (dc->keyOID == RSAk) {
        out->key_type = "RSA";
        out->key_bits = rsa_bits(dc);
    } else if (dc->keyOID == ECDSAk) {
        out->key_type = "ECDSA";
        out->key_bits = dc->pkCurveOID == ECC_SECP256R1_OID   ? 256
                        : dc->pkCurveOID == ECC_SECP384R1_OID ? 384
                        : dc->pkCurveOID == ECC_SECP521R1_OID ? 521 : 0;
    } else if (dc->keyOID == ED25519k) {
        out->key_type = "Ed25519";
        out->key_bits = 256;
    }
}

// A throwaway certificate manager trusting only `ca` (its own dates ignored); NULL if wolfSSL
// won't take it as a CA.
static WOLFSSL_CERT_MANAGER *manager_with(const uint8_t *ca, size_t len) {
    WOLFSSL_CERT_MANAGER *cm = wolfSSL_CertManagerNew();
    if (cm && wolfSSL_CertManagerLoadCABuffer_ex(cm, ca, (long)len, WOLFSSL_FILETYPE_ASN1, 0,
                                                 WOLFSSL_LOAD_FLAG_DATE_ERR_OKAY) !=
                  WOLFSSL_SUCCESS) {
        wolfSSL_CertManagerFree(cm);
        cm = NULL;
    }
    return cm;
}

// wolfSSL's verdict on `cert` with only `ca` trusted: 0, or a wolfSSL error (dates included).
// This is what wolfSSL_CertManagerVerifyBuffer() does (ParseCertRelative() with VERIFY against
// the manager), except that a CA certificate is parsed as a chain CA (CHAIN_CERT_TYPE), the only
// type for which wolfSSL checks the issuer's path length limit: VerifyBuffer always uses
// CERT_TYPE, so it would let a CA below a pathlen:0 CA through.
static int verify_with(const uint8_t *ca, size_t ca_len, const uint8_t *cert, size_t cert_len,
                       bool cert_is_ca) {
    WOLFSSL_CERT_MANAGER *cm = manager_with(ca, ca_len);
    if (!cm)
        return ASN_NO_SIGNER_E;
    int r = MEMORY_E;
    DecodedCert *dc = heap_alloc(HEAP_NET, sizeof(*dc));
    if (dc) {
        wc_InitDecodedCert(dc, cert, (word32)cert_len, NULL);
        r = wc_ParseCert(dc, cert_is_ca ? CHAIN_CERT_TYPE : CERT_TYPE, VERIFY, cm);
        wc_FreeDecodedCert(dc);
        heap_release(HEAP_NET, dc);
    }
    wolfSSL_CertManagerFree(cm);
    return r;
}

static bool is_date_error(int r) {
    return r == ASN_BEFORE_DATE_E || r == ASN_AFTER_DATE_E;
}

bool certcheck_info(const uint8_t *der, size_t len, certcheck_info_t *out, const char **why) {
    memset(out, 0, sizeof(*out));
    out->key_type = "other";
    *why = NULL;
    if (!len || len > 0xffff) {
        *why = "not a certificate (size)";
        return false;
    }
    DecodedCert *dc = heap_alloc(HEAP_NET, sizeof(*dc));
    if (!dc) {
        *why = "out of memory";
        return false;
    }
    wc_InitDecodedCert(dc, der, (word32)len, NULL);
    bool ok = certread(dc) == 0;
    if (!ok) {
        *why = "wolfSSL can't parse the certificate";
    } else {
        if (dc->subjectCN && dc->subjectCNLen > 0)
            copy_printable(out->subject_cn, sizeof(out->subject_cn), dc->subjectCN,
                           (size_t)dc->subjectCNLen);
        name_cn(dc->issuer, out->issuer_cn, sizeof(out->issuer_cn));
        out->ca = dc->isCA;
        out->self_issued = !memcmp(dc->subjectHash, dc->issuerHash, sizeof(dc->subjectHash));
        out->not_before = cert_date(dc->beforeDate, dc->beforeDateLen);
        out->not_after = cert_date(dc->afterDate, dc->afterDateLen);
        key_info(dc, out);
        for (unsigned i = 0; i < dc->extAuthInfoListSz && i < WOLFSSL_MAX_AIA_ENTRIES; i++) {
            const WOLFSSL_AIA_ENTRY *e = &dc->extAuthInfoList[i];
            if (e->method != AIA_CA_ISSUER_OID)
                continue;
            if (!out->aia_url[0] && e->uri && is_web_url(e->uri, e->uriSz))
                copy_printable(out->aia_url, sizeof(out->aia_url), (const char *)e->uri,
                               e->uriSz);
            else
                out->aia_skipped = true;
        }
    }
    wc_FreeDecodedCert(dc);
    heap_release(HEAP_NET, dc);
    if (!ok)
        return false;
    // Self-signed: self-issued, and it verifies itself (its own dates don't matter here).
    if (out->self_issued && out->ca) {
        int r = verify_with(der, len, der, len, false);
        out->self_signed = r == 0 || is_date_error(r);
    }
    if (wc_Sha256Hash(der, (word32)len, out->sha256)) {
        *why = "out of memory";
        return false;
    }
    return true;
}

bool certcheck_link(const uint8_t *issuer, size_t issuer_len, const uint8_t *cert,
                    size_t cert_len, const char **why) {
    *why = NULL;
    if (!issuer_len || issuer_len > 0xffff || !cert_len || cert_len > 0xffff) {
        *why = "not a certificate (size)";
        return false;
    }
    DecodedCert *dc = heap_alloc(HEAP_NET, sizeof(*dc));
    if (!dc) {
        *why = "out of memory";
        return false;
    }
    // The names first: wolfSSL's verdict would be "no signer" for a wrong issuer, which says
    // less.
    uint8_t subject_hash[sizeof(dc->subjectHash)];
    bool ok = false, cert_is_ca = false;
    wc_InitDecodedCert(dc, issuer, (word32)issuer_len, NULL);
    if (certread(dc) != 0)
        *why = "the issuer's certificate can't be parsed";
    else if (!dc->isCA)
        *why = "the issuer's certificate isn't a CA";
    else {
        memcpy(subject_hash, dc->subjectHash, sizeof(subject_hash));
        ok = true;
    }
    wc_FreeDecodedCert(dc);
    if (ok) {
        wc_InitDecodedCert(dc, cert, (word32)cert_len, NULL);
        if (certread(dc) != 0) {
            *why = "the certificate can't be parsed";
            ok = false;
        } else if (memcmp(dc->issuerHash, subject_hash, sizeof(subject_hash))) {
            *why = "its issuer's name isn't this certificate's subject";
            ok = false;
        }
        cert_is_ca = dc->isCA;
        wc_FreeDecodedCert(dc);
    }
    heap_release(HEAP_NET, dc);
    if (!ok)
        return false;
    int r = verify_with(issuer, issuer_len, cert, cert_len, cert_is_ca);
    if (r == 0)
        return true;
    *why = r == ASN_AFTER_DATE_E      ? "the certificate has expired"
           : r == ASN_BEFORE_DATE_E   ? "the certificate isn't valid yet"
           : r == ASN_PATHLEN_INV_E   ? "the issuer may not issue CA certificates (path length)"
           : r == ASN_NO_SIGNER_E     ? "wolfSSL won't take the issuer as a CA"
           : r == ASN_SIG_CONFIRM_E   ? "the signature doesn't verify with the issuer's key"
                                      : "wolfSSL rejects the certificate";
    return false;
}
