// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/proto/mime_b64.c: base64 bodies from stored mail, which can hold anything. The input
// decoded in one piece and in pieces of the sizes its first four bytes give (an empty feed among
// them) must come out the same and no longer than 3/4 of it; and the input taken as bytes,
// base64-encoded in lines here, must decode back to itself.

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
    mime_b64_t b;
    mime_b64_init(&b);
    o->n = 0;
    size_t pos = 0;
    for (unsigned i = 0; pos < size; i++) {
        size_t k = pieces ? pieces[i % 4] : size;
        if (k > size - pos)
            k = size - pos;
        mime_b64_feed(&b, data + pos, k, sink, o);
        pos += k;
    }
    mime_b64_end(&b, sink, o);
}

// Base64 in 76-letter CRLF lines; padded unless `bare`.
static size_t encode(const uint8_t *in, size_t n, bool bare, uint8_t *out) {
    static const char abc[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t e = 0;
    for (size_t i = 0; i < n; i += 3) {
        size_t k = n - i < 3 ? n - i : 3;
        unsigned v = (unsigned)in[i] << 16;
        if (k > 1)
            v |= (unsigned)in[i + 1] << 8;
        if (k > 2)
            v |= in[i + 2];
        for (size_t j = 0; j <= k; j++)
            out[e++] = (uint8_t)abc[v >> (18 - 6 * j) & 63u];
        for (size_t j = k + 1; j < 4 && !bare; j++)
            out[e++] = '=';
        if (i % 57 == 54) {
            out[e++] = '\r';
            out[e++] = '\n';
        }
    }
    return e;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    // [4 piece sizes] then the body.
    static out_t a, b;
    static uint8_t enc[IN_MAX];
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
    MUST(a.n * 4 <= size * 3);

    if (size <= IN_MAX / 2) {
        size_t e = encode(data, size, pieces[0] & 1, enc);
        decode(enc, e, pieces, &a);
        MUST(a.n == size && !memcmp(a.b, data, size));
    }
    return 0;
}
