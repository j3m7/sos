// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/proto/mime_qp.c: quoted-printable bodies from stored mail, which can hold anything. The
// input decoded in one piece and in pieces of the sizes its first four bytes give (an empty feed
// among them) must come out the same, never longer than it went in, and as itself when it holds
// no "=".

#include <stdlib.h>
#include <string.h>

#include "fuzz.h"
#include "proto/mime.h"

// Checked in every build (NDEBUG or not).
#define MUST(x) do { if (!(x)) abort(); } while (0)

#define IN_MAX 16384

typedef struct {
    uint8_t b[IN_MAX];
    size_t n;
} out_t;

static void sink(void *arg, const uint8_t *bytes, size_t n) {
    out_t *o = arg;
    MUST(n >= 1 && o->n + n <= sizeof(o->b));
    memcpy(o->b + o->n, bytes, n);
    o->n += n;
}

// In one piece when pieces is NULL.
static void decode(const uint8_t *data, size_t size, const uint8_t *pieces, out_t *o) {
    mime_qp_t q;
    mime_qp_init(&q);
    o->n = 0;
    size_t pos = 0;
    for (unsigned i = 0; pos < size; i++) {
        size_t k = pieces ? pieces[i % 4] : size;
        if (k > size - pos)
            k = size - pos;
        mime_qp_feed(&q, data + pos, k, sink, o);
        pos += k;
    }
    mime_qp_end(&q, sink, o);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    // [4 piece sizes] then the body.
    static out_t a, b;
    uint8_t pieces[4];
    for (int i = 0; i < 4; i++)
        pieces[i] = fuzz_byte(&data, &size);
    if (!pieces[0] && !pieces[1] && !pieces[2] && !pieces[3])
        pieces[0] = 1;
    if (size > IN_MAX)
        size = IN_MAX;
    decode(data, size, NULL, &a);
    decode(data, size, pieces, &b);
    MUST(a.n == b.n && !memcmp(a.b, b.b, a.n));
    MUST(a.n <= size);
    if (!memchr(data, '=', size))
        MUST(a.n == size && !memcmp(a.b, data, size));
    return 0;
}
