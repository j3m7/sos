// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/proto/smtp_reply.c: SMTP replies, fed whole and split at every point, and the limits that
// make a reply a protocol error.

#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>

#include "proto/smtp_reply.h"

#include "test.h"

static char lines[2048];
static size_t lines_len;

static void on_line(void *ctx, unsigned code, const char *text, bool last) {
    (void)ctx;
    int n = snprintf(lines + lines_len, sizeof(lines) - lines_len, "%u%c%s|", code,
                     last ? ' ' : '-', text);
    if (n > 0 && lines_len + (size_t)n < sizeof(lines))
        lines_len += (size_t)n;
}

// Feed all of s in pieces of `piece` bytes; the codes of the replies, space-separated, into out.
// False if the parser failed.
static bool run(const char *s, size_t n, size_t piece, char *out, size_t cap, smtp_reply_t *r) {
    smtp_reply_init(r, on_line, NULL);
    lines_len = 0;
    lines[0] = '\0';
    size_t o = 0;
    out[0] = '\0';
    size_t i = 0;
    while (i < n) {
        size_t k = n - i < piece ? n - i : piece;
        size_t used = smtp_reply_feed(r, s + i, k);
        if (r->failed)
            return false;
        i += used;
        unsigned code = smtp_reply_take(r);
        if (code) {
            int w = snprintf(out + o, cap - o, "%s%u", o ? " " : "", code);
            if (w > 0)
                o += (size_t)w;
        }
    }
    return true;
}

TEST(one_and_many_lines) {
    static const char in[] = "220 fake.example ESMTP\r\n"
                             "250-fake.example hello\r\n250-SIZE 100\r\n250 AUTH PLAIN LOGIN\r\n"
                             "354\r\n";
    char codes[64], first[SMTP_TEXT_MAX + 1] = "";
    smtp_reply_t r;
    for (size_t piece = 1; piece <= sizeof(in); piece++) {
        CHECK(run(in, sizeof(in) - 1, piece, codes, sizeof(codes), &r));
        CHECK(!strcmp(codes, "220 250 354"));
        CHECK(!strcmp(lines, "220 fake.example ESMTP|250-fake.example hello|250-SIZE 100|"
                             "250 AUTH PLAIN LOGIN|354 |"));
        if (piece == 1)
            snprintf(first, sizeof(first), "%s", r.text);
    }
    CHECK(!strcmp(first, ""));                          // the last reply's (354) text
}

TEST(the_first_line_is_the_text) {
    static const char in[] = "550-5.1.1 no such user\r\n550 5.1.1 see the docs\r\n";
    char codes[16];
    smtp_reply_t r;
    smtp_reply_init(&r, NULL, NULL);
    CHECK_EQ(smtp_reply_feed(&r, in, sizeof(in) - 1), sizeof(in) - 1);
    CHECK_EQ(smtp_reply_take(&r), 550);
    CHECK(!strcmp(r.text, "5.1.1 no such user"));
    (void)codes;
}

TEST(a_bare_lf_ends_a_line) {
    char codes[16];
    smtp_reply_t r;
    CHECK(run("250-a\n250 b\n", 12, 64, codes, sizeof(codes), &r));
    CHECK(!strcmp(codes, "250"));
}

TEST(stops_after_each_reply) {
    static const char in[] = "250 one\r\n221 two\r\n";
    smtp_reply_t r;
    smtp_reply_init(&r, NULL, NULL);
    size_t used = smtp_reply_feed(&r, in, sizeof(in) - 1);
    CHECK_EQ(used, 9);
    CHECK_EQ(smtp_reply_feed(&r, in + used, 5), 0);    // nothing until the reply is taken
    CHECK_EQ(smtp_reply_take(&r), 250);
    CHECK_EQ(smtp_reply_take(&r), 0);
    CHECK_EQ(smtp_reply_feed(&r, in + used, sizeof(in) - 1 - used), sizeof(in) - 1 - used);
    CHECK_EQ(smtp_reply_take(&r), 221);
}

TEST(texts_are_printable) {
    static const char in[] = "250 a\x1b[2Jb\xc3\xa9\r\n";
    smtp_reply_t r;
    smtp_reply_init(&r, on_line, NULL);
    lines_len = 0;
    smtp_reply_feed(&r, in, sizeof(in) - 1);
    CHECK_EQ(smtp_reply_take(&r), 250);
    CHECK(!strcmp(r.text, "a?[2Jb??"));
    CHECK(!strcmp(lines, "250 a?[2Jb??|"));
}

static bool fails(const char *s, size_t n) {
    char codes[64];
    smtp_reply_t r;
    return !run(s, n, n ? n : 1, codes, sizeof(codes), &r);
}

TEST(protocol_errors) {
    CHECK(fails("25 x\r\n", 6));                        // a short code
    CHECK(fails("abc x\r\n", 7));
    CHECK(fails("150 x\r\n", 7));                       // not 2xx-5xx
    CHECK(fails("250x\r\n", 6));                        // no separator
    CHECK(fails("250-a\r\n251 b\r\n", 14));             // codes differ
    CHECK(fails("\r\n", 2));                            // an empty line
    char many[40 * 8 + 16];
    size_t n = 0;
    for (int i = 0; i < 32; i++)
        n += (size_t)snprintf(many + n, sizeof(many) - n, "250-x\r\n");
    n += (size_t)snprintf(many + n, sizeof(many) - n, "250 x\r\n");
    CHECK(fails(many, n));                              // 33 lines
    CHECK(!fails(many + 7, n - 7));                     // 32 are fine
}

TEST(line_length) {
    static char in[SMTP_LINE_MAX + 8];
    memset(in, 'x', sizeof(in));
    memcpy(in, "250 ", 4);
    // 510 bytes and CRLF: 512, the most.
    memcpy(in + 510, "\r\n", 2);
    char codes[16];
    smtp_reply_t r;
    CHECK(run(in, 512, 512, codes, sizeof(codes), &r));
    CHECK(!strcmp(codes, "250"));
    memset(in, 'x', sizeof(in));
    memcpy(in, "250 ", 4);
    memcpy(in + 511, "\r\n", 2);                        // 513: too long
    CHECK(!run(in, 513, 513, codes, sizeof(codes), &r));
    CHECK(!run(in, 513, 1, codes, sizeof(codes), &r));
}

TEST_MAIN(
    RUN(one_and_many_lines);
    RUN(the_first_line_is_the_text);
    RUN(a_bare_lf_ends_a_line);
    RUN(stops_after_each_reply);
    RUN(texts_are_printable);
    RUN(protocol_errors);
    RUN(line_length);
)
