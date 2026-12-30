// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/proto/mime_enc.c with any bytes. Input: [piece size][col][text...]. Checked:
//   - quoted-printable, the text's LF-separated lines fed in pieces of that size: the output is
//     printable ASCII and CRLF, lines of at most 76, no space or tab before a line end, an =XX
//     never cut, and it decodes back to exactly the text;
//   - RFC 2047, when the text is whole UTF-8 characters: words of at most 75, lines of at most
//     78 from `col`, each word whole characters, together the text; a display name as it is
//     or quoted (never holding CR or LF) when plain, as words otherwise.

#include <stdlib.h>
#include <string.h>

#include "proto/mime_enc.h"

#include "fuzz.h"

static char out[1 << 18];
static size_t out_len;

static void collect(void *ctx, const char *s, size_t n) {
    (void)ctx;
    if (out_len + n > sizeof(out))
        abort();
    memcpy(out + out_len, s, n);
    out_len += n;
}

static int hexval(char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static void qp(const uint8_t *text, size_t n, size_t piece) {
    static char back[1 << 16];
    mime_qp_enc_t e;
    mime_qp_enc_init(&e, collect, NULL);
    out_len = 0;
    size_t i = 0, start = 0;
    for (; i < n; i++) {
        if (text[i] == '\n') {
            mime_qp_enc_feed(&e, (const char *)text + start, i - start, true);
            start = i + 1;
        } else if (i - start == piece) {
            mime_qp_enc_feed(&e, (const char *)text + start, i - start, false);
            start = i;
        }
    }
    mime_qp_enc_feed(&e, (const char *)text + start, n - start, false);
    mime_qp_enc_end(&e);
    size_t o = 0, col = 0;
    for (size_t k = 0; k < out_len; k++) {
        char c = out[k];
        if (c == '\r') {
            if (k + 1 >= out_len || out[k + 1] != '\n' || (k && (out[k - 1] == ' ' || out[k - 1] == '\t')))
                abort();
            back[o++] = '\n';
            k++;
            col = 0;
            continue;
        }
        if (c == '=') {
            if (k + 2 < out_len && out[k + 1] == '\r' && out[k + 2] == '\n') {
                if (++col > MIME_QP_LINE)
                    abort();
                k += 2;
                col = 0;
                continue;
            }
            if (k + 2 >= out_len || hexval(out[k + 1]) < 0 || hexval(out[k + 2]) < 0)
                abort();                    // a cut or broken =XX
            back[o++] = (char)(hexval(out[k + 1]) * 16 + hexval(out[k + 2]));
            k += 2;
            col += 3;
        } else {
            if ((c < 33 || c > 126) && c != ' ' && c != '\t')
                abort();
            back[o++] = c;
            col++;
        }
        if (col > MIME_QP_LINE)
            abort();
    }
    if (out_len && (out[out_len - 1] == ' ' || out[out_len - 1] == '\t'))
        abort();
    if (o != n || memcmp(back, text, n))
        abort();
}

static bool whole_utf8(const uint8_t *s, size_t n) {
    for (size_t i = 0; i < n;) {
        uint8_t c = s[i];
        size_t k = c < 0x80 ? 1 : c >= 0xc2 && c <= 0xdf ? 2 : c >= 0xe0 && c <= 0xef ? 3
                 : c >= 0xf0 && c <= 0xf4 ? 4 : 0;
        if (!k || i + k > n)
            return false;
        for (size_t j = 1; j < k; j++)
            if ((s[i + j] & 0xc0) != 0x80)
                return false;
        i += k;
    }
    return true;
}

static size_t b64_decode(const char *in, size_t n, char *o) {
    static const char a[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    uint32_t v = 0;
    unsigned bits = 0;
    size_t k = 0;
    for (size_t i = 0; i < n && in[i] != '='; i++) {
        const char *p = strchr(a, in[i]);
        if (!p || !*p)
            abort();
        v = v << 6 | (uint32_t)(p - a);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            o[k++] = (char)(v >> bits);
        }
    }
    return k;
}

static void words(const uint8_t *text, size_t n, size_t col) {
    static char enc[8192], got[2048];
    if (n > 1024 || !whole_utf8(text, n) || !n)
        return;
    size_t len = mime_2047_encode((const char *)text, n, col, enc, sizeof(enc));
    if (!len)
        return;                             // a column with no room for even one character
    size_t g = 0, line = col;
    const char *p = enc;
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
        if (strncmp(p, "=?UTF-8?B?", 10))
            abort();
        const char *end = strstr(p + 10, "?=");
        if (!end || end + 2 - p > 75 || (line += (size_t)(end + 2 - p)) > 78)
            abort();
        size_t k = b64_decode(p + 10, (size_t)(end - p - 10), got + g);
        if (!k || ((unsigned char)got[g] & 0xc0) == 0x80)
            abort();
        g += k;
        p = end + 2;
    }
    if (g != n || memcmp(got, text, n))
        abort();
    len = mime_name_encode((const char *)text, n, col, enc, sizeof(enc));
    // A name that goes as it is (or quoted) is one piece; only words may fold (a lookalike
    // "=?" goes as words too, #461 review).
    if (len && (memchr(enc, '\0', len) || (mime_hdr_plain((const char *)text, n) &&
                                           (strchr(enc, '\r') || strchr(enc, '\n')))))
        abort();
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    size_t piece = 1 + fuzz_byte(&data, &size) % 80;
    size_t col = fuzz_byte(&data, &size) % 70;
    if (size > 1 << 15)
        return 0;
    qp(data, size, piece);
    words(data, size, col);
    return 0;
}
