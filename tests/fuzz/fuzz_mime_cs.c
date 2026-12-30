// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/proto/mime_cs.c: text parts in any charset, which can hold anything, through the charset
// step (the charset chosen by the first byte) and the safe step, as a view file gets them. Each
// step, fed in one piece and in pieces of the sizes the next four bytes give (an empty feed
// among them), must give the same output, at most 3 bytes per byte in. The charset step's output
// is valid UTF-8 (which the safe step never lengthens), and valid UTF-8 in a UTF-8 or
// unlabelled part comes out unchanged. The safe step's output, from the charset step's and from
// the raw input, is valid UTF-8 with no control byte but LF and TAB, no CR, no DEL and no C1
// control.

#include <stdlib.h>
#include <string.h>

#include "fuzz.h"
#include "proto/mime.h"

// Checked in every build (NDEBUG or not).
#define MUST(x) do { if (!(x)) abort(); } while (0)

#define IN_MAX 16384

typedef struct {
    uint8_t b[3 * IN_MAX];
    size_t n;
} out_t;

static void sink(void *arg, const uint8_t *bytes, size_t n) {
    out_t *o = arg;
    MUST(n >= 1 && o->n + n <= sizeof(o->b));
    memcpy(o->b + o->n, bytes, n);
    o->n += n;
}

// The charset step (or the safe step when safe), in one piece when pieces is NULL.
static void decode(bool safe, mime_cs_id_t id, const uint8_t *data, size_t size,
                   const uint8_t *pieces, out_t *o) {
    mime_cs_t c;
    mime_safe_t s;
    mime_cs_init(&c, id);
    mime_safe_init(&s);
    o->n = 0;
    size_t pos = 0;
    for (unsigned i = 0; pos < size; i++) {
        size_t k = pieces ? pieces[i % 4] : size;
        if (k > size - pos)
            k = size - pos;
        if (safe)
            mime_safe_feed(&s, data + pos, k, sink, o);
        else
            mime_cs_feed(&c, data + pos, k, sink, o);
        pos += k;
    }
    if (safe)
        mime_safe_end(&s, sink, o);
    else
        mime_cs_end(&c, sink, o);
}

// Written independently of mime_cs.c: shortest form, no surrogates, nothing over U+10FFFF.
static bool valid_utf8(const uint8_t *s, size_t n) {
    static const uint32_t least[4] = {0, 0x80, 0x800, 0x10000};
    size_t i = 0;
    while (i < n) {
        uint8_t c = s[i];
        size_t k;
        uint32_t cp;
        if (c < 0x80) {
            i++;
            continue;
        }
        if ((c & 0xe0) == 0xc0) {
            k = 1;
            cp = c & 0x1fu;
        } else if ((c & 0xf0) == 0xe0) {
            k = 2;
            cp = c & 0x0fu;
        } else if ((c & 0xf8) == 0xf0) {
            k = 3;
            cp = c & 0x07u;
        } else {
            return false;
        }
        if (k >= n - i)
            return false;
        for (size_t j = 1; j <= k; j++) {
            if ((s[i + j] & 0xc0) != 0x80)
                return false;
            cp = cp << 6 | (s[i + j] & 0x3fu);
        }
        if (cp < least[k] || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
            return false;
        i += k + 1;
    }
    return true;
}

static void must_be_safe(const out_t *o) {
    MUST(valid_utf8(o->b, o->n));
    for (size_t i = 0; i < o->n; i++) {
        uint8_t c = o->b[i];
        MUST(c >= 0x20 || c == '\n' || c == '\t');
        MUST(c != 0x7f);
        MUST(!(c == 0xc2 && o->b[i + 1] < 0xa0));   // valid UTF-8: a byte follows C2
    }
}

// Both ways, compared and bounded.
static void both(bool safe, mime_cs_id_t id, const uint8_t *data, size_t size,
                 const uint8_t *pieces, out_t *a, out_t *b) {
    decode(safe, id, data, size, NULL, a);
    decode(safe, id, data, size, pieces, b);
    MUST(a->n == b->n && !memcmp(a->b, b->b, a->n));
    MUST(a->n <= 3 * size);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    // [charset][4 piece sizes] then the text.
    static out_t cs, tmp, safe;
    mime_cs_id_t id = (mime_cs_id_t)(fuzz_byte(&data, &size) % (MIME_CS_UNKNOWN + 1));
    uint8_t pieces[4];
    for (int i = 0; i < 4; i++)
        pieces[i] = fuzz_byte(&data, &size);
    if (!pieces[0] && !pieces[1] && !pieces[2] && !pieces[3])
        pieces[0] = 1;
    if (size > IN_MAX)
        size = IN_MAX;

    both(false, id, data, size, pieces, &cs, &tmp);
    MUST(valid_utf8(cs.b, cs.n));
    if ((id == MIME_CS_UTF8 || id == MIME_CS_NONE) && valid_utf8(data, size))
        MUST(cs.n == size && !memcmp(cs.b, data, size));

    both(true, id, cs.b, cs.n, pieces, &safe, &tmp);
    must_be_safe(&safe);
    MUST(safe.n <= cs.n);                           // valid UTF-8 in: nothing grows
    both(true, id, data, size, pieces, &safe, &tmp);
    must_be_safe(&safe);
    return 0;
}
