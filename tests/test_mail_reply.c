// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/mail/reply.c and reply_mark.c: mail reply's draft (docs/design/email-send.md §8): address
// lists as headers write them, who the reply goes to, the subject and message ids, the quote and
// its cut, the reply mark. Every head made here is parsed back with the draft parser.

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/heap.h"
#include "core/heaptag.h"
#include "mail/draft.h"
#include "mail/reply.h"

#include "test.h"

// Strings equal (NULL is "(null)"), both shown when not.
#define CHECK_STR(actual, expected) do {                                                    \
        const char *a_ = (actual), *e_ = (expected);                                        \
        test_checks++;                                                                      \
        if (!a_ || strcmp(a_, e_) != 0) {                                                   \
            test_failures++;                                                                \
            fprintf(stderr, "%s:%d: %s: %s is \"%s\", expected \"%s\"\n", __FILE__,       \
                    __LINE__, test_current, #actual, a_ ? a_ : "(null)", e_);               \
        }                                                                                   \
    } while (0)

static mail_addr_t a;

// The addresses of list as "name|addr|ok;" one after another.
static const char *addrs(const char *list) {
    static char out[2048];
    size_t n = 0;
    out[0] = '\0';
    const char *p = list;
    while (mail_addr_next(&p, &a))
        n += (size_t)snprintf(out + n, sizeof(out) - n, "%s|%s|%d;", a.name, a.addr, a.ok);
    return out;
}

TEST(address_lists) {
    CHECK_STR(addrs("ana@example.com"), "|ana@example.com|1;");
    CHECK_STR(addrs("Ana <ana@example.com>, bo@example.org"),
              "Ana|ana@example.com|1;|bo@example.org|1;");
    CHECK_STR(addrs("\"Doe, John\" <john@example.com>"), "Doe John|john@example.com|1;");
    CHECK_STR(addrs("\"a \\\"q\\\" b\" <x@example.com>"), "a q b|x@example.com|1;");
    CHECK_STR(addrs("john@example.com (John Doe)"), "John Doe|john@example.com|1;");
    CHECK_STR(addrs("John (the boss) Doe <john@example.com>"), "John Doe|john@example.com|1;");
    CHECK_STR(addrs("Team: a@example.org, b@example.org;, c@example.org"),
              "|a@example.org|1;|b@example.org|1;|c@example.org|1;");
    CHECK_STR(addrs("Undisclosed recipients:;"), "");
    CHECK_STR(addrs("<@relay.example:a@example.org>"), "|a@example.org|1;");
    CHECK_STR(addrs("<@r1.example,@r2.example:a@example.org>"), "|a@example.org|1;");
    // A ':' in a comment or a quoted local part isn't a route (Reviewer, #468).
    CHECK_STR(addrs("a@example.org (note: urgent)"), "note: urgent|a@example.org|1;");
    CHECK_STR(addrs("X <a@example.org (re: this)>"), "X|a@example.org|1;");
    CHECK_STR(addrs("<\"x:y\"@example.org>"), "|\"x:y\"@example.org|0;");
    CHECK_STR(addrs("=?UTF-8?Q?Jos=C3=A9?= <jose@example.com>"), "Jos\xc3\xa9|jose@example.com|1;");
    CHECK_STR(addrs("\"ana@example.com\" <ana@example.com>"), "|ana@example.com|1;");
    CHECK_STR(addrs("\"odd\"@example.com"), "|\"odd\"@example.com|0;");
    CHECK_STR(addrs("bad <x@[10.0.0.1]>"), "bad|x@[10.0.0.1]|0;");
    CHECK_STR(addrs("a <b@example.com>, , ,"), "a|b@example.com|1;");
    CHECK_STR(addrs("Evil <a@example.com>\x01, x"), "Evil|a@example.com|1;|x|0;");
    CHECK_STR(addrs(""), "");
    CHECK_STR(addrs("\"unclosed <a@example.com>"), "|\"unclosed<a@example.com>|0;");
}

static char head[MAIL_REPLY_HEAD_MAX];
static mail_reply_info_t info;

// The board's heap_free() (core/heap.c), for heap_alloc_reserved(): plenty, unless a test says.
static size_t free_now = 256 * 1024;
size_t heap_free(void) {
    return free_now;
}
static draft_t d;
static draft_rcpt_t rcpt[DRAFT_RCPT_MAX];

static void no_body(void *ctx, const char *data, size_t n, bool eol) {
    (void)ctx, (void)data, (void)n, (void)eol;
}

// The head for src, checked to parse as a draft.
static const char *reply(const mail_reply_src_t *src) {
    size_t n = mail_reply_head(src, head, sizeof(head), &info);
    CHECK(n > 0);
    CHECK(!info.oom);
    CHECK_EQ(heap_tag_used(HEAP_MAIL), 0);      // its working space is the call's only
    draft_init(&d, rcpt, DRAFT_RCPT_MAX, no_body, NULL);
    bool ok = draft_feed(&d, head, n) && draft_end(&d);
    if (!ok)
        printf("draft refused: %s (line %u)\n%s\n", d.error, d.error_line, head);
    CHECK(ok);
    return head;
}

static const char *line(const char *h, const char *key) {
    static char out[DRAFT_HEADER_MAX];
    const char *s = strstr(h, key);
    if (!s)
        return NULL;
    s += strlen(key);
    size_t n = strcspn(s, "\n");
    snprintf(out, sizeof(out), "%.*s", (int)n, s);
    return out;
}

TEST(who_it_goes_to) {
    mail_reply_src_t s = {.from = "Ana <ana@example.com>", .to = "me@example.org, bo@example.org",
                          .cc = "Cy <cy@example.net>", .subject = "Lunch",
                          .message_id = "<m1@example.com>", .date = "Mon, 30 Nov 2026 10:00 +0100",
                          .self = {"me@example.org", NULL}};
    reply(&s);
    CHECK_STR(line(head, "To: "), "Ana <ana@example.com>");
    CHECK_STR(line(head, "Cc: "), "");
    CHECK_EQ(info.taken, 1u);

    s.all = true;                                       // -a: the others in Cc, not me
    reply(&s);
    CHECK_STR(line(head, "To: "), "Ana <ana@example.com>");
    CHECK_STR(line(head, "Cc: "), "bo@example.org, Cy <cy@example.net>");
    CHECK_EQ(info.taken, 3u);

    s.reply_to = "List <list@example.com>";             // Reply-To wins
    reply(&s);
    CHECK_STR(line(head, "To: "), "List <list@example.com>");
    s.reply_to = "<bad@[1.2.3.4]>";                     // ...unless none of it is usable
    reply(&s);
    CHECK_STR(line(head, "To: "), "Ana <ana@example.com>");

    s.reply_to = NULL;                                  // dupes once, any case
    s.cc = "ANA@example.com, bo@EXAMPLE.org";
    reply(&s);
    CHECK_STR(line(head, "Cc: "), "bo@example.org");
}

TEST(a_message_the_account_sent) {
    mail_reply_src_t s = {.from = "Me <ME@example.org>", .to = "ana@example.com, bo@example.org",
                          .subject = "Plan", .message_id = "<m2@example.org>",
                          .self = {"x@example.org", "me@example.org"}};
    reply(&s);
    CHECK_STR(line(head, "To: "), "ana@example.com, bo@example.org");
}

TEST(addresses_left_out) {
    mail_reply_src_t s = {.from = "Ana <ana@example.com>", .all = true,
                          .to = "\"odd one\"@example.com, ok@example.com", .subject = "x",
                          .message_id = "<m@example.com>"};
    reply(&s);
    CHECK_EQ(info.left_out, 1u);
    CHECK_STR(info.first_left_out, "\"oddone\"@example.com");
    CHECK_STR(line(head, "Cc: "), "ok@example.com");

    static char many[8192];                             // 30 in Cc: 20 recipients at most
    size_t n = 0;
    for (int i = 0; i < 30; i++)
        n += (size_t)snprintf(many + n, sizeof(many) - n, "%sP%d <p%d@example.com>",
                              i ? ", " : "", i, i);
    s.to = NULL;
    s.cc = many;
    reply(&s);
    CHECK_EQ(info.taken, 20u);
    CHECK_EQ(info.left_out, 11u);
    CHECK_STR(info.first_left_out, "p19@example.com");

    // Long names and addresses: the header block's 4 KB room runs out before 20.
    n = 0;
    char name[129];
    memset(name, 'N', 128);
    name[128] = '\0';
    char dom[121];
    memset(dom, 'd', 116);
    memcpy(dom + 116, ".com", 5);
    for (int i = 0; i < 19; i++)
        n += (size_t)snprintf(many + n, sizeof(many) - n, "%s%s <%060d@%s>", i ? ", " : "",
                              name, i, dom);
    s.cc = many;
    reply(&s);
    CHECK(info.taken < 20u && info.left_out > 0);
    CHECK(strlen(head) < DRAFT_HEADER_MAX + 200);
}

TEST(subject) {
    mail_reply_src_t s = {.from = "a@example.com", .subject = "Lunch",
                          .message_id = "<m@example.com>"};
    reply(&s);
    CHECK_STR(line(head, "Subject: "), "Re: Lunch");
    s.subject = "RE: Lunch";
    reply(&s);
    CHECK_STR(line(head, "Subject: "), "RE: Lunch");
    s.subject = "=?UTF-8?B?Q2Fmw6k=?=";
    reply(&s);
    CHECK_STR(line(head, "Subject: "), "Re: Caf\xc3\xa9");
    s.subject = "  Re: x";                              // a leading blank: still a Re:
    reply(&s);
    CHECK_STR(line(head, "Subject: "), "Re: x");
    s.subject = NULL;
    reply(&s);
    CHECK_STR(line(head, "Subject: "), "Re: ");
    static char longs[400];
    memset(longs, 'x', 300);
    memcpy(longs + 195, "\xc3\xa9\xc3\xa9", 4);
    s.subject = longs;
    reply(&s);
    CHECK(strlen(line(head, "Subject: ")) <= DRAFT_SUBJECT_MAX);
    s.subject = "a\x01" "b\tc\x7f";                       // control bytes don't reach the draft
    reply(&s);
}

TEST(message_ids) {
    mail_reply_src_t s = {.from = "a@example.com", .subject = "x",
                          .message_id = " junk <m3@example.com> (comment)",
                          .references = "<r1@x.org> <r2@x.org>\t<bad id@x> <r3@x.org>"};
    reply(&s);
    CHECK_STR(line(head, "In-Reply-To: "), "<m3@example.com>");
    CHECK_STR(line(head, "References: "), "<r1@x.org> <r2@x.org> <r3@x.org> <m3@example.com>");
    CHECK_STR(info.message_id, "<m3@example.com>");
    CHECK(!info.no_id);

    s.references = "<r1@x.org> <m3@example.com>";       // the Message-ID once, last
    reply(&s);
    CHECK_STR(line(head, "References: "), "<r1@x.org> <m3@example.com>");

    s.message_id = "no id here";
    reply(&s);
    CHECK(info.no_id);
    CHECK(line(head, "In-Reply-To:") == NULL && line(head, "References:") == NULL);

    // A long thread: the first and the latest kept, within 998 bytes.
    static char refs[20000];
    size_t n = 0;
    for (int i = 0; i < 300; i++)
        n += (size_t)snprintf(refs + n, sizeof(refs) - n, "<%040d@example.com> ", i);
    s.message_id = "<last@example.com>";
    s.references = refs;
    reply(&s);
    const char *r = line(head, "References: ");
    CHECK(strlen(r) <= DRAFT_IDS_MAX);
    CHECK(strncmp(r, "<0000000000000000000000000000000000000000@example.com> ", 55) == 0);
    CHECK(strstr(r, "<0000000000000000000000000000000000000299@example.com> <last@") != NULL);

    // An id near the 985-byte cap: alone with the Message-ID, it doesn't fit: dropped.
    static char big[1100];
    big[0] = '<';
    memset(big + 1, 'a', 977);                          // 985 bytes: the most an id may be
    memcpy(big + 978, "@x.org>", 8);
    s.references = big;
    reply(&s);
    CHECK_STR(line(head, "References: "), "<last@example.com>");
}

TEST(attribution) {
    mail_reply_src_t s = {.from = "=?UTF-8?Q?Jos=C3=A9?= <jose@example.com>", .subject = "x",
                          .date = "Mon, 30 Nov 2026 10:00:00 +0100",
                          .message_id = "<m@example.com>"};
    reply(&s);
    CHECK(strstr(head, "\n\n\n\nOn Mon, 30 Nov 2026 10:00:00 +0100, Jos\xc3\xa9 wrote:\n") !=
          NULL);
    // A name whose decoded text is itself an encoded word stays as decoded once.
    s.from = "=?UTF-8?Q?=3D=3FUTF-8=3FQ=3Fx=3F=3D?= <jose@example.com>";
    reply(&s);
    CHECK(strstr(head, ", =?UTF-8?Q?x?= wrote:\n") != NULL);
    s.from = "jose@example.com";
    s.date = NULL;
    reply(&s);
    CHECK(strstr(head, "\n\njose@example.com wrote:\n") != NULL);
    s.from = NULL;                                      // no recipient: not a draft to send yet
    CHECK(mail_reply_head(&s, head, sizeof(head), &info) > 0);
    CHECK(strstr(head, "\n\nsomeone wrote:\n") != NULL);
    CHECK_STR(line(head, "To: "), "");
}

static char qout[1 << 16];
static size_t qlen;

static void qwrite(void *ctx, const char *data, size_t n) {
    (void)ctx;
    CHECK(qlen + n < sizeof(qout));
    memcpy(qout + qlen, data, n);
    qlen += n;
    qout[qlen] = '\0';
}

// text quoted in pieces of `piece` bytes (0: whole) under limit.
static const char *quote(const char *text, size_t limit, size_t piece, bool *cut) {
    mail_quote_t q;
    qlen = 0;
    qout[0] = '\0';
    mail_quote_init(&q, limit, qwrite, NULL);
    size_t n = strlen(text);
    for (size_t i = 0; i < n;) {
        size_t k = piece && n - i > piece ? piece : n - i;
        mail_quote_feed(&q, text + i, k);
        i += k;
    }
    *cut = mail_quote_end(&q);
    CHECK(qlen <= (limit < 128 ? 128 : limit));
    return qout;
}

TEST(the_quote) {
    bool cut;
    const char *t = "Hi,\n\n> earlier\nbye\r\n\x01tab\there";
    for (size_t piece = 0; piece < 12; piece++) {
        CHECK_STR(quote(t, 4096, piece, &cut), "> Hi,\n>\n>> earlier\n> bye\n> tab\there\n");
        CHECK(!cut);
    }
    CHECK_STR(quote("", 4096, 0, &cut), "");
    CHECK_STR(quote("x\n", 4096, 0, &cut), "> x\n");
}

TEST(the_quote_cut) {
    static char text[8192];
    for (size_t i = 0; i + 2 < sizeof(text); i += 3) {
        text[i] = (char)0xc3;
        text[i + 1] = (char)0xa9;
        text[i + 2] = '\n';
    }
    text[sizeof(text) - 1] = '\0';
    for (size_t limit = 128; limit < 400; limit += 7) {
        bool cut;
        const char *q = quote(text, limit, limit % 5, &cut);
        CHECK(cut);
        size_t n = strlen(q), k = strlen(MAIL_QUOTE_NOTE);
        CHECK(n >= k && !strcmp(q + n - k, MAIL_QUOTE_NOTE));
        draft_init(&d, rcpt, DRAFT_RCPT_MAX, no_body, NULL);                  // still a good draft body
        CHECK(draft_feed(&d, "To: a@example.com\n\n", 19) && draft_feed(&d, q, n) &&
              draft_end(&d));
    }
    static char one[4096];                              // a line longer than the limit
    memset(one, 'y', sizeof(one) - 1);
    bool cut;
    const char *q = quote(one, 1000, 0, &cut);
    CHECK(cut && strlen(q) <= 1000);
    CHECK(strstr(q, "\n" MAIL_QUOTE_NOTE) != NULL);
}

// No room for the head's working space: no head, said as such, nothing held.
TEST(the_head_without_memory) {
    mail_reply_src_t s = {.from = "Ann <ann@example.com>", .subject = "hi",
                          .message_id = "<m1@example.com>"};
    free_now = HEAP_RESERVE + 1024;
    CHECK_EQ(mail_reply_head(&s, head, sizeof(head), &info), 0);
    CHECK(info.oom);
    CHECK_EQ(heap_tag_used(HEAP_MAIL), 0);
    free_now = 256 * 1024;
    CHECK(mail_reply_head(&s, head, sizeof(head), &info) > 0);
    CHECK(!info.oom);
}

TEST(the_mark) {
    mail_reply_mark_t m = {.folder = ".Work.2024", .uid = 42, .uidvalidity = 7,
                           .message_id = "<m@example.com>"}, back;
    char text[MAIL_REPLY_MARK_MAX];
    size_t n = mail_reply_mark_format(&m, text, sizeof(text));
    CHECK_STR(text, "v 1\nfolder .Work.2024\nuid 42\nuv 7\nid <m@example.com>\n");
    CHECK(mail_reply_mark_parse(text, n, &back));
    CHECK(!memcmp(&m, &back, sizeof(m)));
    m.folder[0] = '\0';                                 // INBOX
    n = mail_reply_mark_format(&m, text, sizeof(text));
    CHECK(n > 0 && mail_reply_mark_parse(text, n, &back) && back.folder[0] == '\0');

    static const char *bad[] = {
        "v 2\nfolder \nuid 1\nuv 1\nid <a@b.c>\n",
        "v 1\nfolder ../x\nuid 1\nuv 1\nid <a@b.c>\n",
        "v 1\nfolder .a/b\nuid 1\nuv 1\nid <a@b.c>\n",
        "v 1\nfolder x\nuid 1\nuv 1\nid <a@b.c>\n",
        "v 1\nfolder ..\nuid 1\nuv 1\nid <a@b.c>\n",
        "v 1\nfolder \nuid 0\nuv 1\nid <a@b.c>\n",
        "v 1\nfolder \nuid 01\nuv 1\nid <a@b.c>\n",
        "v 1\nfolder \nuid 4294967296\nuv 1\nid <a@b.c>\n",
        "v 1\nfolder \nuid 1\nuv 1\nid <a@b.c> <d@e.f>\n",
        "v 1\nfolder \nuid 1\nuv 1\nid <a@b.c>\nextra\n",
        "v 1\nfolder \nuid 1\nuv 1\nid <a@b.c>",
        "v 1\nfolder \nuv 1\nuid 1\nid <a@b.c>\n",
        "",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(!mail_reply_mark_parse(bad[i], strlen(bad[i]), &back));
    CHECK(mail_reply_mark_parse("v 1\nfolder \nuid 4294967295\nuv 1\nid <a@b.c>\n", 43, &back));
    CHECK_EQ(back.uid, 4294967295u);
    m.uid = 0;
    CHECK_EQ(mail_reply_mark_format(&m, text, sizeof(text)), 0u);
}

TEST(the_mark_of_a_path) {
    mail_reply_mark_t m;
    memset(&m, 0, sizeof(m));
    CHECK(mail_reply_mark_of_path("/var/mail", "t1", "/var/mail/t1/cur/42.7.sos:2,", &m));
    CHECK(m.folder[0] == '\0' && m.uid == 42 && m.uidvalidity == 7);
    CHECK(mail_reply_mark_of_path("/var/mail", "t1", "/var/mail/t1/.Recur/cur/5.9.sos:2,RS", &m));
    CHECK_STR(m.folder, ".Recur");
    CHECK(m.uid == 5 && m.uidvalidity == 9);
    // The characters FAT refused are a folder name's own since #1230 (folder.h): a reply in such
    // a folder gets its mark like any other, and the mark is written and read back.
    static const char *const names[] = {".a\\b", ".Lists.a\\b", ".x:y", ".what?", ".a*b <c> |d",
                                        ". ends in a space ", ".50%25"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        char path[160], text[MAIL_REPLY_MARK_MAX];
        mail_reply_mark_t back;
        snprintf(path, sizeof(path), "/var/mail/t1/%s/cur/8.3.sos:2,S", names[i]);
        memset(&m, 0, sizeof(m));
        CHECK(mail_reply_mark_of_path("/var/mail", "t1", path, &m));
        CHECK_STR(m.folder, names[i]);
        CHECK(m.uid == 8 && m.uidvalidity == 3);
        snprintf(m.message_id, sizeof(m.message_id), "<a@b>");
        size_t n = mail_reply_mark_format(&m, text, sizeof(text));
        CHECK(n > 0 && mail_reply_mark_parse(text, n, &back));
        CHECK_STR(back.folder, names[i]);
    }
    static const char *bad[] = {
        "/var/mail/t2/cur/42.7.sos",            // another account
        "/var/mail/t1x/cur/42.7.sos",
        "/var/mail/t1/new/42.7.sos",
        "/var/mail/t1/.a/.b/cur/42.7.sos",      // two levels
        "/var/mail/t1/x/cur/42.7.sos",          // not a Maildir++ name
        "/var/mail/t1/.a/xcur/42.7.sos",
        "/var/mail/t1/cur/notes.txt",
        "/var/mail/t1/cur/0.7.sos",
        "/var/mail/t1/cur/",
        "/var/mail/t1",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(!mail_reply_mark_of_path("/var/mail", "t1", bad[i], &m));
}

TEST_MAIN(
    RUN(address_lists);
    RUN(who_it_goes_to);
    RUN(a_message_the_account_sent);
    RUN(addresses_left_out);
    RUN(subject);
    RUN(message_ids);
    RUN(attribution);
    RUN(the_quote);
    RUN(the_quote_cut);
    RUN(the_head_without_memory);
    RUN(the_mark);
    RUN(the_mark_of_a_path);
)
