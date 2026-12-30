// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Would a board use every certificate in this roots.pem? The file is read with the firmware's
// bundle parser (src/tls/certbundle.c) and each certificate loaded with the firmware's root
// check and its wolfSSL build (src/tls/trust.c): what `tls roots approve` and a connection do.
// tools/test/root-bundle-test.sh runs it on what tools/root-bundle.sh writes, so the tool can't
// call a root usable that a board then skips (#1145: two roots with serial number 0).
//
//   root_bundle_check <roots.pem>
//
// Prints a line per certificate; exit status 0 if the board would use them all, 1 if it would
// refuse any or the file doesn't parse, 2 on bad usage.

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/ssl.h>

#include "core/cryptoheap.h"
#include "core/log.h"
#include "time/timesync.h"
#include "tls/certbundle.h"
#include "tls/certstore.h"
#include "tls/trust.h"

// --- stand-ins for trust.c's firmware neighbours ---------------------------------------------

bool timesync_clock_set(void) {
    return true;                        // dates are checked, as on a board whose clock is set
}

void log_msg(int priority, const char *fmt, ...) {
    (void)priority;
    (void)fmt;
}

uint32_t cryptoheap_refused(void) { return 0; }
int certstore_load(struct WOLFSSL_CTX *ctx, bool dates_ok, const char **unused, bool *undated) {
    (void)undated;
    *unused = NULL;
    (void)ctx;
    (void)dates_ok;
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: %s <roots.pem>\n", argv[0]);
        return 2;
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f) {
        fprintf(stderr, "%s: can't read %s\n", argv[0], argv[1]);
        return 2;
    }
    static uint8_t buf[CERTSTORE_FILE_MAX + 1];
    size_t len = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    if (len > CERTSTORE_FILE_MAX) {
        printf("%s: over %u bytes: the board doesn't read it\n", argv[1], (unsigned)CERTSTORE_FILE_MAX);
        return 1;
    }

    static certbundle_cert_t certs[CERTBUNDLE_MAX_CERTS];
    const char *why = NULL;
    size_t count = certbundle_parse_in_place(buf, len, certs, CERTBUNDLE_MAX_CERTS, &why);
    if (!count) {
        printf("%s: %s\n", argv[1], why ? why : "no certificates");
        return 1;
    }

    wolfSSL_Init();
    WOLFSSL_CTX *ctx = wolfSSL_CTX_new(wolfTLSv1_3_client_method());
    if (!ctx) {
        fprintf(stderr, "%s: no wolfSSL context\n", argv[0]);
        return 2;
    }
    unsigned refused = 0;
    for (size_t i = 0; i < count; i++) {
        int r = tls_load_root(ctx, buf + certs[i].off, certs[i].len);
        if (r == WOLFSSL_SUCCESS) {
            printf("%2zu. usable\n", i + 1);
        } else {
            printf("%2zu. REFUSED: %s (%d)\n", i + 1, tls_root_error(r), r);
            refused++;
        }
    }
    wolfSSL_CTX_free(ctx);
    wolfSSL_Cleanup();
    printf("%zu certificate(s), %u refused\n", count, refused);
    return refused ? 1 : 0;
}
