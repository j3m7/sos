// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/proto/smtp.c against tests/smtp_fake_server.c (docs/design/email-send.md §5): the commands
// sent, the message as the server receives it, the three outcomes, refusals, the source's check
// before the final dot, timeouts, and that the credentials are gone once sent.

#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>

#include "proto/smtp.h"
#include "smtp_fake_server.h"

#include "test.h"

#define USER "me@example.com"
#define PW   "secret pw"
#define PLAIN_B64 "AG1lQGV4YW1wbGUuY29tAHNlY3JldCBwdw=="

static fake_smtp_t srv;
static smtp_t s;
static uint32_t now;

// The message's source: `msg` handed out in pieces of `piece` bytes; check() says `why`.
static const char *msg;
static size_t msg_len, msg_pos, piece;
static const char *why;
static unsigned checks;

static int src_read(void *ctx, uint8_t *buf, size_t cap) {
    (void)ctx;
    size_t n = msg_len - msg_pos;
    if (n > cap)
        n = cap;
    if (piece && n > piece)
        n = piece;
    memcpy(buf, msg + msg_pos, n);
    msg_pos += n;
    return (int)n;
}

static const char *src_check(void *ctx) {
    (void)ctx;
    checks++;
    return why;
}

static const char *const two[] = {"ana@example.com", "bo@example.org"};

static void source(const char *m) {
    msg = m;
    msg_len = strlen(m);
    msg_pos = 0;
    why = NULL;
    checks = 0;
}

static smtp_state_t run_until(bool (*done)(void), unsigned steps) {
    for (unsigned i = 0; i < steps && !done(); i++) {
        smtp_step(&s, now);
        now += 10;
    }
    return s.st;
}

static bool settled(void) {
    return s.st == SMTP_S_READY || s.st == SMTP_S_DONE || s.st == SMTP_S_FAILED;
}

static void login(void) {
    now = 1000;
    mail_io_t io = fake_smtp_io(&srv);
    CHECK(smtp_start(&s, &io, USER, PW, strlen(PW), "example.com", now));
    run_until(settled, 1000);
}

static smtp_state_t send_msg(const char *const *rcpt, unsigned n) {
    smtp_envelope_t env = {.from = USER, .rcpt = rcpt, .nrcpt = n, .size = (uint32_t)msg_len};
    smtp_body_t body = {src_read, src_check, NULL};
    if (!smtp_send(&s, &env, &body, now))
        return s.st;
    return run_until(settled, 100000);
}

static bool all_zero(const void *p, size_t n) {
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++)
        if (b[i])
            return false;
    return true;
}

TEST(plain_login_and_a_message) {
    fake_smtp_init(&srv);
    login();
    CHECK_EQ(s.st, SMTP_S_READY);
    CHECK(s.caps & SMTP_CAP_SIZE);
    CHECK_EQ(s.size_max, 10485760);
    CHECK(all_zero(s.sasl, sizeof(s.sasl)) && all_zero(s.sasl2, sizeof(s.sasl2)) &&
          all_zero(s.login_user, sizeof(s.login_user)));
    source("Subject: hi\r\n\r\nline one\r\n.starts with a dot\r\n..two\r\nend\r\n");
    CHECK_EQ(send_msg(two, 2), SMTP_S_READY);
    CHECK_EQ(smtp_outcome(&s), SMTP_SENT);
    CHECK(!strcmp(smtp_text(&s), "2.0.0 OK queued as Q123"));
    CHECK_EQ(checks, 1);
    CHECK(!strcmp(srv.log, "EHLO [127.0.0.1]\nAUTH PLAIN " PLAIN_B64 "\n"
                           "MAIL FROM:<me@example.com> SIZE=57\n"
                           "RCPT TO:<ana@example.com>\nRCPT TO:<bo@example.org>\nDATA\n"));
    CHECK_EQ(srv.data_len, msg_len);
    CHECK_MEM(srv.data, msg, msg_len);                  // un-stuffed, it's the message
    smtp_quit(&s, now);
    CHECK_EQ(run_until(settled, 100), SMTP_S_DONE);
}

// smtp_send() copies the rcpt pointers (#481): the envelope is built on a frame that is gone,
// and its stack is overwritten, before RCPT TO goes out. Without the copy, next_rcpt() reads the
// dead array (ASan: stack-use-after-return; here, the poison's pointers).
static const char rcpt_a[] = "ana@example.com", rcpt_b[] = "bo@example.org";

static bool __attribute__((noinline)) send_from_a_dead_frame(void) {
    const char *rcpt[2] = {rcpt_a, rcpt_b};
    smtp_envelope_t env = {.from = USER, .rcpt = rcpt, .nrcpt = 2, .size = (uint32_t)msg_len};
    smtp_body_t body = {src_read, src_check, NULL};
    return smtp_send(&s, &env, &body, now);
}

static void __attribute__((noinline)) overwrite_the_stack(void) {
    volatile const char *junk[512];
    for (size_t i = 0; i < sizeof(junk) / sizeof(junk[0]); i++)
        junk[i] = "mallory@example.net";
    (void)junk[0];
}

TEST(the_envelope_can_be_on_the_callers_stack) {
    fake_smtp_init(&srv);
    login();
    source("Subject: hi\r\n\r\nbody\r\n");
    CHECK(send_from_a_dead_frame());
    overwrite_the_stack();
    CHECK_EQ(run_until(settled, 100000), SMTP_S_READY);
    CHECK_EQ(smtp_outcome(&s), SMTP_SENT);
    CHECK(strstr(srv.log, "RCPT TO:<ana@example.com>\nRCPT TO:<bo@example.org>\nDATA\n") != NULL);
    CHECK(strstr(srv.log, "mallory") == NULL);
    smtp_quit(&s, now);
    CHECK_EQ(run_until(settled, 100), SMTP_S_DONE);
}

TEST(login_mechanism) {
    fake_smtp_init(&srv);
    srv.auth = FAKE_SMTP_LOGIN;
    login();
    CHECK_EQ(s.st, SMTP_S_READY);
    CHECK(!strcmp(srv.log, "EHLO [127.0.0.1]\nAUTH LOGIN\nbWVAZXhhbXBsZS5jb20=\nc2VjcmV0IHB3\n"));
    CHECK(all_zero(s.sasl2, sizeof(s.sasl2)) && all_zero(s.login_user, sizeof(s.login_user)));

    fake_smtp_init(&srv);
    srv.auth = 0;                                       // nothing it can use
    login();
    CHECK_EQ(s.st, SMTP_S_FAILED);
    CHECK(!strcmp(smtp_error(&s), "the server offers no password login"));
    CHECK(all_zero(s.sasl, sizeof(s.sasl)));
}

// The caller hasn't the password: something else writes the credentials.
static int login_says;
static unsigned logins;
static int login_hook(void *ctx, smtp_login_t what) {
    const char *text = what == SMTP_LOGIN_PLAIN ? PLAIN_B64 : "c2VjcmV0IHB3";
    CHECK(what != SMTP_LOGIN_NONE);
    if (login_says > 0) {
        mail_io_t io = fake_smtp_io(ctx);
        size_t w = srv.wchunk;
        logins++;
        srv.wchunk = 0;
        CHECK_EQ(io.write(io.ctx, (const uint8_t *)text, strlen(text)), (int)strlen(text));
        srv.wchunk = w;
    }
    return login_says;
}

static bool login_by_hook(bool greeted) {
    mail_io_t io = fake_smtp_io(&srv);
    if (greeted)
        srv.out_len = srv.out_pos = 0;
    now = 1000;
    logins = 0;
    return smtp_start_login(&s, &io, USER, login_hook, "example.com", greeted, now);
}

TEST(a_login_by_someone_else) {
    for (int plain = 0; plain < 2; plain++)
        for (int greeted = 0; greeted < 2; greeted++)
            for (size_t chunk = 0; chunk < 2; chunk++) {
                fake_smtp_init(&srv);
                srv.auth = plain ? FAKE_SMTP_PLAIN | FAKE_SMTP_LOGIN : FAKE_SMTP_LOGIN;
                srv.chunk = srv.wchunk = chunk;
                login_says = 0;                         // not now
                CHECK(login_by_hook(greeted));
                CHECK_EQ(run_until(settled, 500), SMTP_S_AUTH);
                CHECK(smtp_sending(&s));
                CHECK_EQ(logins, 0u);
                login_says = 1;
                CHECK_EQ(run_until(settled, 1000), SMTP_S_READY);
                CHECK(!smtp_sending(&s));
                CHECK_EQ(logins, 1u);
                CHECK(!strcmp(srv.log, plain ? "EHLO [127.0.0.1]\nAUTH PLAIN " PLAIN_B64 "\n"
                                             : "EHLO [127.0.0.1]\nAUTH LOGIN\nbWVAZXhhbXBsZS5jb20=\nc2VjcmV0IHB3\n"));
                source("a message\r\n");
                CHECK_EQ(send_msg(two, 2), SMTP_S_READY);
                CHECK_EQ(smtp_outcome(&s), SMTP_SENT);
                CHECK_EQ(logins, 1u);
            }
    fake_smtp_init(&srv);
    login_says = -1;
    CHECK(login_by_hook(false));
    CHECK_EQ(run_until(settled, 1000), SMTP_S_FAILED);
    CHECK(!strcmp(smtp_error(&s), "the login couldn't be sent"));
    CHECK(!smtp_sending(&s));
    fake_smtp_init(&srv);                               // an answer while it is still to be sent
    login_says = 0;
    CHECK(login_by_hook(false));
    CHECK_EQ(run_until(settled, 100), SMTP_S_AUTH);
    memcpy(srv.out, "235 in\r\n", 8);
    srv.out_pos = 0;
    srv.out_len = 8;
    CHECK_EQ(run_until(settled, 100), SMTP_S_FAILED);
    CHECK(!strcmp(smtp_error(&s), "the server answered before the command had been sent"));
    fake_smtp_init(&srv);                               // what can't be sent
    mail_io_t io = fake_smtp_io(&srv);
    CHECK(!smtp_start_login(&s, &io, "", login_hook, "example.com", false, now));
    CHECK(!smtp_start_login(&s, &io, USER, login_hook, "a b", false, now));
    CHECK_EQ(s.st, SMTP_S_FAILED);
    CHECK_EQ(srv.log_len, 0u);
}

TEST(a_refused_literal_then_the_domain) {
    fake_smtp_init(&srv);
    srv.refuse_literal = true;
    login();
    CHECK_EQ(s.st, SMTP_S_READY);
    CHECK(!strncmp(srv.log, "EHLO [127.0.0.1]\nEHLO example.com\nAUTH PLAIN ", 45));
}

TEST(a_wrong_password) {
    fake_smtp_init(&srv);
    srv.password = "other";
    login();
    CHECK_EQ(s.st, SMTP_S_FAILED);
    CHECK(!strncmp(smtp_error(&s), "login refused (the app password may have been revoked)", 54));
    fake_smtp_init(&srv);
    srv.password = "other";
    srv.auth = FAKE_SMTP_LOGIN;
    login();
    CHECK_EQ(s.st, SMTP_S_FAILED);
    CHECK(!strncmp(smtp_error(&s), "login refused", 13));
}

TEST(a_refused_recipient_sends_nothing) {
    fake_smtp_init(&srv);
    srv.refuse_rcpt = 1;
    login();
    source("Subject: x\r\n\r\nbody\r\n");
    CHECK_EQ(send_msg(two, 2), SMTP_S_READY);
    CHECK_EQ(smtp_outcome(&s), SMTP_NOT_SENT);
    CHECK_EQ(smtp_refused(&s), 1);
    CHECK(!strcmp(smtp_text(&s), "5.1.1 no such user"));    // not RSET's
    CHECK(strstr(srv.log, "RSET\n") != NULL && !strstr(srv.log, "DATA"));
    CHECK_EQ(srv.messages, 0);
    srv.refuse_rcpt = -1;                               // the session goes on
    source("Subject: x\r\n\r\nbody\r\n");
    CHECK_EQ(send_msg(two, 2), SMTP_S_READY);
    CHECK_EQ(smtp_outcome(&s), SMTP_SENT);
    CHECK_EQ(smtp_refused(&s), -1);

    fake_smtp_init(&srv);
    srv.refuse_mail = true;
    login();
    source("x\r\n");
    CHECK_EQ(send_msg(two, 1), SMTP_S_READY);
    CHECK_EQ(smtp_outcome(&s), SMTP_NOT_SENT);
    CHECK_EQ(smtp_refused(&s), -1);
    CHECK(!strstr(srv.log, "RCPT"));
}

TEST(the_source_refuses_at_the_end) {
    fake_smtp_init(&srv);
    login();
    source("Subject: x\r\n\r\nbody\r\n");
    why = "the message changed on the card after it was built";
    CHECK_EQ(send_msg(two, 1), SMTP_S_FAILED);
    CHECK_EQ(smtp_outcome(&s), SMTP_NOT_SENT);
    CHECK(!strcmp(smtp_error(&s), "not sent: the message changed on the card after it was built"));
    CHECK_EQ(srv.messages, 0);                          // no dot ever reached the server
    CHECK(srv.in_data);
}

TEST(the_dot_without_an_answer) {
    fake_smtp_init(&srv);
    srv.close_after_dot = true;
    login();
    source("Subject: x\r\n\r\nbody\r\n");
    CHECK_EQ(send_msg(two, 1), SMTP_S_FAILED);
    CHECK_EQ(smtp_outcome(&s), SMTP_MAYBE_SENT);

    fake_smtp_init(&srv);
    srv.silent_after_dot = true;
    login();
    source("Subject: x\r\n\r\nbody\r\n");
    smtp_envelope_t env = {.from = USER, .rcpt = two, .nrcpt = 1, .size = 20};
    smtp_body_t body = {src_read, src_check, NULL};
    CHECK(smtp_send(&s, &env, &body, now));
    for (int i = 0; i < 50 && s.st != SMTP_S_DOT; i++)
        smtp_step(&s, now);
    CHECK_EQ(s.st, SMTP_S_DOT);
    smtp_step(&s, now + SMTP_TIMEOUT_MS + 1);           // 2 minutes is not enough to give up
    CHECK_EQ(s.st, SMTP_S_DOT);
    smtp_step(&s, now + SMTP_DOT_TIMEOUT_MS + 1);
    CHECK_EQ(s.st, SMTP_S_FAILED);
    CHECK_EQ(smtp_outcome(&s), SMTP_MAYBE_SENT);
    CHECK(!strcmp(smtp_error(&s), "no answer after the message was sent"));

    fake_smtp_init(&srv);
    srv.dot_code = 554;                                 // answered, and refused
    login();
    source("Subject: x\r\n\r\nbody\r\n");
    CHECK_EQ(send_msg(two, 1), SMTP_S_READY);
    CHECK_EQ(smtp_outcome(&s), SMTP_NOT_SENT);
    CHECK(!strcmp(smtp_text(&s), "5.7.1 rejected"));
    CHECK_EQ(smtp_code(&s), 554);
    CHECK_EQ(smtp_refused_at(&s), SMTP_S_DOT);

    // A 2xx other than 250 is taken; a reply that's neither yes nor no is "maybe sent".
    fake_smtp_init(&srv);
    srv.dot_code = 251;
    login();
    source("x\r\n");
    CHECK_EQ(send_msg(two, 1), SMTP_S_READY);
    CHECK_EQ(smtp_outcome(&s), SMTP_SENT);
    fake_smtp_init(&srv);
    srv.dot_code = 354;
    login();
    source("x\r\n");
    CHECK_EQ(send_msg(two, 1), SMTP_S_FAILED);
    CHECK_EQ(smtp_outcome(&s), SMTP_MAYBE_SENT);
}

// Which step refused, with the server's own code (RSET's 250 doesn't replace it).
TEST(refusals_keep_their_code_and_step) {
    fake_smtp_init(&srv);
    srv.refuse_rcpt = 0;
    login();
    source("x\r\n");
    CHECK_EQ(send_msg(two, 2), SMTP_S_READY);
    CHECK_EQ(smtp_code(&s), 550);
    CHECK_EQ(smtp_refused_at(&s), SMTP_S_RCPT);
    CHECK_EQ(smtp_refused(&s), 0);

    fake_smtp_init(&srv);
    srv.refuse_mail = true;
    login();
    source("x\r\n");
    CHECK_EQ(send_msg(two, 2), SMTP_S_READY);
    CHECK_EQ(smtp_code(&s), 550);
    CHECK_EQ(smtp_refused_at(&s), SMTP_S_MAIL);

    fake_smtp_init(&srv);
    srv.data_code = 451;
    login();
    source("x\r\n");
    CHECK_EQ(send_msg(two, 2), SMTP_S_READY);
    CHECK_EQ(smtp_outcome(&s), SMTP_NOT_SENT);
    CHECK_EQ(smtp_code(&s), 451);
    CHECK_EQ(smtp_refused_at(&s), SMTP_S_DATA);
    srv.data_code = 354;                                // then a good one: nothing refused
    source("x\r\n");
    CHECK_EQ(send_msg(two, 2), SMTP_S_READY);
    CHECK_EQ(smtp_outcome(&s), SMTP_SENT);
    CHECK_EQ(smtp_code(&s), 250);
    CHECK_EQ(smtp_refused_at(&s), SMTP_S_READY);

    // A failed session keeps its own reason when asked to send.
    smtp_abort(&s);
    smtp_envelope_t env = {.from = USER, .rcpt = two, .nrcpt = 1, .size = 3};
    smtp_body_t body = {src_read, src_check, NULL};
    CHECK(!smtp_send(&s, &env, &body, now));
    CHECK(!strcmp(smtp_error(&s), "stopped"));
}

TEST(stopping) {
    fake_smtp_init(&srv);
    login();
    static char big[20000];
    memset(big, 'a', sizeof(big) - 1);
    source(big);
    piece = 100;
    srv.wchunk = 50;
    smtp_envelope_t env = {.from = USER, .rcpt = two, .nrcpt = 1, .size = (uint32_t)msg_len};
    smtp_body_t body = {src_read, src_check, NULL};
    CHECK(smtp_send(&s, &env, &body, now));
    for (int i = 0; i < 50 && s.st != SMTP_S_BODY; i++)
        smtp_step(&s, now);
    smtp_step(&s, now);
    CHECK_EQ(s.st, SMTP_S_BODY);
    smtp_abort(&s);                                     // Ctrl-C in the middle
    CHECK_EQ(smtp_outcome(&s), SMTP_NOT_SENT);
    CHECK(!strcmp(smtp_error(&s), "stopped"));
    piece = 0;

    fake_smtp_init(&srv);
    srv.silent_after_dot = true;
    login();
    source("x\r\n");
    CHECK(smtp_send(&s, &env, &body, now));
    for (int i = 0; i < 50 && s.st != SMTP_S_DOT; i++)
        smtp_step(&s, now);
    smtp_step(&s, now);
    smtp_abort(&s);                                     // after the dot
    CHECK_EQ(smtp_outcome(&s), SMTP_MAYBE_SENT);
}

TEST(the_server_speaks_during_the_message) {
    fake_smtp_init(&srv);
    srv.talk_in_data = true;
    login();
    static char big[20000];
    for (size_t i = 0; i + 1 < sizeof(big); i++)
        big[i] = i % 80 == 79 ? '\n' : 'b';
    source(big);
    srv.wchunk = 100;
    CHECK_EQ(send_msg(two, 1), SMTP_S_FAILED);
    CHECK_EQ(smtp_outcome(&s), SMTP_NOT_SENT);
    CHECK_EQ(srv.messages, 0);
}

TEST(line_ends_and_dots) {
    // Bare LF, bare CR, a dot after each, no line end at the end.
    fake_smtp_init(&srv);
    login();
    source("a\n.b\r.c\r\n.\nlast");
    CHECK_EQ(send_msg(two, 1), SMTP_S_READY);
    CHECK_EQ(smtp_outcome(&s), SMTP_SENT);
    static const char want[] = "a\r\n.b\r\n.c\r\n.\r\nlast\r\n";
    CHECK_EQ(srv.data_len, sizeof(want) - 1);
    CHECK_MEM(srv.data, want, sizeof(want) - 1);
    // An empty message is just the dot.
    source("");
    CHECK_EQ(send_msg(two, 1), SMTP_S_READY);
    CHECK_EQ(smtp_outcome(&s), SMTP_SENT);
    CHECK_EQ(srv.data_len, 0);
}

TEST(a_byte_at_a_time) {
    fake_smtp_init(&srv);
    srv.chunk = 1;
    srv.wchunk = 1;
    piece = 1;
    login();
    CHECK_EQ(s.st, SMTP_S_READY);
    source("Subject: x\r\n\r\n.dot\r\nbody\r\n");
    CHECK_EQ(send_msg(two, 2), SMTP_S_READY);
    CHECK_EQ(smtp_outcome(&s), SMTP_SENT);
    CHECK_EQ(srv.data_len, msg_len);
    CHECK_MEM(srv.data, msg, msg_len);
    piece = 0;
}

TEST(envelopes_it_refuses) {
    fake_smtp_init(&srv);
    login();
    source("x\r\n");
    smtp_body_t body = {src_read, src_check, NULL};
    static const char *const bad[] = {"a b@example.com", "a@example.com>\r\nRCPT TO:<x@y",
                                      "", "a\x01@example.com", "<a@example.com>"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        const char *one[] = {bad[i]};
        smtp_envelope_t env = {.from = USER, .rcpt = one, .nrcpt = 1, .size = 3};
        CHECK(!smtp_send(&s, &env, &body, now));
        CHECK_EQ(s.st, SMTP_S_READY);
        env.from = bad[i];
        env.rcpt = two;
        CHECK(!smtp_send(&s, &env, &body, now));
    }
    const char *many[SMTP_RCPT_MAX + 1];
    for (int i = 0; i <= SMTP_RCPT_MAX; i++)
        many[i] = "a@example.com";
    smtp_envelope_t env = {.from = USER, .rcpt = many, .nrcpt = SMTP_RCPT_MAX + 1, .size = 3};
    CHECK(!smtp_send(&s, &env, &body, now));
    env.nrcpt = 0;
    CHECK(!smtp_send(&s, &env, &body, now));
    env.nrcpt = 1;
    env.size = 10485761;                                // over SIZE
    CHECK(!smtp_send(&s, &env, &body, now));
    CHECK(strstr(smtp_error(&s), "larger than the server takes") != NULL);
    CHECK(!strstr(srv.log, "MAIL"));
}

TEST(credentials_it_cant_send) {
    mail_io_t io = fake_smtp_io(&srv);
    fake_smtp_init(&srv);
    CHECK(!smtp_start(&s, &io, USER, "a\0b", 3, "example.com", 0));
    CHECK(!smtp_start(&s, &io, "", PW, strlen(PW), "example.com", 0));
    CHECK(!smtp_start(&s, &io, USER, PW, strlen(PW), "bad domain", 0));
    CHECK(!smtp_start(&s, &io, USER, PW, 0, "example.com", 0));
    CHECK_EQ(s.st, SMTP_S_FAILED);
}

TEST(silence_and_closing) {
    fake_smtp_init(&srv);
    srv.out_len = 0;                                    // no greeting
    mail_io_t io = fake_smtp_io(&srv);
    now = 0;
    CHECK(smtp_start(&s, &io, USER, PW, strlen(PW), "example.com", now));
    smtp_step(&s, SMTP_LOGIN_MS);                       // the login deadline comes first
    CHECK_EQ(s.st, SMTP_S_GREETING);
    smtp_step(&s, SMTP_LOGIN_MS + 1);
    CHECK_EQ(s.st, SMTP_S_FAILED);
    CHECK(!strcmp(smtp_error(&s), "the login took too long"));

    fake_smtp_init(&srv);                               // silence once logged in, mid-send
    login();
    srv.refuse_rcpt = -2;
    source("x\r\n");
    smtp_envelope_t env = {.from = USER, .rcpt = two, .nrcpt = 1, .size = 3};
    smtp_body_t body = {src_read, src_check, NULL};
    srv.closed = false;
    CHECK(smtp_send(&s, &env, &body, now));
    srv.out_len = srv.out_pos = 0;                      // the server's answer to MAIL is lost
    uint32_t t = now;
    smtp_step(&s, t + SMTP_TIMEOUT_MS);
    CHECK_EQ(s.st, SMTP_S_MAIL);
    smtp_step(&s, t + SMTP_TIMEOUT_MS + 1);
    CHECK_EQ(s.st, SMTP_S_FAILED);
    CHECK(!strcmp(smtp_error(&s), "the server didn't answer in time"));
    CHECK_EQ(smtp_outcome(&s), SMTP_NOT_SENT);

    fake_smtp_init(&srv);
    srv.out_len = 0;
    memcpy(srv.out, "421 4.3.2 going down\r\n", 22);
    srv.out_len = 22;
    login();
    CHECK_EQ(s.st, SMTP_S_FAILED);
    CHECK(!strcmp(smtp_error(&s), "the server is closing the connection: 4.3.2 going down"));
}

// #532 (F139): a reply that trickles in a byte every 10 s never goes silent; it gets no more
// time in all than silence would (SMTP_TIMEOUT_MS).
TEST(a_dripping_reply_meets_its_deadline) {
    fake_smtp_init(&srv);
    login();
    CHECK_EQ(s.st, SMTP_S_READY);
    source("x\r\n");
    smtp_envelope_t env = {.from = USER, .rcpt = two, .nrcpt = 1, .size = 3};
    smtp_body_t body = {src_read, src_check, NULL};
    CHECK(smtp_send(&s, &env, &body, now));
    srv.out_len = srv.out_pos = 0;                  // the server's answer to MAIL: a drip
    static const char reply[] = "250-a very long reply that never seems to end\r\n";
    uint32_t t = now;
    for (size_t i = 0; s.st == SMTP_S_MAIL && i < sizeof(reply) - 1; i++) {
        t += 10000;
        srv.out[srv.out_len++] = reply[i];
        smtp_step(&s, t);
    }
    CHECK_EQ(s.st, SMTP_S_FAILED);
    CHECK(!strcmp(smtp_error(&s), "the server's reply came too slowly"));
    CHECK(t - now <= SMTP_TIMEOUT_MS + 10000);
}

TEST_MAIN(
    RUN(a_dripping_reply_meets_its_deadline);
    RUN(plain_login_and_a_message);
    RUN(the_envelope_can_be_on_the_callers_stack);
    RUN(login_mechanism); RUN(a_login_by_someone_else);
    RUN(a_refused_literal_then_the_domain);
    RUN(a_wrong_password);
    RUN(a_refused_recipient_sends_nothing);
    RUN(the_source_refuses_at_the_end);
    RUN(the_dot_without_an_answer);
    RUN(refusals_keep_their_code_and_step);
    RUN(stopping);
    RUN(the_server_speaks_during_the_message);
    RUN(line_ends_and_dots);
    RUN(a_byte_at_a_time);
    RUN(envelopes_it_refuses);
    RUN(credentials_it_cant_send);
    RUN(silence_and_closing);
)
