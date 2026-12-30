// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/proto/draft.c: drafts as `mail send` reads them (docs/design/email-send.md §3): what's
// parsed, fed whole and split at every point; the body handed on; every refusal and cap.

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "proto/draft.h"

#include "test.h"

static draft_t d;
static draft_rcpt_t rcpt[DRAFT_RCPT_MAX];
static char body[1 << 16];
static size_t body_len;

static void on_body(void *ctx, const char *data, size_t n, bool eol) {
    (void)ctx;
    if (body_len + n + 1 < sizeof(body)) {
        memcpy(body + body_len, data, n);
        body_len += n;
        if (eol)
            body[body_len++] = '\n';
    }
}

// Parse s in pieces of `piece` bytes (0: whole). The error, or NULL.
static const char *parse_in(const char *s, size_t n, size_t piece) {
    draft_init(&d, rcpt, DRAFT_RCPT_MAX, on_body, NULL);
    body_len = 0;
    size_t i = 0;
    while (i < n) {
        size_t k = piece && n - i > piece ? piece : n - i;
        if (!draft_feed(&d, s + i, k))
            return d.error;
        i += k;
    }
    return draft_end(&d) ? NULL : d.error;
}

static const char *parse(const char *s) {
    return parse_in(s, strlen(s), 0);
}

static const char good[] =
    "To: Ana <ana@example.com>, bo@example.org\n"
    "Cc:\n"
    "Bcc: <hidden@example.net>\n"
    "Subject: Lunch on Friday? caf\xc3\xa9\n"
    "\n"
    "Hi Ana,\n"
    ".a dot line\n"
    "\tindented\n"
    "last line without an end";

TEST(a_good_draft) {
    for (size_t piece = 0; piece <= sizeof(good); piece++) {
        CHECK(parse_in(good, sizeof(good) - 1, piece) == NULL);
        CHECK_EQ(d.nrcpt, 3);
        CHECK(!strcmp(d.rcpt[0].addr, "ana@example.com") && !strcmp(d.rcpt[0].name, "Ana"));
        CHECK_EQ(d.rcpt[0].kind, DRAFT_TO);
        CHECK(!strcmp(d.rcpt[1].addr, "bo@example.org") && !d.rcpt[1].name[0]);
        CHECK(!strcmp(d.rcpt[2].addr, "hidden@example.net"));
        CHECK_EQ(d.rcpt[2].kind, DRAFT_BCC);
        CHECK(!strcmp(d.subject, "Lunch on Friday? caf\xc3\xa9"));
        static const char want[] = "Hi Ana,\n.a dot line\n\tindented\nlast line without an end";
        CHECK_EQ(body_len, sizeof(want) - 1);
        CHECK(!memcmp(body, want, body_len));
        CHECK_EQ(d.body_len, sizeof(want) - 1);
        CHECK(d.body_ascii);
        CHECK_EQ(d.longest_line, strlen("last line without an end"));
    }
}

TEST(crlf_and_case) {
    CHECK(parse("to: a@example.com\r\nSUBJECT: x\r\n\r\nline\r\nnext\r\n") == NULL);
    CHECK(!strcmp(d.rcpt[0].addr, "a@example.com"));
    CHECK(!strcmp(d.subject, "x"));
    CHECK_EQ(body_len, 10);
    CHECK(!memcmp(body, "line\nnext\n", 10));
    CHECK(parse("To: a@example.com\n\n") == NULL);         // an empty body
    CHECK_EQ(body_len, 0);
    CHECK(parse("To: a@example.com\n\nh\xc3\xa9llo\n") == NULL);
    CHECK(!d.body_ascii);
}

TEST(reply_fields) {
    CHECK(parse("To: a@example.com\nIn-Reply-To: <x1@example.com>\n"
                "References: <x0@example.com> <x1@example.com>\nSubject: Re: hi\n\nok\n") == NULL);
    CHECK(!strcmp(d.in_reply_to, "<x1@example.com>"));
    CHECK(!strcmp(d.references, "<x0@example.com> <x1@example.com>"));
    CHECK(parse("To: a@example.com\nIn-Reply-To: x1@example.com\n\n") != NULL);
    CHECK(parse("To: a@example.com\nIn-Reply-To: <x1>\n\n") != NULL);
    CHECK(parse("To: a@example.com\nReferences: <a@b@c>\n\n") != NULL);
    CHECK(parse("To: a@example.com\nReferences: <a b@c>\n\n") != NULL);
    CHECK(parse("To: a@example.com\nReferences:\n\n") != NULL);
    // One id at most 985 bytes, so "In-Reply-To: " and it stay within 998 (#461 review).
    static char longid[1100];
    int n = snprintf(longid, sizeof(longid), "To: a@example.com\nIn-Reply-To: <");
    memset(longid + n, 'a', 981);                       // <981 a's@x> = 985
    snprintf(longid + n + 981, sizeof(longid) - (size_t)n - 981, "@x>\n\nbody\n");
    CHECK(parse(longid) == NULL);
    longid[n] = 'b';
    memmove(longid + n + 1, longid + n, strlen(longid + n) + 1);    // 986
    CHECK(parse(longid) != NULL);
    CHECK_EQ(d.error_line, 2);
}

static void refused(const char *s, unsigned line, const char *words) {
    const char *e = parse(s);
    CHECK(e != NULL);
    if (e) {
        CHECK_EQ(d.error_line, line);
        if (words && !strstr(e, words)) {
            fprintf(stderr, "  error was: %s\n", e);
            bool says_why = false;
            CHECK(says_why);
        }
    }
}

TEST(header_refusals) {
    refused("Subject: x\n\nbody\n", 0, "no recipient");
    refused("To: a@example.com\nFrom: me@example.com\n\n", 2, "can't have");
    refused("To: a@example.com\nTo: b@example.com\n\n", 2, "twice");
    refused("To: a@example.com\n  b@example.com\n\n", 2, "continuation");
    refused("To: a@example.com\nhello\n\n", 2, "not a header field");
    refused("To: a@example.com\nSubject: a\x1b[2Jb\n\n", 2, "control");
    refused("To: a@example.com\nSubject: a\tb\n\n", 2, "control");
    refused("To: a@example.com\nSubject: a\rb\n\n", 2, "control");
    refused("To: a@example.com\nSubject: \xc3\n\n", 2, "UTF-8");
    refused("To: a@example.com\nSubject: \xc2\x85x\n\n", 2, NULL);          // a C1 control
    refused("To: a@example.com\n", 2, "no empty line");
    refused("To: a@example.com", 1, "no empty line");
    char subject[300];
    memset(subject, 'x', sizeof(subject));
    snprintf(subject, sizeof(subject), "To: a@example.com\nSubject: %0201d\n\n", 0);
    refused(subject, 2, "200 bytes");
}

TEST(addresses) {
    static const char *const ok[] = {
        "a@example.com", "first.last+tag@sub.example.co.uk", "o'neil@example.com",
        "x_y-z@ex-ample.org", "{weird}=chars!#$%&*/?^`|~@example.com",
    };
    for (size_t i = 0; i < sizeof(ok) / sizeof(ok[0]); i++)
        CHECK(draft_addr_ok(ok[i], strlen(ok[i])));
    static const char *const bad[] = {
        "a", "a@b", "@example.com", "a@", "a b@example.com", ".a@example.com", "a.@example.com",
        "a..b@example.com", "\"a\"@example.com", "a@[127.0.0.1]", "a@-example.com",
        "a@example-.com", "a@example..com", "a@example.com.", "a@ex_ample.com", "a@b@example.com",
        "a\r\n@example.com", "a<b@example.com", "a@example.com>", "a\xc3\xa9@example.com",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(!draft_addr_ok(bad[i], strlen(bad[i])));
    char long_local[80];
    memset(long_local, 'a', 65);
    strcpy(long_local + 65, "@example.com");
    CHECK(!draft_addr_ok(long_local, strlen(long_local)));
    CHECK(draft_addr_ok(long_local + 1, strlen(long_local + 1)));

    refused("To: a@example.com,\n\n", 1, "empty address");
    refused("To: a@example.com,, b@example.com\n\n", 1, "empty address");
    refused("To: Ana <ana@example.com> x\n\n", 1, "after the '>'");
    refused("To: \"Ana\" <ana@example.com>\n\n", 1, "display name");
    refused("To: Ana; Bo <ana@example.com>\n\n", 1, "display name");
    refused("To: a@example.com>\r\nRCPT TO:<x@y.z\n\n", 1, NULL);
    refused("To: <a@example.com\n\n", 1, "after the '>'");
    // 20 recipients across fields, then one too many.
    char many[2048];
    size_t n = (size_t)snprintf(many, sizeof(many), "To: ");
    for (int i = 0; i < 10; i++)
        n += (size_t)snprintf(many + n, sizeof(many) - n, "%sa%d@example.com", i ? ", " : "", i);
    n += (size_t)snprintf(many + n, sizeof(many) - n, "\nBcc: ");
    for (int i = 0; i < 10; i++)
        n += (size_t)snprintf(many + n, sizeof(many) - n, "%sb%d@example.com", i ? ", " : "", i);
    snprintf(many + n, sizeof(many) - n, "\n\n");
    CHECK(parse(many) == NULL);
    CHECK_EQ(d.nrcpt, 20);
    snprintf(many + n, sizeof(many) - n, "\nCc: c@example.com\n\n");
    refused(many, 3, "more than 20");
}

// With two slots (`mail drafts`): the first recipient stays, all are counted, and one that isn't an
// address, or a 21st, is refused as ever.
TEST(recipients_past_the_slots_are_counted) {
    static draft_rcpt_t two[3];
    memset(&two[2], 0x5a, sizeof(two[2]));
    draft_init(&d, two, 2, NULL, NULL);
    const char *s = "To: Ana <ana@example.com>, b@example.com\n"
                    "Cc: c@example.com, d@example.com\n\n";
    CHECK(draft_feed(&d, s, strlen(s)) && draft_end(&d));
    CHECK_EQ(d.nrcpt, 4);
    CHECK(!strcmp(d.rcpt[0].addr, "ana@example.com") && !strcmp(d.rcpt[0].name, "Ana"));
    CHECK_EQ(d.rcpt[0].kind, DRAFT_TO);
    CHECK_EQ((unsigned char)two[2].addr[0], 0x5a);
    draft_init(&d, two, 2, NULL, NULL);
    s = "To: a@example.com, b@example.com, c@example.com, not one\n\n";
    CHECK(!draft_feed(&d, s, strlen(s)));
    CHECK(strstr(d.error, "not an address") != NULL);
    draft_init(&d, two, 2, NULL, NULL);
    CHECK(draft_feed(&d, "To: a@example.com", 17));
    for (int i = 0; i < 19; i++)
        CHECK(draft_feed(&d, ", a@example.com", 15));
    CHECK(!draft_feed(&d, ", a@example.com\n", 16));
    CHECK(strstr(d.error, "more than 20") != NULL);
}

TEST(body_refusals) {
    const char nul[] = "To: a@example.com\n\nok\nnul\0here\n";
    CHECK(parse_in(nul, sizeof(nul) - 1, 0) != NULL);
    CHECK_EQ(d.error_line, 4);
    refused("To: a@example.com\n\nan escape \x1b[31m\n", 3, "control");
    refused("To: a@example.com\n\nbell\x07\n", 3, "control");
    refused("To: a@example.com\n\na lone\rCR\n", 3, "carriage return");
    refused("To: a@example.com\n\nends in CR\r", 3, "carriage return");
    refused("To: a@example.com\n\nbad \xff byte\n", 3, "UTF-8");
    refused("To: a@example.com\n\noverlong \xc0\xaf\n", 3, "UTF-8");
    refused("To: a@example.com\n\nsurrogate \xed\xa0\x80\n", 3, "UTF-8");
    refused("To: a@example.com\n\ntoo big \xf4\x90\x80\x80\n", 3, "UTF-8");
    refused("To: a@example.com\n\nC1 \xc2\x9b\n", 3, "control");
    refused("To: a@example.com\n\nsplit \xc3\n\xa9\n", 3, "inside a UTF-8");
    refused("To: a@example.com\n\nends \xe2\x82", 3, "inside a UTF-8");
}

TEST(caps_stop_early) {
    // The header block: 4 KB at most, refused at the byte past it.
    static char big[DRAFT_HEADER_MAX + 64];
    memset(big, 'x', sizeof(big));
    memcpy(big, "Subject: ", 9);
    draft_init(&d, rcpt, DRAFT_RCPT_MAX, NULL, NULL);
    CHECK(!draft_feed(&d, big, sizeof(big)));
    CHECK(strstr(d.error, "4 KB") != NULL);
    // The body: 256 KB at most; the parser stops there, whatever follows.
    draft_init(&d, rcpt, DRAFT_RCPT_MAX, NULL, NULL);
    CHECK(draft_feed(&d, "To: a@example.com\n\n", 19));
    static char line[1024];
    memset(line, 'b', sizeof(line) - 1);
    line[sizeof(line) - 1] = '\n';
    size_t fed = 0;
    while (draft_feed(&d, line, sizeof(line)))
        fed += sizeof(line);
    CHECK_EQ(fed, DRAFT_BODY_MAX);                      // exactly 256 lines went in
    CHECK(strstr(d.error, "256 KB") != NULL);
    CHECK(!draft_feed(&d, "more", 4));                  // nothing more is read
    CHECK(!draft_end(&d));
}

TEST(the_body_goes_out_in_pieces) {
    // However it's split, the pieces put together are the body, LF-ended.
    static const char s[] = "To: a@example.com\n\none\r\ntwo\nthree\r\n";
    for (size_t piece = 1; piece < sizeof(s); piece++) {
        CHECK(parse_in(s, sizeof(s) - 1, piece) == NULL);
        CHECK_EQ(body_len, 14);
        CHECK(!memcmp(body, "one\ntwo\nthree\n", 14));
    }
}

TEST_MAIN(
    RUN(a_good_draft);
    RUN(crlf_and_case);
    RUN(reply_fields);
    RUN(header_refusals);
    RUN(addresses);
    RUN(recipients_past_the_slots_are_counted);
    RUN(body_refusals);
    RUN(caps_stop_early);
    RUN(the_body_goes_out_in_pieces);
)
