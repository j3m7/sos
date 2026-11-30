// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What the board sends, read back by what it reads with: phase 4b's encoders (src/mail/mime_enc.c)
// against phase 3a's decoders (src/mail/mime_*.c). Input: [col][piece seed][text...]. abort()
// unless:
// - base64: mime_b64_encode() then mime_b64_* (fed in 1-7 byte pieces) gives exactly the text;
// - quoted-printable: the text's LF-separated lines through mime_qp_enc_* then mime_qp_* (in
//   pieces) give exactly the text with each LF as CRLF (the encoder's line end);
// - RFC 2047: for text that is whole UTF-8 characters, mime_2047_encode() from column `col`
//   then mime_hdr_decode() gives the text as the safe step shows it (controls '.', CR LF and
//   tabs as blanks): the words never split a character and decode as one run;
// - a display name (no '"' or '\', as the draft parser lets through) through mime_name_encode()
//   then mime_hdr_decode() gives it the same way, quotes taken off a quoted form.
// fuzz_mime_enc checks the encoders' own output form with a decoder of its own; this one holds
// them to the decoders mail is read with.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mail/mime.h"
#include "mail/mime_enc.h"

#include "fuzz.h"

#define FAIL(why)                                                                         \
    do {                                                                                  \
        fprintf(stderr, "fuzz_mime_roundtrip: %s (line %d)\n", why, __LINE__);           \
        abort();                                                                          \
    } while (0)

#define TEXT_MAX 2048

static size_t piece_seed;

static size_t next_piece(void) {
    piece_seed = piece_seed * 1103515245u + 12345u;
    return 1 + (piece_seed >> 16) % 7;
}

typedef struct {
    uint8_t *b;
    size_t len, cap;
} buf_t;

static void collect(void *arg, const uint8_t *b, size_t n) {
    buf_t *o = arg;
    if (n > o->cap - o->len)
        FAIL("a decoder wrote more than its room");
    memcpy(o->b + o->len, b, n);
    o->len += n;
}

static void collect_enc(void *ctx, const char *s, size_t n) {
    collect(ctx, (const uint8_t *)s, n);
}

static bool valid_utf8(const uint8_t *s, size_t n) {
    for (size_t i = 0; i < n;) {
        uint8_t c = s[i];
        size_t len = c < 0x80 ? 1 : c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : c >= 0xc2 ? 2 : 0;
        if (!len || c > 0xf4 || i + len > n)
            return false;
        uint32_t cp = len == 1 ? c : (uint32_t)(c & (0x7f >> len));
        for (size_t k = 1; k < len; k++) {
            if ((s[i + k] & 0xc0) != 0x80)
                return false;
            cp = cp << 6 | (s[i + k] & 0x3f);
        }
        static const uint32_t min[] = {0, 0, 0x80, 0x800, 0x10000};
        if (cp < min[len] || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
            return false;
        i += len;
    }
    return true;
}

// The text as mime_hdr_decode() shows it: through the safe step, then line breaks and tabs as
// blanks.
static size_t as_shown(const uint8_t *s, size_t n, uint8_t *out, size_t cap) {
    buf_t o = {out, 0, cap};
    mime_safe_t sf;
    mime_safe_init(&sf);
    mime_safe_feed(&sf, s, n, collect, &o);
    mime_safe_end(&sf, collect, &o);
    for (size_t i = 0; i < o.len; i++)
        if (out[i] == '\n' || out[i] == '\t')
            out[i] = ' ';
    return o.len;
}

static void check_b64(const uint8_t *t, size_t n) {
    static char enc[MIME_B64_LEN(TEXT_MAX) + 1];
    static uint8_t back[TEXT_MAX];
    size_t k = mime_b64_encode(t, n, enc, sizeof(enc));
    if (k != MIME_B64_LEN(n))
        FAIL("mime_b64_encode() length");
    buf_t o = {back, 0, sizeof(back)};
    mime_b64_t d;
    mime_b64_init(&d);
    for (size_t at = 0; at < k;) {
        size_t p = next_piece();
        if (p > k - at)
            p = k - at;
        mime_b64_feed(&d, (const uint8_t *)enc + at, p, collect, &o);
        at += p;
    }
    mime_b64_end(&d, collect, &o);
    if (o.len != n || memcmp(back, t, n) != 0)
        FAIL("base64 doesn't come back as it went");
}

static void check_qp(const uint8_t *t, size_t n) {
    static uint8_t enc[TEXT_MAX * 4 + 64], back[TEXT_MAX * 2], want[TEXT_MAX * 2];
    buf_t e = {enc, 0, sizeof(enc)};
    mime_qp_enc_t q;
    mime_qp_enc_init(&q, collect_enc, &e);
    size_t start = 0, wn = 0;
    for (size_t i = 0; i <= n; i++) {
        if (i < n && t[i] != '\n')
            continue;
        mime_qp_enc_feed(&q, (const char *)t + start, i - start, i < n);
        memcpy(want + wn, t + start, i - start);
        wn += i - start;
        if (i < n) {
            want[wn++] = '\r';
            want[wn++] = '\n';
        }
        start = i + 1;
    }
    mime_qp_enc_end(&q);
    buf_t o = {back, 0, sizeof(back)};
    mime_qp_t d;
    mime_qp_init(&d);
    for (size_t at = 0; at < e.len;) {
        size_t p = next_piece();
        if (p > e.len - at)
            p = e.len - at;
        mime_qp_feed(&d, enc + at, p, collect, &o);
        at += p;
    }
    mime_qp_end(&d, collect, &o);
    if (o.len != wn || memcmp(back, want, wn) != 0)
        FAIL("quoted-printable doesn't come back as it went (LF as CRLF)");
}

static void check_2047(const uint8_t *t, size_t n, size_t col) {
    static char enc[TEXT_MAX * 3 + 256], back[TEXT_MAX * 3 + 16];
    static uint8_t want[TEXT_MAX * 3 + 16];
    size_t k = mime_2047_encode((const char *)t, n, col, enc, sizeof(enc));
    if (n && !k)
        FAIL("mime_2047_encode() refused text that fits");
    size_t got = mime_hdr_decode(enc, back, sizeof(back));
    size_t wn = as_shown(t, n, want, sizeof(want));
    if (got != wn || memcmp(back, want, wn) != 0) {
        fprintf(stderr, "  encoded: %s\n  decoded: %s\n", enc, back);
        FAIL("RFC 2047 words don't decode to the text");
    }
}

static void check_name(const uint8_t *t, size_t n, size_t col) {
    if (memchr(t, '"', n) || memchr(t, '\\', n))
        return;                             // the draft parser refuses these in names
    if (getenv("FMR_SKIP_LOOKS_ENCODED") && memmem(t, n, "=?", 2))
        return;                             // TEMPORARY: reported to Email Support
    static char enc[TEXT_MAX * 3 + 256], back[TEXT_MAX * 3 + 16];
    static uint8_t want[TEXT_MAX * 3 + 16];
    size_t k = mime_name_encode((const char *)t, n, col, enc, sizeof(enc));
    if (n && !k)
        FAIL("mime_name_encode() refused a name that fits");
    if (memchr(enc, '\r', k) && !strstr(enc, "=?"))
        FAIL("a name with a line break outside encoded words");
    size_t got = mime_hdr_decode(enc, back, sizeof(back));
    char *b = back;
    if (k >= 2 && enc[0] == '"' && enc[k - 1] == '"' && got >= 2 && back[0] == '"' &&
        back[got - 1] == '"') {
        b = back + 1;                       // the quoted form shows its quotes: take them off
        got -= 2;
    }
    size_t wn = as_shown(t, n, want, sizeof(want));
    if (got != wn || memcmp(b, want, wn) != 0) {
        fprintf(stderr, "  encoded: %s\n  decoded: %s\n", enc, back);
        FAIL("a display name doesn't decode to itself");
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    size_t col = fuzz_byte(&data, &size) % 40;
    piece_seed = fuzz_byte(&data, &size);
    size_t n = size > TEXT_MAX ? TEXT_MAX : size;
    check_b64(data, n);
    check_qp(data, n);
    if (valid_utf8(data, n)) {
        check_2047(data, n, col);
        check_name(data, n, col);
    }
    return 0;
}
