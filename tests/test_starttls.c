// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/proto/starttls.c (docs/design/email.md §10): what goes out in the clear is two fixed lines
// and nothing else, whatever the server says; it agrees only on the server's 220 to STARTTLS
// with nothing behind it; every other answer ends it. Then smtp.c from after the greeting
// (smtp_start_greeted()) against tests/smtp_fake_server.c.

#include <stdio.h>
#include <string.h>

#include "proto/smtp.h"
#include "proto/starttls.h"
#include "smtp_fake_server.h"

#include "test.h"

#define CHECK_STR(got, want) CHECK(!strcmp(got, want))

#define SENT "EHLO [127.0.0.1]\r\nSTARTTLS\r\n"
#define HI   "220 mx.example ESMTP\r\n"
#define CAPS "250-mx.example\r\n250-SIZE 1000\r\n250-STARTTLS\r\n250 8BITMIME\r\n"
#define GO   "220 2.0.0 ready\r\n"

// The server's side: script[i] is said once i commands have arrived whole.
static const char *script[3];
static size_t said, rpos;               // answers given out whole; bytes of the one going out
static char sent[256];
static size_t sent_len, rchunk, wchunk;
static bool blocked;                    // writes find no room
static bool hang_up;                    // close when there's nothing more to say

static size_t commands(void) {
    size_t n = 0;
    for (size_t i = 0; i < sent_len; i++)
        n += sent[i] == '\n';
    return n;
}

static int rd(void *ctx, uint8_t *buf, size_t cap) {
    (void)ctx;
    if (said >= 3 || said > commands() || !script[said])
        return hang_up ? -1 : 0;
    size_t n = strlen(script[said]) - rpos;
    if (n > cap)
        n = cap;
    if (rchunk && n > rchunk)
        n = rchunk;
    memcpy(buf, script[said] + rpos, n);
    rpos += n;
    if (!script[said][rpos]) {
        said++;
        rpos = 0;
    }
    return (int)n;
}

static int wr(void *ctx, const uint8_t *buf, size_t n) {
    (void)ctx;
    if (blocked)
        return 0;
    if (wchunk && n > wchunk)
        n = wchunk;
    CHECK(sent_len + n < sizeof(sent));
    memcpy(sent + sent_len, buf, n);
    sent_len += n;
    sent[sent_len] = '\0';
    return (int)n;
}

static starttls_t s;

static starttls_state_t talk(const char *hi, const char *caps, const char *go) {
    script[0] = hi;
    script[1] = caps;
    script[2] = go;
    said = rpos = sent_len = 0;
    sent[0] = '\0';
    static const mail_io_t io = {rd, wr, NULL};
    starttls_start(&s, &io);
    CHECK_STR(starttls_error(&s), "");
    for (int i = 0; i < 2000 && s.st != STARTTLS_GO && s.st != STARTTLS_FAILED; i++)
        starttls_step(&s);
    CHECK(!strncmp(sent, SENT, sent_len));          // never anything else
    CHECK((s.st == STARTTLS_FAILED) == (starttls_error(&s)[0] != '\0'));
    return s.st;
}

static bool refused(const char *hi, const char *caps, const char *go, const char *why) {
    bool ok = talk(hi, caps, go) == STARTTLS_FAILED && strstr(starttls_error(&s), why);
    if (!ok)
        fprintf(stderr, "state %d, error '%s', wanted '%s'\n", (int)s.st, starttls_error(&s), why);
    return ok;
}

TEST(a_server_with_starttls_agrees) {
    for (rchunk = 0; rchunk < 30; rchunk++)
        for (wchunk = 0; wchunk < 5; wchunk++) {
            CHECK_EQ(talk(HI, CAPS, GO), STARTTLS_GO);
            CHECK_STR(sent, SENT);
        }
    rchunk = wchunk = 0;
    CHECK_EQ(talk("220-one\r\n220 two\r\n", "250-x\r\n250 starttls\r\n", "220\r\n"), STARTTLS_GO);
    CHECK_EQ(starttls_step(&s), STARTTLS_GO);       // and does nothing more
    CHECK_STR(sent, SENT);
}

// Someone on the way took the offer out, or the server never had it: nothing past EHLO goes out.
TEST(without_the_offer_nothing_more_goes_out) {
    static const char *const caps[] = {
        "250 mx.example\r\n", "250-mx\r\n250 SIZE 1\r\n", "250-mx\r\n250 XXXXXXXX\r\n",
        "250-STARTTLS\r\n250 SIZE 1\r\n",           // the first line is the server's name
        "250 STARTTLS\r\n",
        "250-mx\r\n250-STARTTLSX\r\n250 X STARTTLS\r\n",
        "250-mx\r\n250 AUTH PLAIN LOGIN\r\n",
    };
    for (size_t i = 0; i < sizeof(caps) / sizeof(caps[0]); i++) {
        CHECK(refused(HI, caps[i], GO, "no STARTTLS"));
        CHECK_STR(sent, "EHLO [127.0.0.1]\r\n");
    }
}

TEST(every_other_answer_ends_it) {
    CHECK(refused("554 go away\r\n", CAPS, GO, "refused the connection: go away"));
    CHECK_STR(sent, "");
    CHECK(refused("250 hello\r\n", CAPS, GO, "refused the connection"));
    CHECK(refused(HI, "501 no literals\r\n", GO, "refused EHLO: no literals"));
    CHECK(refused(HI, "221 bye\r\n", GO, "refused EHLO"));
    static const char *const no[] = {"454 not now\r\n", "500 what\r\n", "502 no\r\n", "250 ok\r\n",
                                     "221 bye\r\n", "235 welcome\r\n", "354 go\r\n"};
    for (size_t i = 0; i < sizeof(no) / sizeof(no[0]); i++)
        CHECK(refused(HI, CAPS, no[i], "refused to start TLS"));
    CHECK(refused(HI, CAPS, "+OK\r\n", "can't be read"));
    CHECK(refused("HTTP/1.1 400 Bad Request\r\n", CAPS, GO, "can't be read"));
    CHECK(refused("\x15\x03\x01\r\n", CAPS, GO, "can't be read"));      // TLS from the start
    static char endless[4096];
    memset(endless, 'a', sizeof(endless) - 1);
    memcpy(endless, "220 ", 4);
    CHECK(refused(endless, CAPS, GO, "too long"));
}

// Bytes behind an answer, in the same read: above all those behind the last one, which would
// otherwise pass for the first words of the server TLS then vouches for.
TEST(anything_behind_an_answer_ends_it) {
    CHECK(refused(HI "250 x\r\n", CAPS, GO, "sent more than its answer"));
    CHECK(refused(HI, CAPS "250 more\r\n", GO, "sent more than its answer"));
    for (rchunk = 1; rchunk < 20; rchunk++)         // apart: these fail then or at the next answer
        CHECK(refused(HI, CAPS "554 more\r\n", GO, ""));
    rchunk = 0;
    CHECK(refused(HI, CAPS, GO "250-x\r\n250 AUTH PLAIN\r\n", "sent more than its answer"));
    CHECK(refused(HI, CAPS, GO "\r\n", "sent more than its answer"));
    CHECK(refused(HI, CAPS, GO "2", "sent more than its answer"));
    CHECK_STR(sent, SENT);
}

// Cut anywhere, then closed or silent: never agreed. (Silence ends by the connection's deadline.)
TEST(a_server_cut_short_never_agrees) {
    static const char *const whole[] = {HI, CAPS, GO};
    for (int close = 0; close < 2; close++)
        for (int part = 0; part < 3; part++)
            for (size_t n = 0; n < strlen(whole[part]); n++) {
                char cut[128];
                snprintf(cut, sizeof(cut), "%.*s", (int)n, whole[part]);
                hang_up = close;
                starttls_state_t st = talk(part == 0 ? cut : HI, part == 0 ? NULL : part == 1 ? cut : CAPS,
                                           part == 2 ? cut : NULL);
                hang_up = false;
                CHECK(st != STARTTLS_GO);
                CHECK_EQ(st == STARTTLS_FAILED, close);
            }
}

// An answer to a command that hasn't gone out isn't one.
TEST(an_answer_before_the_command_ends_it) {
    static const mail_io_t io = {rd, wr, NULL};
    script[0] = HI;
    script[1] = CAPS;
    said = rpos = sent_len = 0;
    blocked = true;
    starttls_start(&s, &io);
    CHECK_EQ(starttls_step(&s), STARTTLS_EHLO);     // waits for room
    CHECK_EQ(starttls_step(&s), STARTTLS_EHLO);
    sent_len = 1;                                   // the server speaks as if EHLO had come
    sent[0] = '\n';
    CHECK_EQ(starttls_step(&s), STARTTLS_FAILED);
    CHECK(strstr(starttls_error(&s), "before the command had been sent") != NULL);
    blocked = false;
}

static int wr_fails(void *ctx, const uint8_t *buf, size_t n) {
    (void)ctx;
    (void)buf;
    (void)n;
    return -1;
}

TEST(a_failed_write_ends_it) {
    script[0] = HI;
    said = rpos = sent_len = 0;
    static const mail_io_t io = {rd, wr_fails, NULL};
    starttls_start(&s, &io);
    CHECK_EQ(starttls_step(&s), STARTTLS_FAILED);
    CHECK_STR(starttls_error(&s), "the connection failed");
}

// --- smtp.c after it -----------------------------------------------------------------------------

static smtp_t m;
static fake_smtp_t srv;

static bool starts(const char *text, const char *with) {
    return !strncmp(text, with, strlen(with));
}

static smtp_state_t run(void) {
    uint32_t now = 1000;
    for (int i = 0; i < 1000 && m.st != SMTP_S_READY && m.st != SMTP_S_FAILED; i++)
        smtp_step(&m, now += 10);
    return m.st;
}

TEST(the_login_starts_with_ehlo_and_asks_again) {
    fake_smtp_init(&srv);
    srv.out_len = 0;                                // the greeting was had in the clear
    mail_io_t io = fake_smtp_io(&srv);
    CHECK(smtp_start_greeted(&m, &io, "me@example.com", "secret pw", 9, "example.com", 1000));
    CHECK_EQ(m.caps, 0);
    CHECK_EQ(run(), SMTP_S_READY);
    CHECK(starts(srv.log, "EHLO [127.0.0.1]\nAUTH PLAIN "));

    fake_smtp_init(&srv);                           // the literal refused: the domain, inside TLS
    srv.out_len = 0;
    srv.refuse_literal = true;
    io = fake_smtp_io(&srv);
    CHECK(smtp_start_greeted(&m, &io, "me@example.com", "secret pw", 9, "example.com", 1000));
    CHECK_EQ(run(), SMTP_S_READY);
    CHECK(starts(srv.log, "EHLO [127.0.0.1]\nEHLO example.com\nAUTH PLAIN "));

    fake_smtp_init(&srv);                           // a server that greets again isn't one of these
    io = fake_smtp_io(&srv);
    CHECK(smtp_start_greeted(&m, &io, "me@example.com", "secret pw", 9, "example.com", 1000));
    CHECK_EQ(run(), SMTP_S_FAILED);
    CHECK(!strstr(srv.log, "AUTH"));

    CHECK(!smtp_start_greeted(&m, &io, "", "secret pw", 9, "example.com", 1000));
    CHECK_EQ(m.st, SMTP_S_FAILED);
}

TEST_MAIN(
    RUN(a_server_with_starttls_agrees);
    RUN(without_the_offer_nothing_more_goes_out);
    RUN(every_other_answer_ends_it);
    RUN(anything_behind_an_answer_ends_it);
    RUN(a_server_cut_short_never_agrees);
    RUN(an_answer_before_the_command_ends_it);
    RUN(a_failed_write_ends_it);
    RUN(the_login_starts_with_ehlo_and_asks_again);
)
