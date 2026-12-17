// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "tls/tls_versions.h"

WOLFSSL_CTX *tls_versions_ctx_new(bool tls13_only) {
    if (tls13_only) {
        // wolfSSL's hello lists every suite built, TLS 1.2's too, whatever the method. This
        // one lists TLS 1.3's alone, in wolfSSL's order, as NTS-KE's hello did before TLS 1.2
        // was built in (it now also carries an empty renegotiation_info, which is harmless):
        // nothing in it a TLS 1.2 server could take up.
        WOLFSSL_CTX *only = wolfSSL_CTX_new(wolfTLSv1_3_client_method());
        if (only && wolfSSL_CTX_set_cipher_list(only, "TLS13-AES256-GCM-SHA384:"
                                                      "TLS13-AES128-GCM-SHA256:"
                                                      "TLS13-CHACHA20-POLY1305-SHA256") !=
                        WOLFSSL_SUCCESS) {
            wolfSSL_CTX_free(only);
            only = NULL;
        }
        return only;
    }
    // The method that offers every version built, down to the lowest allowed: TLS 1.2, which is
    // also the oldest this build has (NO_OLD_TLS); set here so that it is said, not implied.
    WOLFSSL_CTX *ctx = wolfSSL_CTX_new(wolfSSLv23_client_method());
    if (!ctx)
        return NULL;
    if (wolfSSL_CTX_SetMinVersion(ctx, WOLFSSL_TLSV1_2) != WOLFSSL_SUCCESS ||
        wolfSSL_CTX_RequireExtendedMasterSecret(ctx) != WOLFSSL_SUCCESS) {
        wolfSSL_CTX_free(ctx);      // neither fails in this build: both only set a field
        return NULL;
    }
    return ctx;
}
