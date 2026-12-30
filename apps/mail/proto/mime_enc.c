// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// MIME encoders (see mime_enc.h).

#include "proto/mime_enc.h"

#include <string.h>

static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

size_t mime_b64_encode(const uint8_t *in, size_t n, char *out, size_t cap) {
    if (cap == 0)
        return 0;
    if (n > (SIZE_MAX - 3) / 4 * 3 || MIME_B64_LEN(n) >= cap) {
        out[0] = '\0';
        return 0;
    }
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16;
        if (i + 1 < n)
            v |= (uint32_t)in[i + 1] << 8;
        if (i + 2 < n)
            v |= in[i + 2];
        out[o++] = b64[v >> 18 & 63];
        out[o++] = b64[v >> 12 & 63];
        out[o++] = i + 1 < n ? b64[v >> 6 & 63] : '=';
        out[o++] = i + 2 < n ? b64[v & 63] : '=';
    }
    out[o] = '\0';
    return o;
}

// --- quoted-printable ----------------------------------------------------------------------------

static const char hex[] = "0123456789ABCDEF";

void mime_qp_enc_init(mime_qp_enc_t *e, mime_out_fn out, void *ctx) {
    e->out = out;
    e->ctx = ctx;
    e->col = 0;
    e->ws = 0;
}

// One encoded character (1 or 3 bytes), after a soft break if the line would pass 75 (76 with
// the break's '=').
static void qp_token(mime_qp_enc_t *e, const char *t, unsigned k) {
    if (e->col + k > MIME_QP_LINE - 1) {
        e->out(e->ctx, "=\r\n", 3);
        e->col = 0;
    }
    e->out(e->ctx, t, k);
    e->col += k;
}

static void qp_encoded(mime_qp_enc_t *e, uint8_t c) {
    char t[3] = {'=', hex[c >> 4], hex[c & 15]};
    qp_token(e, t, 3);
}

void mime_qp_enc_feed(mime_qp_enc_t *e, const char *s, size_t n, bool eol) {
    for (size_t i = 0; i < n; i++) {
        uint8_t c = (uint8_t)s[i];
        if (e->ws) {                        // not at a line end after all: as it is
            char w = e->ws;
            e->ws = 0;
            qp_token(e, &w, 1);
        }
        if (c == ' ' || c == '\t') {
            e->ws = (char)c;
            continue;
        }
        if (c >= 33 && c <= 126 && c != '=') {
            char t = (char)c;
            qp_token(e, &t, 1);
        } else {
            qp_encoded(e, c);
        }
    }
    if (eol) {
        if (e->ws) {
            qp_encoded(e, (uint8_t)e->ws);
            e->ws = 0;
        }
        e->out(e->ctx, "\r\n", 2);
        e->col = 0;
    }
}

void mime_qp_enc_end(mime_qp_enc_t *e) {
    if (e->ws) {
        qp_encoded(e, (uint8_t)e->ws);
        e->ws = 0;
    }
}

// --- header text ---------------------------------------------------------------------------------

bool mime_hdr_ascii(const char *s, size_t n) {
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)s[i] < 0x20 || (unsigned char)s[i] > 0x7e)
            return false;
    return true;
}

bool mime_hdr_plain(const char *s, size_t n) {
    for (size_t i = 0; i + 1 < n; i++)
        if (s[i] == '=' && s[i + 1] == '?')
            return false;
    return mime_hdr_ascii(s, n);
}

typedef struct {
    char *out;
    size_t cap, len;
    bool full;
} buf_t;

static void put(buf_t *b, const char *s, size_t n) {
    if (b->full || n >= b->cap - b->len) {
        b->full = true;
        return;
    }
    memcpy(b->out + b->len, s, n);
    b->len += n;
    b->out[b->len] = '\0';
}

#define WORD_RAW_MAX 45                 // 60 base64 characters: a word of 72 with its 12

size_t mime_2047_encode(const char *s, size_t n, size_t col, char *out, size_t cap) {
    if (cap == 0)
        return 0;
    out[0] = '\0';
    if (col > MIME_2047_COL_MAX)
        return 0;
    buf_t b = {out, cap, 0, false};
    size_t i = 0;
    while (i < n) {
        // As many whole characters as fit this line (78) and a word (75).
        size_t room = col + 12 < 78 ? ((78 - col - 12) / 4) * 3 : 0;
        if (room > WORD_RAW_MAX)
            room = WORD_RAW_MAX;
        size_t k = n - i < room ? n - i : room;
        while (k && i + k < n && ((unsigned char)s[i + k] & 0xc0) == 0x80)
            k--;                            // never cut a character
        if (k == 0) {                       // can't be: col <= 58 leaves room for 6 bytes
            out[0] = '\0';
            return 0;
        }
        char word[MIME_B64_LEN(WORD_RAW_MAX) + 1];
        size_t w = mime_b64_encode((const uint8_t *)s + i, k, word, sizeof(word));
        if (i)
            put(&b, " ", 1);
        put(&b, "=?UTF-8?B?", 10);
        put(&b, word, w);
        put(&b, "?=", 2);
        col += (i ? 13u : 12u) + w;               // the space before a later word, and 12
        i += k;
        if (i < n) {
            put(&b, "\r\n", 2);             // fold: the space before the next word follows
            col = 0;
        }
    }
    if (b.full) {
        out[0] = '\0';
        return 0;
    }
    return b.len;
}

static bool atom_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           (c && strchr("!#$%&'*+-/=?^_`{|}~ ", c) != NULL);
}

size_t mime_name_encode(const char *s, size_t n, size_t col, char *out, size_t cap) {
    if (cap == 0)
        return 0;
    out[0] = '\0';
    if (!mime_hdr_plain(s, n))
        return mime_2047_encode(s, n, col, out, cap);
    buf_t b = {out, cap, 0, false};
    bool atoms = true;
    for (size_t i = 0; i < n && atoms; i++)
        atoms = atom_char(s[i]);
    if (!atoms)
        put(&b, "\"", 1);
    put(&b, s, n);
    if (!atoms)
        put(&b, "\"", 1);
    if (b.full) {
        out[0] = '\0';
        return 0;
    }
    return b.len;
}
