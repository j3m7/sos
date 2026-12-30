// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/proto/smtp_reply.c with any bytes. Input: [piece size][bytes...]. The same bytes are fed
// whole and in pieces of that size; checked: the same replies (codes and first-line texts) and
// the same failure either way, the texts printable, and the parser never using bytes past a
// completed reply or a failure.

#include <stdlib.h>
#include <string.h>

#include "proto/smtp_reply.h"

#include "fuzz.h"

typedef struct {
    unsigned codes[256];
    char texts[256][SMTP_TEXT_MAX + 1];
    unsigned n;
    bool failed;
} seen_t;

static bool printable(const char *s) {
    for (; *s; s++)
        if (*s < ' ' || *s > '~')
            return false;
    return true;
}

static void on_line(void *ctx, unsigned code, const char *text, bool last) {
    (void)ctx;
    (void)last;
    if (code < 200 || code > 599 || !printable(text))
        abort();
}

static void run(const uint8_t *data, size_t size, size_t piece, seen_t *out) {
    static smtp_reply_t r;
    smtp_reply_init(&r, on_line, NULL);
    memset(out, 0, sizeof(*out));
    size_t i = 0;
    while (i < size && !r.failed) {
        size_t k = size - i < piece ? size - i : piece;
        size_t used = smtp_reply_feed(&r, (const char *)data + i, k);
        if (used > k)
            abort();
        i += used;
        unsigned code = smtp_reply_take(&r);
        if (code && out->n < 256) {
            if (!printable(r.text))
                abort();
            out->codes[out->n] = code;
            memcpy(out->texts[out->n], r.text, sizeof(r.text));
            out->n++;
        } else if (!code && used < k && !r.failed) {
            abort();                        // stopped early without a reply or a failure
        }
    }
    out->failed = r.failed;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    size_t piece = 1 + fuzz_byte(&data, &size) % 32;
    static seen_t whole, cut;
    run(data, size, size ? size : 1, &whole);
    run(data, size, piece, &cut);
    if (whole.n != cut.n || whole.failed != cut.failed)
        abort();
    for (unsigned i = 0; i < whole.n; i++)
        if (whole.codes[i] != cut.codes[i] || strcmp(whole.texts[i], cut.texts[i]))
            abort();
    return 0;
}
