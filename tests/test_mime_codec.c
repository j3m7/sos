// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/proto/mime_qp.c, mime_b64.c, mime_cs.c: quoted-printable, base64, charsets and the safe
// step. Every vector is decoded in pieces of every size from 1 byte to the whole (with empty
// feeds between them), and must come out the same each time.

#include <stdio.h>
#include <string.h>

#include "proto/mime.h"

#include "test.h"

enum { QP, B64, CS, SAFE };

typedef struct {
    uint8_t b[4096];
    size_t n;
    bool overflow, empty_call;
} buf_t;

static void sink(void *arg, const uint8_t *bytes, size_t n) {
    buf_t *b = arg;
    if (!n)
        b->empty_call = true;
    if (b->n + n > sizeof(b->b)) {
        b->overflow = true;
        return;
    }
    memcpy(b->b + b->n, bytes, n);
    b->n += n;
}

// Decode in pieces of `piece` bytes, an empty feed after each.
static void decode(int kind, mime_cs_id_t id, const uint8_t *in, size_t n, size_t piece,
                   buf_t *out) {
    mime_qp_t q;
    mime_b64_t b;
    mime_cs_t c;
    mime_safe_t s;
    memset(out, 0, sizeof(*out));
    mime_qp_init(&q);
    mime_b64_init(&b);
    mime_cs_init(&c, id);
    mime_safe_init(&s);
    for (size_t pos = 0; pos < n || pos == 0; pos += piece) {
        size_t k = n - pos < piece ? n - pos : piece;
        for (int empty = 0; empty < 2; empty++) {
            const uint8_t *p = in + pos;
            size_t m = empty ? 0 : k;
            if (kind == QP)
                mime_qp_feed(&q, p, m, sink, out);
            else if (kind == B64)
                mime_b64_feed(&b, p, m, sink, out);
            else if (kind == CS)
                mime_cs_feed(&c, p, m, sink, out);
            else
                mime_safe_feed(&s, p, m, sink, out);
        }
        if (!n)
            break;
    }
    if (kind == QP)
        mime_qp_end(&q, sink, out);
    else if (kind == B64)
        mime_b64_end(&b, sink, out);
    else if (kind == CS)
        mime_cs_end(&c, sink, out);
    else
        mime_safe_end(&s, sink, out);
}

static void check_dec(int line, int kind, mime_cs_id_t id, const void *in, size_t n,
                      const void *want, size_t wn) {
    static buf_t out;
    size_t last = n ? n : 1;
    for (size_t piece = 1; piece <= last; piece++) {
        decode(kind, id, in, n, piece, &out);
        bool ok = !out.overflow && !out.empty_call && out.n == wn && !memcmp(out.b, want, wn);
        CHECK(ok);
        if (!ok) {
            fprintf(stderr, "  line %d, pieces of %zu: got %zu bytes:", line, piece, out.n);
            for (size_t i = 0; i < out.n && i < 64; i++)
                fprintf(stderr, " %02x", out.b[i]);
            fprintf(stderr, "\n");
            return;
        }
    }
}

// String literals in and out (their NULs counted).
#define DEC(kind, id, in, want) \
    check_dec(__LINE__, kind, id, in, sizeof(in) - 1, want, sizeof(want) - 1)

#define FFFD "\xef\xbf\xbd"

TEST(qp_plain_and_escapes) {
    DEC(QP, 0, "", "");
    DEC(QP, 0, "abc", "abc");
    DEC(QP, 0, "=41=42=4a=4A", "ABJJ");
    DEC(QP, 0, "caf=C3=A9", "caf\xc3\xa9");
    DEC(QP, 0, "a\0=00b", "a\0\0b");
    DEC(QP, 0, "x=3D=3d", "x==");
    // RFC 2045 §6.7's example of soft breaks.
    DEC(QP, 0, "Now's the time =\r\nfor all folk to come=\r\n to the aid of their country.",
        "Now's the time for all folk to come to the aid of their country.");
}

TEST(qp_soft_breaks) {
    DEC(QP, 0, "a=\r\nb", "ab");
    DEC(QP, 0, "a=\nb", "ab");
    DEC(QP, 0, "a= \t\r\nb", "ab");
    DEC(QP, 0, "a= \t\nb", "ab");
    DEC(QP, 0, "a=\r\n", "a");
    DEC(QP, 0, "=\r\n=\n=41", "A");
    DEC(QP, 0, "a\r\nb\n", "a\r\nb\n");                 // hard breaks pass
    // 16 blanks still wait for the line break; a 17th gives up and passes.
    DEC(QP, 0, "=                \n", "");
    DEC(QP, 0, "= \t \t \t \t \t \t \t \t\r\n", "");
    DEC(QP, 0, "=                 \n", "=                 \n");
    DEC(QP, 0, "=\t\t\t\t\t\t\t\t\t\t\t\t\t\t\t\t\tx", "=\t\t\t\t\t\t\t\t\t\t\t\t\t\t\t\t\tx");
}

TEST(qp_bad_sequences) {
    DEC(QP, 0, "=G1", "=G1");
    DEC(QP, 0, "=4G", "=4G");
    DEC(QP, 0, "==41", "=A");
    DEC(QP, 0, "=4=41", "=4A");
    DEC(QP, 0, "= x", "= x");
    DEC(QP, 0, "= 41", "= 41");                         // blanks then hex: not an escape
    DEC(QP, 0, "= =41", "= A");
    DEC(QP, 0, "= \t\tx", "= \t\tx");
    DEC(QP, 0, "=\rx", "=\rx");
    DEC(QP, 0, "= \t\r=41", "= \t\rA");
    DEC(QP, 0, "=\r\r\n", "=\r\r\n");
    // Held at the very end of input: written as it came.
    DEC(QP, 0, "a=", "a=");
    DEC(QP, 0, "a=4", "a=4");
    DEC(QP, 0, "a= \t", "a= \t");
    DEC(QP, 0, "a=\t \r", "a=\t \r");
}

TEST(qp_long) {
    // Longer than the decoder's output run, escapes and plain bytes mixed.
    char in[1200], want[400];
    size_t n = 0, w = 0;
    for (int i = 0; i < 300; i++) {
        if (i % 3) {
            n += (size_t)snprintf(in + n, sizeof(in) - n, "=%02X", (unsigned)i & 0xffu);
        } else {
            in[n++] = 'x';
            in[n] = '\0';
        }
        want[w++] = i % 3 ? (char)(i & 0xff) : 'x';
    }
    check_dec(__LINE__, QP, 0, in, n, want, w);
}

TEST(b64_basic) {
    DEC(B64, 0, "", "");
    DEC(B64, 0, "TWFu", "Man");
    DEC(B64, 0, "TWE=", "Ma");
    DEC(B64, 0, "TQ==", "M");
    // RFC 4648 §10.
    DEC(B64, 0, "Zg==", "f");
    DEC(B64, 0, "Zm8=", "fo");
    DEC(B64, 0, "Zm9v", "foo");
    DEC(B64, 0, "Zm9vYg==", "foob");
    DEC(B64, 0, "Zm9vYmE=", "fooba");
    DEC(B64, 0, "Zm9vYmFy", "foobar");
    DEC(B64, 0, "AP8A/w==", "\0\xff\0\xff");
    DEC(B64, 0, "+/+/", "\xfb\xff\xbf");
}

TEST(b64_degraded) {
    DEC(B64, 0, "TWFu\r\nTWFu\r\n", "ManMan");
    DEC(B64, 0, "T W\tF*u!", "Man");                    // junk skipped
    DEC(B64, 0, "-_TWFu", "Man");                       // base64url's letters are junk here
    DEC(B64, 0, "TWE", "Ma");                           // no padding
    DEC(B64, 0, "TQ", "M");
    DEC(B64, 0, "T", "");                               // a truncated last quantum
    DEC(B64, 0, "TWFuT", "Man");
    DEC(B64, 0, "TQ==TWFu", "M");                       // "=" ends the data
    DEC(B64, 0, "TWE=TWFu", "Ma");
    DEC(B64, 0, "=TWFu", "");
    DEC(B64, 0, "TWFu=", "Man");
    DEC(B64, 0, "T=WFu", "");
    DEC(B64, 0, "TR==", "M");                           // left-over bits dropped
}

// Base64 of every byte value, in 76-letter lines, back to the bytes.
TEST(b64_all_bytes) {
    static const char abc[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    uint8_t raw[256];
    char enc[400];
    size_t e = 0, line = 0;
    for (int i = 0; i < 256; i++)
        raw[i] = (uint8_t)(255 - i);
    for (size_t i = 0; i < sizeof(raw); i += 3) {
        unsigned v = (unsigned)raw[i] << 16;
        size_t k = sizeof(raw) - i < 3 ? sizeof(raw) - i : 3;
        if (k > 1)
            v |= (unsigned)raw[i + 1] << 8;
        if (k > 2)
            v |= raw[i + 2];
        for (size_t j = 0; j < 4; j++)
            enc[e++] = j <= k ? abc[v >> (18 - 6 * j) & 63u] : '=';
        if (++line % 19 == 0) {
            enc[e++] = '\r';
            enc[e++] = '\n';
        }
    }
    check_dec(__LINE__, B64, 0, enc, e, raw, sizeof(raw));
}

// The expected code point of every byte: Windows-1252 and ISO-8859-15, made with Python 3:
//   [ord(bytes([b]).decode(name, errors="replace")) for b in range(256)]
// for name in "cp1252" and "iso8859_15" (cp1252's five undefined bytes come out U+FFFD).
static const uint16_t cp1252_want[256] = {
    0x0000, 0x0001, 0x0002, 0x0003, 0x0004, 0x0005, 0x0006, 0x0007,
    0x0008, 0x0009, 0x000a, 0x000b, 0x000c, 0x000d, 0x000e, 0x000f,
    0x0010, 0x0011, 0x0012, 0x0013, 0x0014, 0x0015, 0x0016, 0x0017,
    0x0018, 0x0019, 0x001a, 0x001b, 0x001c, 0x001d, 0x001e, 0x001f,
    0x0020, 0x0021, 0x0022, 0x0023, 0x0024, 0x0025, 0x0026, 0x0027,
    0x0028, 0x0029, 0x002a, 0x002b, 0x002c, 0x002d, 0x002e, 0x002f,
    0x0030, 0x0031, 0x0032, 0x0033, 0x0034, 0x0035, 0x0036, 0x0037,
    0x0038, 0x0039, 0x003a, 0x003b, 0x003c, 0x003d, 0x003e, 0x003f,
    0x0040, 0x0041, 0x0042, 0x0043, 0x0044, 0x0045, 0x0046, 0x0047,
    0x0048, 0x0049, 0x004a, 0x004b, 0x004c, 0x004d, 0x004e, 0x004f,
    0x0050, 0x0051, 0x0052, 0x0053, 0x0054, 0x0055, 0x0056, 0x0057,
    0x0058, 0x0059, 0x005a, 0x005b, 0x005c, 0x005d, 0x005e, 0x005f,
    0x0060, 0x0061, 0x0062, 0x0063, 0x0064, 0x0065, 0x0066, 0x0067,
    0x0068, 0x0069, 0x006a, 0x006b, 0x006c, 0x006d, 0x006e, 0x006f,
    0x0070, 0x0071, 0x0072, 0x0073, 0x0074, 0x0075, 0x0076, 0x0077,
    0x0078, 0x0079, 0x007a, 0x007b, 0x007c, 0x007d, 0x007e, 0x007f,
    0x20ac, 0xfffd, 0x201a, 0x0192, 0x201e, 0x2026, 0x2020, 0x2021,
    0x02c6, 0x2030, 0x0160, 0x2039, 0x0152, 0xfffd, 0x017d, 0xfffd,
    0xfffd, 0x2018, 0x2019, 0x201c, 0x201d, 0x2022, 0x2013, 0x2014,
    0x02dc, 0x2122, 0x0161, 0x203a, 0x0153, 0xfffd, 0x017e, 0x0178,
    0x00a0, 0x00a1, 0x00a2, 0x00a3, 0x00a4, 0x00a5, 0x00a6, 0x00a7,
    0x00a8, 0x00a9, 0x00aa, 0x00ab, 0x00ac, 0x00ad, 0x00ae, 0x00af,
    0x00b0, 0x00b1, 0x00b2, 0x00b3, 0x00b4, 0x00b5, 0x00b6, 0x00b7,
    0x00b8, 0x00b9, 0x00ba, 0x00bb, 0x00bc, 0x00bd, 0x00be, 0x00bf,
    0x00c0, 0x00c1, 0x00c2, 0x00c3, 0x00c4, 0x00c5, 0x00c6, 0x00c7,
    0x00c8, 0x00c9, 0x00ca, 0x00cb, 0x00cc, 0x00cd, 0x00ce, 0x00cf,
    0x00d0, 0x00d1, 0x00d2, 0x00d3, 0x00d4, 0x00d5, 0x00d6, 0x00d7,
    0x00d8, 0x00d9, 0x00da, 0x00db, 0x00dc, 0x00dd, 0x00de, 0x00df,
    0x00e0, 0x00e1, 0x00e2, 0x00e3, 0x00e4, 0x00e5, 0x00e6, 0x00e7,
    0x00e8, 0x00e9, 0x00ea, 0x00eb, 0x00ec, 0x00ed, 0x00ee, 0x00ef,
    0x00f0, 0x00f1, 0x00f2, 0x00f3, 0x00f4, 0x00f5, 0x00f6, 0x00f7,
    0x00f8, 0x00f9, 0x00fa, 0x00fb, 0x00fc, 0x00fd, 0x00fe, 0x00ff,
};
static const uint16_t latin9_want[256] = {
    0x0000, 0x0001, 0x0002, 0x0003, 0x0004, 0x0005, 0x0006, 0x0007,
    0x0008, 0x0009, 0x000a, 0x000b, 0x000c, 0x000d, 0x000e, 0x000f,
    0x0010, 0x0011, 0x0012, 0x0013, 0x0014, 0x0015, 0x0016, 0x0017,
    0x0018, 0x0019, 0x001a, 0x001b, 0x001c, 0x001d, 0x001e, 0x001f,
    0x0020, 0x0021, 0x0022, 0x0023, 0x0024, 0x0025, 0x0026, 0x0027,
    0x0028, 0x0029, 0x002a, 0x002b, 0x002c, 0x002d, 0x002e, 0x002f,
    0x0030, 0x0031, 0x0032, 0x0033, 0x0034, 0x0035, 0x0036, 0x0037,
    0x0038, 0x0039, 0x003a, 0x003b, 0x003c, 0x003d, 0x003e, 0x003f,
    0x0040, 0x0041, 0x0042, 0x0043, 0x0044, 0x0045, 0x0046, 0x0047,
    0x0048, 0x0049, 0x004a, 0x004b, 0x004c, 0x004d, 0x004e, 0x004f,
    0x0050, 0x0051, 0x0052, 0x0053, 0x0054, 0x0055, 0x0056, 0x0057,
    0x0058, 0x0059, 0x005a, 0x005b, 0x005c, 0x005d, 0x005e, 0x005f,
    0x0060, 0x0061, 0x0062, 0x0063, 0x0064, 0x0065, 0x0066, 0x0067,
    0x0068, 0x0069, 0x006a, 0x006b, 0x006c, 0x006d, 0x006e, 0x006f,
    0x0070, 0x0071, 0x0072, 0x0073, 0x0074, 0x0075, 0x0076, 0x0077,
    0x0078, 0x0079, 0x007a, 0x007b, 0x007c, 0x007d, 0x007e, 0x007f,
    0x0080, 0x0081, 0x0082, 0x0083, 0x0084, 0x0085, 0x0086, 0x0087,
    0x0088, 0x0089, 0x008a, 0x008b, 0x008c, 0x008d, 0x008e, 0x008f,
    0x0090, 0x0091, 0x0092, 0x0093, 0x0094, 0x0095, 0x0096, 0x0097,
    0x0098, 0x0099, 0x009a, 0x009b, 0x009c, 0x009d, 0x009e, 0x009f,
    0x00a0, 0x00a1, 0x00a2, 0x00a3, 0x20ac, 0x00a5, 0x0160, 0x00a7,
    0x0161, 0x00a9, 0x00aa, 0x00ab, 0x00ac, 0x00ad, 0x00ae, 0x00af,
    0x00b0, 0x00b1, 0x00b2, 0x00b3, 0x017d, 0x00b5, 0x00b6, 0x00b7,
    0x017e, 0x00b9, 0x00ba, 0x00bb, 0x0152, 0x0153, 0x0178, 0x00bf,
    0x00c0, 0x00c1, 0x00c2, 0x00c3, 0x00c4, 0x00c5, 0x00c6, 0x00c7,
    0x00c8, 0x00c9, 0x00ca, 0x00cb, 0x00cc, 0x00cd, 0x00ce, 0x00cf,
    0x00d0, 0x00d1, 0x00d2, 0x00d3, 0x00d4, 0x00d5, 0x00d6, 0x00d7,
    0x00d8, 0x00d9, 0x00da, 0x00db, 0x00dc, 0x00dd, 0x00de, 0x00df,
    0x00e0, 0x00e1, 0x00e2, 0x00e3, 0x00e4, 0x00e5, 0x00e6, 0x00e7,
    0x00e8, 0x00e9, 0x00ea, 0x00eb, 0x00ec, 0x00ed, 0x00ee, 0x00ef,
    0x00f0, 0x00f1, 0x00f2, 0x00f3, 0x00f4, 0x00f5, 0x00f6, 0x00f7,
    0x00f8, 0x00f9, 0x00fa, 0x00fb, 0x00fc, 0x00fd, 0x00fe, 0x00ff,
};

static size_t utf8(unsigned cp, uint8_t *o) {
    if (cp < 0x80) {
        o[0] = (uint8_t)cp;
        return 1;
    }
    if (cp < 0x800) {
        o[0] = (uint8_t)(0xc0 | cp >> 6);
        o[1] = (uint8_t)(0x80 | (cp & 0x3f));
        return 2;
    }
    o[0] = (uint8_t)(0xe0 | cp >> 12);
    o[1] = (uint8_t)(0x80 | (cp >> 6 & 0x3f));
    o[2] = (uint8_t)(0x80 | (cp & 0x3f));
    return 3;
}

// Every byte alone through a one-byte charset, against the fixture.
static void check_table(mime_cs_id_t id, const uint16_t *want) {
    for (unsigned b = 0; b < 256; b++) {
        uint8_t in = (uint8_t)b, w[3];
        size_t wn = utf8(want[b], w);
        int before = test_failures;
        check_dec(__LINE__, CS, id, &in, 1, w, wn);
        if (test_failures != before)
            fprintf(stderr, "  charset %d, byte %02x\n", (int)id, b);
    }
}

TEST(cs_tables) {
    check_table(MIME_CS_CP1252, cp1252_want);
    check_table(MIME_CS_LATIN1, cp1252_want);           // D5: read as Windows-1252
    check_table(MIME_CS_LATIN9, latin9_want);
    check_table(MIME_CS_NONE, cp1252_want);             // a byte alone is never UTF-8
    // ASCII and unknown charsets: ASCII as itself, the rest '?'.
    for (unsigned b = 0; b < 256; b++) {
        uint8_t in = (uint8_t)b, w = b < 0x80 ? (uint8_t)b : '?';
        check_dec(__LINE__, CS, MIME_CS_ASCII, &in, 1, &w, 1);
        check_dec(__LINE__, CS, MIME_CS_UNKNOWN, &in, 1, &w, 1);
    }
}

TEST(cs_one_byte) {
    DEC(CS, MIME_CS_CP1252, "\x93quoted\x94 \x80" "5",
        "\xe2\x80\x9cquoted\xe2\x80\x9d \xe2\x82\xac" "5");
    DEC(CS, MIME_CS_LATIN1, "caf\xe9 \x80", "caf\xc3\xa9 \xe2\x82\xac");
    DEC(CS, MIME_CS_LATIN9, "\xa4 \xbd \xe9", "\xe2\x82\xac \xc5\x93 \xc3\xa9");
    DEC(CS, MIME_CS_ASCII, "a\xe9" "b\xc3\xa9", "a?b??");
    DEC(CS, MIME_CS_UNKNOWN, "\x1b$B", "\x1b$B");       // controls are the safe step's job
}

TEST(cs_utf8) {
    DEC(CS, MIME_CS_UTF8, "caf\xc3\xa9 \xe2\x82\xac \xf0\x9f\x98\x80 \xf4\x8f\xbf\xbf",
        "caf\xc3\xa9 \xe2\x82\xac \xf0\x9f\x98\x80 \xf4\x8f\xbf\xbf");
    DEC(CS, MIME_CS_UTF8, "\xed\x9f\xbf\xee\x80\x80", "\xed\x9f\xbf\xee\x80\x80");
    // One U+FFFD per maximal invalid piece, as Python's errors="replace" gives.
    DEC(CS, MIME_CS_UTF8, "\xc0\xaf", FFFD FFFD);                       // overlong
    DEC(CS, MIME_CS_UTF8, "\xe0\x80\xaf", FFFD FFFD FFFD);              // overlong
    DEC(CS, MIME_CS_UTF8, "\xf0\x80\x80\x80", FFFD FFFD FFFD FFFD);     // overlong
    DEC(CS, MIME_CS_UTF8, "\xed\xa0\x80", FFFD FFFD FFFD);              // a surrogate
    DEC(CS, MIME_CS_UTF8, "\xf4\x90\x80\x80", FFFD FFFD FFFD FFFD);     // over U+10FFFF
    DEC(CS, MIME_CS_UTF8, "\xf5", FFFD);
    DEC(CS, MIME_CS_UTF8, "\x80\xbf", FFFD FFFD);
    DEC(CS, MIME_CS_UTF8, "\xe2\x82x", FFFD "x");
    DEC(CS, MIME_CS_UTF8, "\xe2(\xa1", FFFD "(" FFFD);
    DEC(CS, MIME_CS_UTF8, "\xc2\xe2\x82\xac", FFFD "\xe2\x82\xac");
    DEC(CS, MIME_CS_UTF8, "a\xe2\x82", "a" FFFD);                         // cut by the end
    DEC(CS, MIME_CS_UTF8, "\xf0\x9f\x98", FFFD);
}

TEST(cs_none) {
    DEC(CS, MIME_CS_NONE, "plain", "plain");
    DEC(CS, MIME_CS_NONE, "caf\xc3\xa9", "caf\xc3\xa9");                // a UTF-8 run stays
    DEC(CS, MIME_CS_NONE, "caf\xe9", "caf\xc3\xa9");                    // else Windows-1252
    DEC(CS, MIME_CS_NONE, "\x93hi\x94", "\xe2\x80\x9chi\xe2\x80\x9d");
    DEC(CS, MIME_CS_NONE, "\xc3\xa9\xe9 \xf0\x9f\x98\x80", "\xc3\xa9\xc3\xa9 \xf0\x9f\x98\x80");
    DEC(CS, MIME_CS_NONE, "\xc3(", "\xc3\x83(");
    DEC(CS, MIME_CS_NONE, "\xe2\x82", "\xc3\xa2\xe2\x80\x9a");          // cut: as 1252
    DEC(CS, MIME_CS_NONE, "\xe2\x82\xe2\x82\xac", "\xc3\xa2\xe2\x80\x9a\xe2\x82\xac");
    DEC(CS, MIME_CS_NONE, "\xed\xa0\x80", "\xc3\xad\xc2\xa0\xe2\x82\xac");  // no surrogates
    DEC(CS, MIME_CS_NONE, "\x81\x8d", FFFD FFFD);
}

TEST(cs_lookup) {
    CHECK_EQ(mime_cs_lookup(NULL), MIME_CS_NONE);
    CHECK_EQ(mime_cs_lookup(""), MIME_CS_NONE);
    CHECK_EQ(mime_cs_lookup("UTF-8"), MIME_CS_UTF8);
    CHECK_EQ(mime_cs_lookup("utf8"), MIME_CS_UTF8);
    CHECK_EQ(mime_cs_lookup("US-ASCII"), MIME_CS_ASCII);
    CHECK_EQ(mime_cs_lookup("us"), MIME_CS_ASCII);
    CHECK_EQ(mime_cs_lookup("ascii"), MIME_CS_ASCII);
    CHECK_EQ(mime_cs_lookup("ISO-8859-1"), MIME_CS_LATIN1);
    CHECK_EQ(mime_cs_lookup("iso_8859-1"), MIME_CS_LATIN1);
    CHECK_EQ(mime_cs_lookup("ISO8859-1"), MIME_CS_LATIN1);
    CHECK_EQ(mime_cs_lookup("Latin1"), MIME_CS_LATIN1);
    CHECK_EQ(mime_cs_lookup("L1"), MIME_CS_LATIN1);
    CHECK_EQ(mime_cs_lookup("iso-8859-15"), MIME_CS_LATIN9);
    CHECK_EQ(mime_cs_lookup("ISO_8859-15"), MIME_CS_LATIN9);
    CHECK_EQ(mime_cs_lookup("iso8859-15"), MIME_CS_LATIN9);
    CHECK_EQ(mime_cs_lookup("Latin-9"), MIME_CS_LATIN9);
    CHECK_EQ(mime_cs_lookup("windows-1252"), MIME_CS_CP1252);
    CHECK_EQ(mime_cs_lookup("CP1252"), MIME_CS_CP1252);
    CHECK_EQ(mime_cs_lookup("iso-2022-jp"), MIME_CS_UNKNOWN);
    CHECK_EQ(mime_cs_lookup("koi8-r"), MIME_CS_UNKNOWN);
    CHECK_EQ(mime_cs_lookup("utf-8 "), MIME_CS_UNKNOWN);
    CHECK_EQ(mime_cs_lookup("utf-80000000000000000000000000000000"), MIME_CS_UNKNOWN);
}

TEST(safe_controls) {
    DEC(SAFE, 0, "plain text\tand tabs\n", "plain text\tand tabs\n");
    DEC(SAFE, 0, "a\x1b[31mred\x1b[0m", "a.[31mred.[0m");
    DEC(SAFE, 0, "\0\x01\x07\x08\x0b\x0c\x1f\x7f!", "........!");
    DEC(SAFE, 0, "\xc2\x80\xc2\x9b" "2J\xc2\x9f\xc2\xa0\xc3\xa9", "..2J.\xc2\xa0\xc3\xa9");
    DEC(SAFE, 0, "\xe2\x80\xae\xf0\x9f\x98\x80", "\xe2\x80\xae\xf0\x9f\x98\x80");  // display's job
}

TEST(safe_line_breaks) {
    DEC(SAFE, 0, "a\r\nb\rc\nd", "a\nb\nc\nd");
    DEC(SAFE, 0, "\r\r\n\n\r", "\n\n\n\n");
    DEC(SAFE, 0, "\r\n\r\n", "\n\n");
    DEC(SAFE, 0, "\r\xc3\xa9\n", "\n\xc3\xa9\n");
}

TEST(safe_invalid_utf8) {
    DEC(SAFE, 0, "\xc0\xaf", FFFD FFFD);
    DEC(SAFE, 0, "\xed\xa0\x80", FFFD FFFD FFFD);
    DEC(SAFE, 0, "\xff\xfe", FFFD FFFD);
    DEC(SAFE, 0, "\xc2\r\n", FFFD "\n");
    DEC(SAFE, 0, "\xe2\x82\x1b", FFFD ".");
    DEC(SAFE, 0, "a\xf0\x9f\x98", "a" FFFD);
}

// Nothing a single byte or byte pair makes holds a control byte or a C1 control.
TEST(safe_every_pair) {
    static buf_t out;
    for (unsigned a = 0; a < 256; a++) {
        for (unsigned b = 0; b < 256; b++) {
            uint8_t in[2] = {(uint8_t)a, (uint8_t)b};
            decode(SAFE, 0, in, 2, 1, &out);
            bool ok = true;
            for (size_t i = 0; i < out.n; i++) {
                uint8_t c = out.b[i];
                if ((c < 0x20 && c != '\n' && c != '\t') || c == 0x7f)
                    ok = false;
                if (c == 0xc2 && i + 1 < out.n && out.b[i + 1] < 0xa0)
                    ok = false;
            }
            if (!ok) {
                CHECK(ok);
                return;
            }
        }
    }
    CHECK(1);
}

// A stored part's path: quoted-printable, then the charset, then the safe step.

TEST(chain) {
    static buf_t out;
    static const char in[] = "Caf=E9 =93ok=94=0D=0A=1B[2J soft=\r\nbreak";
    static const char want[] = "Caf\xc3\xa9 \xe2\x80\x9cok\xe2\x80\x9d\n.[2J softbreak";
    memset(&out, 0, sizeof(out));
    mime_qp_t q;
    mime_cs_t c;
    mime_safe_t s;
    mime_qp_init(&q);
    mime_cs_init(&c, mime_cs_lookup("iso-8859-1"));
    mime_safe_init(&s);
    // Decoded one stage at a time, each into a buffer.
    static buf_t a, b;
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    for (size_t i = 0; i < sizeof(in) - 1; i++)
        mime_qp_feed(&q, (const uint8_t *)in + i, 1, sink, &a);
    mime_qp_end(&q, sink, &a);
    mime_cs_feed(&c, a.b, a.n, sink, &b);
    mime_cs_end(&c, sink, &b);
    mime_safe_feed(&s, b.b, b.n, sink, &out);
    mime_safe_end(&s, sink, &out);
    CHECK_EQ(out.n, sizeof(want) - 1);
    CHECK(!memcmp(out.b, want, sizeof(want) - 1));
}

TEST_MAIN(RUN(qp_plain_and_escapes); RUN(qp_soft_breaks); RUN(qp_bad_sequences); RUN(qp_long);
          RUN(b64_basic); RUN(b64_degraded); RUN(b64_all_bytes); RUN(cs_tables);
          RUN(cs_one_byte); RUN(cs_utf8); RUN(cs_none); RUN(cs_lookup); RUN(safe_controls);
          RUN(safe_line_breaks); RUN(safe_invalid_utf8); RUN(safe_every_pair); RUN(chain);)
