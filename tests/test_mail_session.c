// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/mail/session.c: an IMAP session against a scripted server (docs/design/email-sync.md §3):
// the exact bytes the client sends, the failures it reports, and that the credentials are gone
// once sent.

#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>

#include "mail/session.h"

#include "test.h"

#define USER "me@example.com"
#define PW   "secret pw"
#define B64  "AG1lQGV4YW1wbGUuY29tAHNlY3JldCBwdw=="     // "\0" USER "\0" PW

// The scripted server: what it will send (fed `chunk` bytes per read), and what it got.
static struct {
    char in[4096];
    size_t in_len, in_pos;
    size_t chunk;               // bytes per read; 0: all there is
    size_t wchunk;              // bytes per write accepted; 0: all
    bool closed;                // reads fail once `in` is used up
    bool write_fails;
    size_t wlimit;              // total bytes accepted before writes return 0 (0: no limit)
    size_t wtotal;
    char out[4096];
    size_t out_len;
} srv;

static int srv_read(void *ctx, uint8_t *buf, size_t cap) {
    (void)ctx;
    size_t left = srv.in_len - srv.in_pos;
    if (left == 0)
        return srv.closed ? -1 : 0;
    size_t n = left < cap ? left : cap;
    if (srv.chunk && n > srv.chunk)
        n = srv.chunk;
    memcpy(buf, srv.in + srv.in_pos, n);
    srv.in_pos += n;
    return (int)n;
}

static int srv_write(void *ctx, const uint8_t *buf, size_t n) {
    (void)ctx;
    if (srv.write_fails)
        return -1;
    if (srv.wlimit) {
        if (srv.wtotal >= srv.wlimit)
            return 0;                   // would block
        if (n > srv.wlimit - srv.wtotal)
            n = srv.wlimit - srv.wtotal;
        srv.wtotal += n;
    }
    if (srv.wchunk && n > srv.wchunk)
        n = srv.wchunk;
    memcpy(srv.out + srv.out_len, buf, n);
    srv.out_len += n;
    srv.out[srv.out_len] = '\0';
    return (int)n;
}

static const mail_io_t io = {srv_read, srv_write, NULL};
static mail_session_t s;
static uint32_t now;

static void reset(void) {
    memset(&srv, 0, sizeof(srv));
    now = 1000;
}

static void say(const char *text) {
    size_t n = strlen(text);
    memcpy(srv.in + srv.in_len, text, n);
    srv.in_len += n;
}

// Step until nothing changes (a few rounds: byte-at-a-time reads take many).
static mail_state_t run(void) {
    for (int i = 0; i < 4000; i++)
        mail_session_step(&s, now);
    return s.st;
}

// What the client sent since the last call.
static char sent[4096];
static const char *took(void) {
    memcpy(sent, srv.out, srv.out_len + 1);
    srv.out_len = 0;
    srv.out[0] = '\0';
    return sent;
}

static bool nothing_secret_left(void) {
    return !memmem(&s, sizeof(s), PW, strlen(PW)) && !memmem(&s, sizeof(s), B64, 8);
}

static void start(void) {
    CHECK(mail_session_start(&s, &io, USER, PW, strlen(PW), now));
}

#define GREETING_CAPS "* OK [CAPABILITY IMAP4rev1 SASL-IR AUTH=PLAIN AUTH=XOAUTH2 IDLE] ready\r\n"

static void gmail_like(void) {
    start();
    say(GREETING_CAPS);
    CHECK_EQ(run(), MAIL_S_AUTH);
    CHECK(!strcmp(took(), "a1 AUTHENTICATE PLAIN " B64 "\r\n"));
    CHECK(nothing_secret_left());
    say("a1 OK [CAPABILITY IMAP4rev1 UIDPLUS MOVE IDLE SPECIAL-USE] me@example.com authenticated\r\n");
    CHECK_EQ(run(), MAIL_S_READY);
    CHECK(mail_session_caps(&s) & MAIL_CAP_MOVE);
    CHECK(!(mail_session_caps(&s) & MAIL_CAP_SASL_IR));     // the new list replaced the old
    mail_session_logout(&s, now);
    CHECK_EQ(run(), MAIL_S_LOGOUT);
    CHECK(!strcmp(took(), "a2 LOGOUT\r\n"));
    say("* BYE LOGOUT Requested\r\na2 OK 73 good day\r\n");
    CHECK_EQ(run(), MAIL_S_DONE);
    CHECK(nothing_secret_left());
}

TEST(a_login_with_sasl_ir_is_one_line) {
    reset();
    gmail_like();
}

TEST(any_split_gives_the_same_session) {
    reset();
    srv.chunk = 1;
    srv.wchunk = 3;
    gmail_like();
}

TEST(without_caps_or_sasl_ir) {
    reset();
    start();
    say("* OK server ready\r\n");
    CHECK_EQ(run(), MAIL_S_CAPA);
    CHECK(!strcmp(took(), "a1 CAPABILITY\r\n"));
    say("* CAPABILITY IMAP4rev1 AUTH=PLAIN\r\na1 OK done\r\n");
    CHECK_EQ(run(), MAIL_S_AUTH);
    CHECK(!strcmp(took(), "a2 AUTHENTICATE PLAIN\r\n"));
    say("+ \r\n");
    CHECK_EQ(run(), MAIL_S_AUTH);
    CHECK(!strcmp(took(), B64 "\r\n"));
    CHECK(nothing_secret_left());
    say("a2 OK logged in\r\n");                         // no [CAPABILITY]: ask again
    CHECK_EQ(run(), MAIL_S_CAPA);
    CHECK(!strcmp(took(), "a3 CAPABILITY\r\n"));
    say("* CAPABILITY IMAP4rev1 UIDPLUS\r\na3 OK done\r\n");
    CHECK_EQ(run(), MAIL_S_READY);
    CHECK_EQ(mail_session_caps(&s), MAIL_CAP_IMAP4REV1 | MAIL_CAP_UIDPLUS);
}

TEST(a_wrong_password) {
    reset();
    start();
    say(GREETING_CAPS);
    run();
    say("a1 NO [AUTHENTICATIONFAILED] Invalid credentials (Failure)\r\n");
    CHECK_EQ(run(), MAIL_S_FAILED);
    CHECK(!strcmp(mail_session_error(&s), "login refused: Invalid credentials (Failure)"));
    CHECK(nothing_secret_left());
}

TEST(servers_it_wont_log_in_to) {
    static const struct {
        const char *greeting, *error;
    } cases[] = {
        {"* OK [CAPABILITY IMAP4rev1 AUTH=XOAUTH2] hi\r\n",
         "the server doesn't offer password login (AUTH=PLAIN)"},
        {"* OK [CAPABILITY IMAP4rev1 AUTH=PLAIN LOGINDISABLED] hi\r\n",
         "the server refuses logins on this connection (LOGINDISABLED)"},
        {"* OK [CAPABILITY AUTH=PLAIN] hi\r\n", "the server isn't an IMAP4rev1 server"},
        {"* PREAUTH welcome\r\n",
         "the server logged in without asking for the password (PREAUTH); not supported"},
        {"* BYE too many connections\r\n", "the server refused the connection: too many connections"},
        {"* NO go away\r\n", "the server's greeting isn't OK"},
        {"a1 OK [CAPABILITY IMAP4rev1 AUTH=PLAIN] hi\r\n",
         "the server answered a command that wasn't sent"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        reset();
        start();
        say(cases[i].greeting);
        CHECK_EQ(run(), MAIL_S_FAILED);
        if (strcmp(mail_session_error(&s), cases[i].error) != 0)
            printf("  got \"%s\"\n", mail_session_error(&s));
        CHECK(!strcmp(mail_session_error(&s), cases[i].error));
        CHECK_EQ(srv.out_len, 0);                       // nothing sent, credentials least of all
        CHECK(nothing_secret_left());
    }
}

TEST(a_second_challenge_is_cancelled) {
    reset();
    start();
    say("* OK [CAPABILITY IMAP4rev1 AUTH=PLAIN] hi\r\n");
    run();
    took();
    say("+ \r\n");
    run();
    CHECK(!strcmp(took(), B64 "\r\n"));
    say("+ more?\r\n");
    run();
    CHECK(!strcmp(took(), "*\r\n"));
    say("a1 BAD cancelled\r\n");
    CHECK_EQ(run(), MAIL_S_FAILED);
    CHECK(!strcmp(mail_session_error(&s), "the server rejected the login command: cancelled"));
}

TEST(closes_and_silences) {
    reset();
    start();
    say(GREETING_CAPS);
    srv.closed = true;
    CHECK_EQ(run(), MAIL_S_FAILED);
    CHECK(!strcmp(mail_session_error(&s), "the server closed the connection"));
    CHECK(nothing_secret_left());

    reset();                                            // closed after BYE at logout: clean
    gmail_like();
    reset();
    start();
    say(GREETING_CAPS);
    run();
    say("a1 OK [CAPABILITY IMAP4rev1] in\r\n");
    run();
    mail_session_logout(&s, now);
    say("* BYE bye\r\n");
    srv.closed = true;
    CHECK_EQ(run(), MAIL_S_DONE);

    reset();                                            // silence
    start();
    CHECK_EQ(run(), MAIL_S_GREETING);
    now += MAIL_SESSION_TIMEOUT_MS + 1;
    CHECK_EQ(run(), MAIL_S_FAILED);
    CHECK(!strcmp(mail_session_error(&s), "no answer from the server: timed out"));

    reset();                                            // a write that fails
    start();
    srv.write_fails = true;
    say(GREETING_CAPS);
    CHECK_EQ(run(), MAIL_S_FAILED);
    CHECK(nothing_secret_left());
}

TEST(an_unsolicited_bye_when_ready) {
    reset();
    start();
    say(GREETING_CAPS);
    run();
    say("a1 OK [CAPABILITY IMAP4rev1] in\r\n");
    CHECK_EQ(run(), MAIL_S_READY);
    now += 10 * MAIL_SESSION_TIMEOUT_MS;                // idle while ready: no timeout
    CHECK_EQ(run(), MAIL_S_READY);
    say("* BYE shutting down\r\n");
    CHECK_EQ(run(), MAIL_S_FAILED);
    CHECK(!strcmp(mail_session_error(&s), "the server ended the session: shutting down"));
}

TEST(server_texts_are_kept_printable) {
    reset();
    start();
    say(GREETING_CAPS "* OK [ALERT] read \x1b[2Jthis\xc3\xa9 now\r\n");
    run();
    CHECK(!strcmp(mail_session_alert(&s), "read ?[2Jthis?? now"));
    say("a1 NO bad\x07pw\r\n");
    run();
    if (strcmp(mail_session_error(&s), "login refused: bad?pw") != 0)
        printf("  got \"%s\"\n", mail_session_error(&s));
    CHECK(!strcmp(mail_session_error(&s), "login refused: bad?pw"));
}

TEST(credentials_it_cant_send) {
    reset();
    CHECK(!mail_session_start(&s, &io, USER, "a\0b", 3, now));
    CHECK_EQ(s.st, MAIL_S_FAILED);
    CHECK(!mail_session_start(&s, &io, "", PW, strlen(PW), now));
    CHECK(!mail_session_start(&s, &io, USER, PW, 0, now));
    char longpw[MAIL_PASSWORD_MAX + 2];
    memset(longpw, 'x', sizeof(longpw));
    CHECK(!mail_session_start(&s, &io, USER, longpw, MAIL_PASSWORD_MAX + 1, now));
    // The longest of both fits in one AUTHENTICATE line.
    char longuser[MAIL_USER_MAX + 1];
    memset(longuser, 'u', MAIL_USER_MAX);
    longuser[MAIL_USER_MAX] = '\0';
    CHECK(mail_session_start(&s, &io, longuser, longpw, MAIL_PASSWORD_MAX, now));
    say(GREETING_CAPS);
    CHECK_EQ(run(), MAIL_S_AUTH);
    CHECK(srv.out_len > 300);
    mail_session_wipe(&s);
}

TEST(an_answer_before_the_command_went_out) {
    reset();
    srv.wlimit = 10;                    // the AUTHENTICATE line stalls after 10 bytes
    start();
    say(GREETING_CAPS);
    CHECK_EQ(run(), MAIL_S_AUTH);
    say("a1 OK [CAPABILITY IMAP4rev1] in\r\n");
    CHECK_EQ(run(), MAIL_S_FAILED);
    if (strcmp(mail_session_error(&s), "the server answered before the command had been sent"))
        printf("  got \"%s\"\n", mail_session_error(&s));
    CHECK(!strcmp(mail_session_error(&s), "the server answered before the command had been sent"));
    for (size_t i = 0; i < sizeof(s.out); i++)
        if (s.out[i]) {
            CHECK(!"out wiped");
            break;
        }
    CHECK(nothing_secret_left());
}

TEST(a_stalled_write_then_the_rest) {
    reset();
    srv.wlimit = 10;
    start();
    say(GREETING_CAPS);
    CHECK_EQ(run(), MAIL_S_AUTH);
    CHECK_EQ(srv.out_len, 10);
    srv.wlimit = 0;                     // the transport takes the rest
    CHECK_EQ(run(), MAIL_S_AUTH);
    CHECK(!strcmp(took(), "a1 AUTHENTICATE PLAIN " B64 "\r\n"));
    CHECK(nothing_secret_left());
}

TEST(a_dripping_server_meets_the_login_deadline) {
    reset();
    start();
    say("* OK [CAPABILITY IMAP4rev1 AUTH=PLAIN SASL-IR] hi\r\n");
    run();
    // A byte every 20 s keeps it from going silent, but the login can't take forever.
    const char *drip = "* OK still thinking about it\r\n";
    mail_state_t st = MAIL_S_AUTH;
    for (size_t i = 0; drip[i] && st == MAIL_S_AUTH; i++) {
        now += 20000;
        char one[2] = {drip[i], '\0'};
        say(one);
        st = mail_session_step(&s, now);
    }
    CHECK_EQ(st, MAIL_S_FAILED);
    CHECK(!strcmp(mail_session_error(&s), "the login took too long: timed out"));
    CHECK(now - 1000 <= MAIL_SESSION_LOGIN_MS + 20000);
}

int main(void) {
    RUN(a_login_with_sasl_ir_is_one_line);
    RUN(any_split_gives_the_same_session);
    RUN(without_caps_or_sasl_ir);
    RUN(a_wrong_password);
    RUN(servers_it_wont_log_in_to);
    RUN(a_second_challenge_is_cancelled);
    RUN(closes_and_silences);
    RUN(an_unsolicited_bye_when_ready);
    RUN(server_texts_are_kept_printable);
    RUN(credentials_it_cant_send);
    RUN(an_answer_before_the_command_went_out);
    RUN(a_stalled_write_then_the_rest);
    RUN(a_dripping_server_meets_the_login_deadline);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
