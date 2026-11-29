// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `tls roots add` (docs/design/tls-roots-add.md): what a server sends, or an AIA download over
// plain http, through the firmware's wolfSSL (DecodeCert parses every certificate's AIA list)
// and src/tls/certcheck.c, and what's on the card through src/tls/certchain.c. Input: a 2-byte
// big-endian length n, then certificate A (n bytes, cut to what's there), then B (the rest):
// - certcheck_info() on A and on B: the names and the URL must be terminated printable ASCII,
//   and the URL an http(s) one;
// - certcheck_link(A, B): does A issue B;
// - certchain_append(old = B, new = A): the new file, which certchain_append() itself parses
//   again and compares, must fit the buffer.

#include <stdlib.h>
#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/ssl.h>

#include "fuzz.h"
#include "tls/certchain.h"
#include "tls/certcheck.h"

static void check_text(const char *s, size_t cap) {
    size_t n = strnlen(s, cap);
    if (n == cap)
        abort();                                // not terminated
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)s[i] < 0x20 || (unsigned char)s[i] > 0x7e)
            abort();                            // not printable ASCII
}

static void info(const uint8_t *der, size_t len) {
    certcheck_info_t ci;
    const char *why = NULL;
    if (!certcheck_info(der, len, &ci, &why)) {
        if (!why)
            abort();
        return;
    }
    check_text(ci.subject_cn, sizeof(ci.subject_cn));
    check_text(ci.issuer_cn, sizeof(ci.issuer_cn));
    check_text(ci.aia_url, sizeof(ci.aia_url));
    if (ci.aia_url[0] && strncmp(ci.aia_url, "http://", 7) && strncmp(ci.aia_url, "https://", 8))
        abort();
    if (ci.self_signed && (!ci.self_issued || !ci.ca))
        abort();
    if (!ci.key_type)
        abort();
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static int initialised;
    if (!initialised) {
        wolfSSL_Init();
        initialised = 1;
    }
    size_t n = (size_t)fuzz_byte(&data, &size) << 8;
    n |= fuzz_byte(&data, &size);
    if (n > size)
        n = size;
    // Each part in a buffer of its own exact size, so ASan sees a read past either.
    uint8_t *a = malloc(n ? n : 1), *b = malloc(size - n ? size - n : 1);
    if (!a || !b) {
        free(a);
        free(b);
        return 0;
    }
    memcpy(a, data, n);
    memcpy(b, data + n, size - n);
    size_t blen = size - n;

    info(a, n);
    info(b, blen);
    const char *why = NULL;
    if (!certcheck_link(a, n, b, blen, &why) && !why)
        abort();

    static uint8_t out[CERTCHAIN_FILE_MAX];
    char comment[CERTCHAIN_COMMENT_MAX + 1];    // B's first bytes as the comment's text
    size_t cn = blen < CERTCHAIN_COMMENT_MAX ? blen : CERTCHAIN_COMMENT_MAX;
    memcpy(comment, b, cn);
    comment[cn] = '\0';
    why = NULL;
    size_t got = certchain_append(b, blen, a, n, comment, out, sizeof(out), &why);
    if (got > sizeof(out) || (!got && !why))
        abort();
    free(a);
    free(b);
    return 0;
}
