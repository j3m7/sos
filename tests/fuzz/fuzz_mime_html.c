// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/proto/mime_html.c: HTML to text for display, over a stored part, which can hold anything.
// The same input fed whole, a byte at a time and in pieces of a size chosen by the first byte
// must give the same text; and that text is never longer than the input (mime_html.c's bound),
// never holds a control byte other than LF, nor DEL, nor more than one blank line in a row, and
// never starts or ends with a line break.

#include <stdlib.h>
#include <string.h>

#include "fuzz.h"
#include "proto/mime.h"

// Checked in every build (NDEBUG or not).
#define MUST(x) do { if (!(x)) abort(); } while (0)

typedef struct {
    uint8_t *buf;
    size_t n, cap;
} sink_t;

static void sink(void *arg, const uint8_t *bytes, size_t n) {
    sink_t *s = arg;
    MUST(n >= 1);
    MUST(s->n + n <= s->cap);           // the bound: no more than the input
    memcpy(s->buf + s->n, bytes, n);
    s->n += n;
}

static void run(const uint8_t *data, size_t size, size_t piece, sink_t *s) {
    static mime_html_t h;
    s->n = 0;
    mime_html_init(&h);
    for (size_t i = 0; i < size; i += piece)
        mime_html_feed(&h, data + i, size - i < piece ? size - i : piece, sink, s);
    mime_html_end(&h, sink, s);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    // [piece - 1] then the HTML.
    size_t piece = (size_t)fuzz_byte(&data, &size) + 1;
    uint8_t *bufs = malloc(3 * size + 3);
    MUST(bufs);
    sink_t a = {bufs, 0, size}, b = {bufs + size + 1, 0, size}, c = {bufs + 2 * size + 2, 0, size};
    run(data, size, size ? size : 1, &a);
    run(data, size, 1, &b);
    run(data, size, piece, &c);
    MUST(a.n == b.n && a.n == c.n);
    MUST(!memcmp(a.buf, b.buf, a.n) && !memcmp(a.buf, c.buf, a.n));
    MUST(!a.n || (a.buf[0] != '\n' && a.buf[a.n - 1] != '\n'));
    for (size_t i = 0; i < a.n; i++) {
        MUST((a.buf[i] >= 0x20 || a.buf[i] == '\n') && a.buf[i] != 0x7F);
        MUST(i < 2 || a.buf[i] != '\n' || a.buf[i - 1] != '\n' || a.buf[i - 2] != '\n');
    }
    free(bufs);
    return 0;
}
