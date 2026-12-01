// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "tls/trust.h"

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/ssl.h>
#include <wolfssl/wolfcrypt/asn.h>
#include <wolfssl/error-ssl.h>
#include <wolfssl/wolfcrypt/error-crypt.h>

#include "core/heaptag.h"
#include "time/timesync.h"
#include "tls/certstore.h"
#include "tls/tls_roots.h"

// 0 if `der` can be a trust anchor, NOT_CA_ERROR if it parses but can't, or the error that
// stopped the check (MEMORY_E, a parse error): never 0 without having looked.
static int ca_check(const uint8_t *der, size_t len) {
    if (!len || len > 0xffff)
        return ASN_PARSE_E;
    DecodedCert *dc = heap_alloc(HEAP_NET, sizeof(*dc));
    if (!dc)
        return MEMORY_E;
    wc_InitDecodedCert(dc, der, (word32)len, NULL);
    int r = wc_ParseCert(dc, CERT_TYPE, NO_VERIFY, NULL);
    if (r == 0 && (!dc->isCA || (dc->extKeyUsageSet && !(dc->extKeyUsage & KEYUSE_KEY_CERT_SIGN))))
        r = NOT_CA_ERROR;
    wc_FreeDecodedCert(dc);
    heap_release(HEAP_NET, dc);
    return r;
}

bool tls_root_is_ca(const uint8_t *der, size_t len) {
    return ca_check(der, len) == 0;
}

// Add a root without the CA check (the built-in ones are known to be CAs).
static int load_root(struct WOLFSSL_CTX *ctx, const uint8_t *der, size_t len) {
    word32 flags = timesync_clock_set() ? WOLFSSL_LOAD_VERIFY_DEFAULT_FLAGS
                                        : WOLFSSL_LOAD_FLAG_DATE_ERR_OKAY;
    return wolfSSL_CTX_load_verify_buffer_ex(ctx, der, (long)len, WOLFSSL_FILETYPE_ASN1, 0, flags);
}

int tls_load_root(struct WOLFSSL_CTX *ctx, const uint8_t *der, size_t len) {
    // wolfSSL adds these as WOLFSSL_USER_CA, which it doesn't check for CA:TRUE, and it never
    // looks at a signer's basicConstraints when building a path: a device certificate loaded
    // here would sign for any host name (audit F124, #489).
    int r = ca_check(der, len);
    return r ? r : load_root(ctx, der, len);
}

int tls_trust_load(struct WOLFSSL_CTX *ctx, const uint8_t *extra, size_t extra_len,
                   const char **what) {
    for (unsigned i = 0; i < tls_root_count; i++) {
        int r = load_root(ctx, tls_roots[i].der, tls_roots[i].len);
        if (r != WOLFSSL_SUCCESS) {
            *what = "loading root certificate";
            return r;
        }
    }
    certstore_load(ctx);                        // approved extra roots from the SD card, if any
    if (extra) {
        int r = tls_load_root(ctx, extra, extra_len);
        if (r != WOLFSSL_SUCCESS) {
            *what = "loading the extra root";
            return r;
        }
    }
    return WOLFSSL_SUCCESS;
}
