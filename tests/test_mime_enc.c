// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/proto/mime_enc.c: base64 (RFC 4648's vectors), quoted-printable (line lengths, soft breaks,
// trailing white space, round trips) and header text (RFC 2047 words: their sizes, folding, whole
// characters; display names).

#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>

#include "proto/mime_enc.h"

#include "test.h"

TEST(base64_vectors) {
    static const char *const v[][2] = {
        {"", ""}, {"f", "Zg=="}, {"fo", "Zm8="}, {"foo", "Zm9v"},
        {"foob", "Zm9vYg=="}, {"fooba", "Zm9vYmE="}, {"foobar", "Zm9vYmFy"},
    };
    char out[16];
    for (size_t i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
        size_t n = mime_b64_encode((const uint8_t *)v[i][0], strlen(v[i][0]), out, sizeof(out));
        CHECK_EQ(n, strlen(v[i][1]));
        CHECK(!strcmp(out, v[i][1]));
    }
    CHECK_EQ(mime_b64_encode((const uint8_t *)"foobar", 6, out, 8), 0);    // 8 + NUL won't fit
    CHECK(!strcmp(out, ""));
    CHECK_EQ(mime_b64_encode((const uint8_t *)"foobar", 6, out, 9), 8);
}

// --- quoted-printable ----------------------------------------------------------------------------

static char qp[1 << 16];
static size_t qp_len;

static void collect(void *ctx, const char *s, size_t n) {
    (void)ctx;
    if (qp_len + n < sizeof(qp)) {
        memcpy(qp + qp_len, s, n);
        qp_len += n;
        qp[qp_len] = '\0';
    }
}

// Encode `text` (LF line ends), handed over in pieces of `piece` bytes.
static void qp_encode(const char *text, size_t n, size_t piece) {
    mime_qp_enc_t e;
    mime_qp_enc_init(&e, collect, NULL);
    qp_len = 0;
    qp[0] = '\0';
    size_t i = 0, start = 0;
    while (i < n) {
        if (text[i] == '\n') {
            mime_qp_enc_feed(&e, text + start, i - start, true);
            start = ++i;
            continue;
        }
        if (piece && i - start == piece) {
            mime_qp_enc_feed(&e, text + start, i - start, false);
            start = i;
        }
        i++;
    }
    mime_qp_enc_feed(&e, text + start, n - start, false);
    mime_qp_enc_end(&e);
}

static int hexval(char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

// A reference decoder, strict: only what the encoder may write.
static bool qp_decode(const char *in, size_t n, char *out, size_t *olen) {
    size_t o = 0, col = 0;
    for (size_t i = 0; i < n; i++) {
        char c = in[i];
        if (c == '\r') {
            if (i + 1 >= n || in[i + 1] != '\n')
                return false;
            i++;
            out[o++] = '\n';
            col = 0;
            continue;
        }
        if (++col > MIME_QP_LINE)
            return false;
        if (c == '=') {
            if (i + 2 < n && in[i + 1] == '\r' && in[i + 2] == '\n') {
                i += 2;                     // a soft break
                col = 0;
                continue;
            }
            if (i + 2 >= n || hexval(in[i + 1]) < 0 || hexval(in[i + 2]) < 0)
                return false;
            out[o++] = (char)(hexval(in[i + 1]) * 16 + hexval(in[i + 2]));
            i += 2;
            col += 2;
            if (col > MIME_QP_LINE)
                return false;
            continue;
        }
        if ((c < 33 || c > 126) && c != ' ' && c != '\t')
            return false;
        if ((c == ' ' || c == '\t') && (i + 1 >= n || in[i + 1] == '\r'))
            return false;                   // white space at a line end must be encoded
        out[o++] = c;
    }
    *olen = o;
    return true;
}

static void round_trip(const char *text, size_t n) {
    static char back[1 << 16];
    for (size_t piece = 0; piece < 9; piece++) {
        qp_encode(text, n, piece);
        size_t blen = 0;
        CHECK(qp_decode(qp, qp_len, back, &blen));
        CHECK_EQ(blen, n);
        CHECK(blen == n && !memcmp(back, text, n));
    }
}

TEST(qp_basics) {
    qp_encode("caf\xc3\xa9 = 100%\n", sizeof("caf\xc3\xa9 = 100%\n") - 1, 0);
    CHECK(!strcmp(qp, "caf=C3=A9 =3D 100%\r\n"));
    qp_encode("trailing space \nand tab\t\n", sizeof("trailing space \nand tab\t\n") - 1, 0);
    CHECK(!strcmp(qp, "trailing space=20\r\nand tab=09\r\n"));
    qp_encode("two  spaces", sizeof("two  spaces") - 1, 0);
    CHECK(!strcmp(qp, "two  spaces"));
    qp_encode("ends in space ", sizeof("ends in space ") - 1, 0);
    CHECK(!strcmp(qp, "ends in space=20"));
    qp_encode(".dot\n", sizeof(".dot\n") - 1, 0);     // dot-stuffing is SMTP's, not QP's
    CHECK(!strcmp(qp, ".dot\r\n"));
}

TEST(qp_line_lengths) {
    static char line[400];
    memset(line, 'a', sizeof(line));
    qp_encode(line, sizeof(line), 0);
    for (char *p = qp, *nl; (nl = strstr(p, "\r\n")) || *p; p = nl + 2) {
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        CHECK(len <= MIME_QP_LINE);
        if (!nl)
            break;
    }
    round_trip(line, sizeof(line));
    // An =XX is never cut by a soft break, wherever the line stands.
    for (int k = 60; k < 80; k++) {
        static char mixed[200];
        memset(mixed, 'b', (size_t)k);
        memcpy(mixed + k, "\xc3\xa9\xc3\xa9==", 6);
        round_trip(mixed, (size_t)k + 6);
    }
    static const char text[] = "a line\n\nanother with \t mixed \t\nend \t ";
    round_trip(text, sizeof(text) - 1);
}

// --- header text ---------------------------------------------------------------------------------

static size_t b64_decode(const char *in, size_t n, char *out) {
    static const char a[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    uint32_t v = 0;
    unsigned bits = 0;
    size_t o = 0;
    for (size_t i = 0; i < n && in[i] != '='; i++) {
        const char *p = strchr(a, in[i]);
        if (!p)
            return 0;
        v = v << 6 | (uint32_t)(p - a);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out[o++] = (char)(v >> bits);
        }
    }
    return o;
}

// Check the words: each "=?UTF-8?B?...?=" at most 75, lines (from `col`) at most 78, words
// decoding to whole characters that put together give `text`.
static void words_ok(const char *enc, const char *text, size_t col) {
    static char got[1024];
    size_t g = 0;
    const char *p = enc;
    size_t line = col;
    while (*p) {
        if (!strncmp(p, "\r\n ", 3)) {
            p += 3;
            line = 1;
            continue;
        }
        if (*p == ' ') {
            p++;
            line++;
            continue;
        }
        CHECK(!strncmp(p, "=?UTF-8?B?", 10));
        const char *end = strstr(p + 10, "?=");
        CHECK(end != NULL);
        if (!end)
            return;
        size_t w = (size_t)(end + 2 - p);
        CHECK(w <= 75);
        line += w;
        CHECK(line <= 78);
        size_t k = b64_decode(p + 10, (size_t)(end - p - 10), got + g);
        // A whole character: the word doesn't start with a continuation byte.
        CHECK(k > 0 && ((unsigned char)got[g] & 0xc0) != 0x80);
        g += k;
        p = end + 2;
    }
    got[g] = '\0';
    CHECK(!strcmp(got, text));
}

TEST(rfc2047_words) {
    char out[2048];
    const char *s = "caf\xc3\xa9";
    CHECK(mime_2047_encode(s, strlen(s), 9, out, sizeof(out)) > 0);
    CHECK(!strcmp(out, "=?UTF-8?B?Y2Fmw6k=?="));
    // A long subject of 2- and 3-byte characters folds into words of whole characters.
    char subj[201];
    size_t n = 0;
    while (n + 3 <= 200) {
        memcpy(subj + n, n % 5 ? "\xe2\x82\xac" : "\xc3\xa9x", 3);
        n += 3;
    }
    subj[n] = '\0';
    for (size_t col = 0; col <= MIME_2047_COL_MAX; col++) {
        CHECK(mime_2047_encode(subj, n, col, out, sizeof(out)) > 0);
        words_ok(out, subj, col);
        CHECK(strncmp(out, "\r\n", 2) != 0);         // never starts with a fold
    }
    CHECK_EQ(mime_2047_encode(subj, n, MIME_2047_COL_MAX + 1, out, sizeof(out)), 0);
    char four[] = "\xf0\x9f\x98\x80";                 // a 4-byte character at the last column
    CHECK(mime_2047_encode(four, 4, MIME_2047_COL_MAX, out, sizeof(out)) > 0);
    words_ok(out, four, MIME_2047_COL_MAX);
    CHECK_EQ(mime_2047_encode(subj, n, 9, out, 40), 0);    // doesn't fit
    CHECK(!strcmp(out, ""));
    CHECK(mime_hdr_ascii("Lunch on Friday?", 16));
    CHECK(!mime_hdr_ascii("caf\xc3\xa9", 5));
    CHECK(!mime_hdr_ascii("a\tb", 3));
    CHECK(mime_hdr_plain("a = b ? c", 9));
    CHECK(!mime_hdr_plain("a =?b", 5));
    CHECK(!mime_hdr_plain("caf\xc3\xa9", 5));
}

TEST(display_names) {
    char out[256];
    CHECK(mime_name_encode("Ana Lopez", 9, 4, out, sizeof(out)) == 9);
    CHECK(!strcmp(out, "Ana Lopez"));
    CHECK(mime_name_encode("Dr. Ana (work)", 14, 4, out, sizeof(out)) > 0);
    CHECK(!strcmp(out, "\"Dr. Ana (work)\""));
    CHECK(mime_name_encode("Ana@home", 8, 4, out, sizeof(out)) > 0);
    CHECK(!strcmp(out, "\"Ana@home\""));
    CHECK(mime_name_encode("Jos\xc3\xa9", 5, 4, out, sizeof(out)) > 0);
    CHECK(!strcmp(out, "=?UTF-8?B?Sm9zw6k=?="));
    CHECK(mime_name_encode("=?x?Q?y?=", 9, 4, out, sizeof(out)) > 0);     // a lookalike
    CHECK(!strncmp(out, "=?UTF-8?B?", 10));
    CHECK_EQ(mime_name_encode("", 0, 4, out, sizeof(out)), 0);
    CHECK(!strcmp(out, ""));
}

TEST_MAIN(
    RUN(base64_vectors);
    RUN(qp_basics);
    RUN(qp_line_lengths);
    RUN(rfc2047_words);
    RUN(display_names);
)
