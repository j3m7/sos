// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "tls/trust.h"

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/ssl.h>

#include "time/timesync.h"
#include "tls/certstore.h"
#include "tls/tls_roots.h"

int tls_load_root(struct WOLFSSL_CTX *ctx, const uint8_t *der, size_t len) {
    word32 flags = timesync_clock_set() ? WOLFSSL_LOAD_VERIFY_DEFAULT_FLAGS
                                        : WOLFSSL_LOAD_FLAG_DATE_ERR_OKAY;
    return wolfSSL_CTX_load_verify_buffer_ex(ctx, der, (long)len, WOLFSSL_FILETYPE_ASN1, 0, flags);
}

int tls_trust_load(struct WOLFSSL_CTX *ctx, const uint8_t *extra, size_t extra_len,
                   const char **what) {
    for (unsigned i = 0; i < tls_root_count; i++) {
        int r = tls_load_root(ctx, tls_roots[i].der, tls_roots[i].len);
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
