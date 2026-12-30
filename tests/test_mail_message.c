// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/proto/message.c: the message mail send builds from a draft (docs/design/email-send.md §4):
// the exact bytes for a plain draft, quoted-printable for UTF-8 or long lines, encoded names and
// subjects, folded address and id lists, no Bcc, and drafts that change between the two parses.

#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>

#include "proto/header.h"
#include "proto/message.h"

#include "test.h"

static char out[1 << 17];
static size_t out_len;

static void collect(void *ctx, const char *s, size_t n) {
    (void)ctx;
    if (out_len + n < sizeof(out)) {
        memcpy(out + out_len, s, n);
        out_len += n;
        out[out_len] = '\0';
    }
}

static draft_t first, second;
static draft_rcpt_t rcpt1[DRAFT_RCPT_MAX], rcpt2[DRAFT_RCPT_MAX];
static mail_msg_t m;

static int32_t build_offset;        // the sender's zone (#672)

// Build the message for `text` the way mail send does: parse, begin, parse again into the body.
static bool build(const char *text) {
    out_len = 0;
    out[0] = '\0';
    draft_init(&first, rcpt1, DRAFT_RCPT_MAX, NULL, NULL);
    if (!draft_feed(&first, text, strlen(text)) || !draft_end(&first))
        return false;
    mail_msg_opts_t o = {.from = "me@example.com", .date = 1796013492,  // 2026-11-30 04:38:12
                         .utc_offset = build_offset};
    for (int i = 0; i < 16; i++)
        o.random[i] = (uint8_t)(0x10 * i + i);
    if (!mail_msg_begin(&m, &o, &first, collect, NULL))
        return false;
    draft_init(&second, rcpt2, DRAFT_RCPT_MAX, mail_msg_body, &m);
    if (!draft_feed(&second, text, strlen(text)) || !draft_end(&second))
        return false;
    mail_msg_end(&m);
    return mail_draft_same(&first, &second);
}

TEST(a_plain_draft) {
    CHECK(build("To: Ana <ana@example.com>, bo@example.org\nCc: Dr. Cy <cy@example.net>\n"
                "Bcc: secret@example.com\nSubject: Lunch on Friday?\n\nHi Ana,\n.dot\nend"));
    static const char want[] =
        "Date: Mon, 30 Nov 2026 04:38:12 +0000\r\n"
        "From: me@example.com\r\n"
        "To: Ana <ana@example.com>,\r\n bo@example.org\r\n"
        "Cc: \"Dr. Cy\" <cy@example.net>\r\n"
        "Subject: Lunch on Friday?\r\n"
        "Message-ID: <00112233445566778899aabbccddeeff@example.com>\r\n"
        "MIME-Version: 1.0\r\n"
        "Content-Type: text/plain; charset=UTF-8\r\n"
        "Content-Transfer-Encoding: 7bit\r\n"
        "\r\n"
        "Hi Ana,\r\n.dot\r\nend\r\n";
    CHECK(!strcmp(out, want));
    if (strcmp(out, want))
        fprintf(stderr, "got:\n%s\n", out);
    CHECK(!strstr(out, "secret"));                      // Bcc never written
    CHECK(!strcmp(m.message_id, "<00112233445566778899aabbccddeeff@example.com>"));
}

TEST(utf8_goes_quoted_printable) {
    CHECK(build("To: Jos\xc3\xa9 <jose@example.com>\nSubject: caf\xc3\xa9 \xe2\x82\xac\n\n"
                "caf\xc3\xa9 = 5 \xe2\x82\xac \n"));
    CHECK(strstr(out, "To: =?UTF-8?B?Sm9zw6k=?= <jose@example.com>\r\n") != NULL);
    CHECK(strstr(out, "Subject: =?UTF-8?B?Y2Fmw6kg4oKs?=\r\n") != NULL);
    CHECK(strstr(out, "Content-Transfer-Encoding: quoted-printable\r\n") != NULL);
    CHECK(strstr(out, "\r\n\r\ncaf=C3=A9 =3D 5 =E2=82=AC=20\r\n") != NULL);
}

TEST(a_long_ascii_line_goes_quoted_printable) {
    static char text[1200];
    int n = snprintf(text, sizeof(text), "To: a@example.com\n\n");
    memset(text + n, 'x', 1000);
    text[n + 1000] = '\0';
    CHECK(build(text));
    CHECK(strstr(out, "quoted-printable") != NULL);
    // Every line of the message within 998, the body's within 76.
    const char *body = strstr(out, "\r\n\r\n") + 4;
    for (const char *p = out; *p;) {
        const char *nl = strstr(p, "\r\n");
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        CHECK(len <= 998);
        if (p >= body)
            CHECK(len <= 76);
        if (!nl)
            break;
        p = nl + 2;
    }
    // 998 ASCII bytes still go as they are.
    n = snprintf(text, sizeof(text), "To: a@example.com\n\n");
    memset(text + n, 'y', 998);
    text[n + 998] = '\0';
    CHECK(build(text));
    CHECK(strstr(out, "Content-Transfer-Encoding: 7bit") != NULL);
}

TEST(reply_ids_one_per_line) {
    CHECK(build("To: a@example.com\nIn-Reply-To: <x2@example.com>\n"
                "References: <x0@example.com> <x1@example.com>  <x2@example.com>\n"
                "Subject: Re: hi\n\nok\n"));
    CHECK(strstr(out, "In-Reply-To: <x2@example.com>\r\n") != NULL);
    CHECK(strstr(out, "References: <x0@example.com>\r\n <x1@example.com>\r\n <x2@example.com>\r\n")
          != NULL);
}

// Text that looks like an encoded word is encoded itself: the recipient must see what the
// person confirmed, not what a lookalike decodes to (#461 review).
TEST(encoded_word_lookalikes) {
    CHECK(build("To: =?UTF-8?Q?Bcc=3A_evil?= <a@example.com>\n"
                "Subject: =?UTF-8?B?ZXZpbA==?=\n\nx\n"));
    CHECK(!strstr(out, "To: =?UTF-8?Q?Bcc"));
    CHECK(strstr(out, "To: =?UTF-8?B?PT9VVEYtOD9RP0JjYz0zQV9ldmlsPz0=?= <a@example.com>\r\n")
          != NULL);
    CHECK(strstr(out, "Subject: =?UTF-8?B?PT9VVEYtOD9CP1pYWnBiQT09Pz0=?=\r\n") != NULL);
    CHECK(build("To: a@example.com\nSubject: 2+2=4? yes\n\nx\n"));     // "=" and "?" apart
    CHECK(strstr(out, "Subject: 2+2=4? yes\r\n") != NULL);
}

// The longest id a draft may hold still makes a line within 998.
TEST(a_long_id_line) {
    static char text[1100];
    int n = snprintf(text, sizeof(text), "To: a@example.com\nIn-Reply-To: <");
    memset(text + n, 'a', 981);
    snprintf(text + n + 981, sizeof(text) - (size_t)n - 981, "@x>\n\nbody\n");
    CHECK(build(text));
    const char *l = strstr(out, "In-Reply-To: ");
    CHECK(l && strstr(l, "\r\n") - l == 998);
}

TEST(no_subject_no_cc) {
    CHECK(build("Bcc: only@example.com\n\nbody\n"));
    CHECK(!strstr(out, "Subject:") && !strstr(out, "To:") && !strstr(out, "Cc:"));
    CHECK(!strstr(out, "only@"));
}

TEST(a_from_it_wont_send_from) {
    draft_init(&first, rcpt1, DRAFT_RCPT_MAX, NULL, NULL);
    CHECK(draft_feed(&first, "To: a@example.com\n\nx\n", 21) && draft_end(&first));
    mail_msg_opts_t o = {.from = "not an address"};
    CHECK(!mail_msg_begin(&m, &o, &first, collect, NULL));
    CHECK(strstr(m.error, "From address") != NULL);
    o.from = "me@localhost";                            // no dot: not a domain this sends from
    CHECK(!mail_msg_begin(&m, &o, &first, collect, NULL));
}

TEST(a_draft_changed_between_parses) {
    draft_init(&first, rcpt1, DRAFT_RCPT_MAX, NULL, NULL);
    const char *a = "To: a@example.com\n\nascii body\n";
    const char *b = "To: a@example.com\n\nbody caf\xc3\xa9\n";       // same length, not ASCII
    CHECK(draft_feed(&first, a, strlen(a)) && draft_end(&first));
    draft_init(&second, rcpt2, DRAFT_RCPT_MAX, NULL, NULL);
    CHECK(draft_feed(&second, b, strlen(b)) && draft_end(&second));
    CHECK_EQ(first.body_len, second.body_len);
    CHECK(!mail_draft_same(&first, &second));
    draft_init(&second, rcpt2, DRAFT_RCPT_MAX, NULL, NULL);
    const char *c = "To: b@example.com\n\nascii body\n";            // another recipient
    CHECK(draft_feed(&second, c, strlen(c)) && draft_end(&second));
    CHECK(!mail_draft_same(&first, &second));
    draft_init(&second, rcpt2, DRAFT_RCPT_MAX, NULL, NULL);
    CHECK(draft_feed(&second, a, strlen(a)) && draft_end(&second));
    CHECK(mail_draft_same(&first, &second));
}

TEST(date_header_in_the_senders_zone) {
    build_offset = 3600;
    CHECK(build("To: ana@example.com\nSubject: hi\n\nhi"));
    build_offset = 0;
    CHECK(!strncmp(out, "Date: Mon, 30 Nov 2026 05:38:12 +0100\r\n", 39));
}

TEST(dates) {
    char d[40];
    mail_msg_date(0, 0, d, sizeof(d));
    CHECK(!strcmp(d, "Thu, 01 Jan 1970 00:00:00 +0000"));
    mail_msg_date(1709210096, 0, d, sizeof(d));                       // a leap day
    CHECK(!strcmp(d, "Thu, 29 Feb 2024 12:34:56 +0000"));
    // Local time with the zone's offset (#672): the same instant, so a reader's mail program
    // shows the same time whatever zone it is in.
    mail_msg_date(1709210096, 3600, d, sizeof(d));                    // CET
    CHECK(!strcmp(d, "Thu, 29 Feb 2024 13:34:56 +0100"));
    mail_msg_date(1709210096, -(3 * 3600 + 1800), d, sizeof(d));      // Newfoundland
    CHECK(!strcmp(d, "Thu, 29 Feb 2024 09:04:56 -0330"));
    mail_msg_date(1709210096, 13 * 3600 + 2700, d, sizeof(d));        // Chatham, DST: next day
    CHECK(!strcmp(d, "Fri, 01 Mar 2024 02:19:56 +1345"));
    mail_msg_date(1709210096, -5 * 3600, d, sizeof(d));               // back over midnight
    CHECK(!strcmp(d, "Thu, 29 Feb 2024 07:34:56 -0500"));
    mail_msg_date(0, -3600, d, sizeof(d));                            // before 1970 locally
    CHECK(!strcmp(d, "Wed, 31 Dec 1969 23:00:00 -0100"));
    mail_msg_date(1709210096, 3601, d, sizeof(d));                    // not whole minutes: UTC
    CHECK(!strcmp(d, "Thu, 29 Feb 2024 12:34:56 +0000"));
    mail_msg_date(1709210096, 86400, d, sizeof(d));                   // a day or more: UTC
    CHECK(!strcmp(d, "Thu, 29 Feb 2024 12:34:56 +0000"));
    mail_msg_date(1709210096, 5 * 3600 + 1800, d, sizeof(d));         // India
    CHECK(!strcmp(d, "Thu, 29 Feb 2024 18:04:56 +0530"));
}

// Whatever the zone, the header is RFC 5322 and names the same instant: it reads back, through
// the parser mail list uses, as the time it was written for.
TEST(dates_read_back_as_the_same_instant) {
    static const int32_t offsets[] = {0, 3600, 7200, -5 * 3600, -4 * 3600, 5 * 3600 + 1800,
                                      -(3 * 3600 + 1800), 13 * 3600 + 2700, 14 * 3600,
                                      -12 * 3600, 5 * 3600 + 2700, -(9 * 3600 + 1800)};
    static const int64_t times[] = {0, 1709210096, 1796013492, 1793502000, 4102444799};
    for (size_t i = 0; i < sizeof(offsets) / sizeof(offsets[0]); i++)
        for (size_t k = 0; k < sizeof(times) / sizeof(times[0]); k++) {
            char d[40];
            int64_t back = -1;
            mail_msg_date(times[k], offsets[i], d, sizeof(d));
            CHECK(mail_date_parse(d, &back));
            CHECK_EQ(back, times[k]);
            if (back != times[k])
                fprintf(stderr, "  %s\n", d);
        }
}

TEST_MAIN(
    RUN(a_plain_draft);
    RUN(date_header_in_the_senders_zone);
    RUN(dates_read_back_as_the_same_instant);
    RUN(utf8_goes_quoted_printable);
    RUN(a_long_ascii_line_goes_quoted_printable);
    RUN(reply_ids_one_per_line);
    RUN(encoded_word_lookalikes);
    RUN(a_long_id_line);
    RUN(no_subject_no_cc);
    RUN(a_from_it_wont_send_from);
    RUN(a_draft_changed_between_parses);
    RUN(dates);
)
