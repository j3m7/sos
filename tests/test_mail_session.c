// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/proto/session.c: an IMAP session against a scripted server (docs/design/email-sync.md §3):
// the exact bytes the client sends, the failures it reports, and that the credentials are gone
// once sent.

#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>

#include "proto/session.h"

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

// Ended by us mid-command (#439: a batch cut short): DONE at once, nothing more read or sent,
// no error, and a hold doesn't outlive it.
TEST(an_abort_ends_it_at_once) {
    reset();
    start();
    say(GREETING_CAPS);
    run();
    took();
    say("a1 OK [CAPABILITY IMAP4rev1] in\r\n");
    CHECK_EQ(run(), MAIL_S_READY);
    imap_cmd_t *c = mail_session_command(&s, "UID");
    CHECK(c != NULL);
    imap_cmd_raw(c, "FETCH 1:* (UID BODY.PEEK[])");
    CHECK(mail_session_send(&s, now));
    CHECK_EQ(run(), MAIL_S_BUSY);
    took();
    say("* 1 FETCH (UID 5 BODY[] {100000}\r\nabc");         // a long answer, never finished
    run();
    mail_session_hold(&s);
    mail_session_abort(&s, "cut short");
    CHECK_EQ(s.st, MAIL_S_DONE);
    CHECK(!mail_session_held(&s));
    CHECK(!strcmp(mail_session_error(&s), ""));
    CHECK(!strcmp(mail_session_text(&s), "cut short"));
    say("def");
    CHECK_EQ(run(), MAIL_S_DONE);
    CHECK(!strcmp(took(), ""));                             // no LOGOUT, nothing else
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

// The caller hasn't the password: something else writes the credentials.
static int login_says;
static unsigned logins;
static int login(void *ctx) {
    if (login_says > 0) {
        logins++;
        size_t w = srv.wchunk;
        srv.wchunk = 0;
        CHECK_EQ(srv_write(ctx, (const uint8_t *)B64, strlen(B64)), (int)strlen(B64));
        srv.wchunk = w;
    }
    return login_says;
}

TEST(a_login_by_someone_else) {
    for (int ir = 0; ir < 2; ir++)
        for (size_t chunk = 0; chunk < 2; chunk++) {
            reset();
            logins = 0;
            login_says = 0;             // not now
            srv.chunk = srv.wchunk = chunk;
            mail_session_start_login(&s, &io, login, now);
            say(ir ? GREETING_CAPS : "* OK [CAPABILITY IMAP4rev1 AUTH=PLAIN] ready\r\n");
            CHECK_EQ(run(), MAIL_S_AUTH);
            CHECK(!strcmp(took(), ir ? "a1 AUTHENTICATE PLAIN " : "a1 AUTHENTICATE PLAIN\r\n"));
            CHECK_EQ(mail_session_sending(&s), ir);
            if (!ir) {
                say("+ \r\n");
                CHECK_EQ(run(), MAIL_S_AUTH);
                CHECK(!strcmp(took(), "") && mail_session_sending(&s));
            }
            login_says = 1;
            CHECK_EQ(run(), MAIL_S_AUTH);
            CHECK(!strcmp(took(), B64 "\r\n"));
            CHECK(!mail_session_sending(&s));
            say("+ \r\n");              // again: it is cancelled, not sent twice
            CHECK_EQ(run(), MAIL_S_AUTH);
            CHECK(!strcmp(took(), "*\r\n"));
            say("a1 OK [CAPABILITY IMAP4rev1] in\r\n");
            CHECK_EQ(run(), MAIL_S_READY);
            CHECK_EQ(logins, 1u);
        }
    reset();
    login_says = -1;
    mail_session_start_login(&s, &io, login, now);
    say(GREETING_CAPS);
    CHECK_EQ(run(), MAIL_S_FAILED);
    CHECK(!strcmp(mail_session_error(&s), "the login couldn't be sent"));
    reset();                            // an answer while it is still to be sent
    login_says = 0;
    mail_session_start_login(&s, &io, login, now);
    say(GREETING_CAPS);
    CHECK_EQ(run(), MAIL_S_AUTH);
    say("a1 OK in\r\n");
    CHECK_EQ(run(), MAIL_S_FAILED);
    CHECK(!strcmp(mail_session_error(&s), "the server answered before the command had been sent"));
    CHECK(!mail_session_sending(&s));
    reset();                            // ended by us before it went
    mail_session_start_login(&s, &io, login, now);
    say(GREETING_CAPS);
    CHECK_EQ(run(), MAIL_S_AUTH);
    CHECK(mail_session_sending(&s));
    mail_session_abort(&s, "no more");
    CHECK(!mail_session_sending(&s));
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

// #532 (F138): after the login, an answer that drips in a byte every few seconds never goes
// silent; the floor (1 KB in 2 minutes) ends it. A quick answer is untouched.
TEST(a_dripping_answer_after_login_meets_the_floor) {
    reset();
    start();
    say(GREETING_CAPS);
    run();
    say("a1 OK [CAPABILITY IMAP4rev1] in\r\n");
    CHECK_EQ(run(), MAIL_S_READY);
    now += 10 * MAIL_SESSION_FLOOR_MS;              // a long idle while ready doesn't count
    imap_cmd_t *c = mail_session_command(&s, "NOOP");
    CHECK(c != NULL);
    CHECK(mail_session_send(&s, now));
    CHECK_EQ(run(), MAIL_S_BUSY);
    mail_state_t st = MAIL_S_BUSY;
    unsigned secs = 0;
    while (st == MAIL_S_BUSY && secs < 400) {
        now += 5000;                                // a byte every 5 s: never silent
        secs += 5;
        say("*");
        st = mail_session_step(&s, now);
    }
    CHECK_EQ(st, MAIL_S_FAILED);
    CHECK(!strcmp(mail_session_error(&s),
                  "the server's answer came too slowly: under 1 KB in 2 minutes"));
    CHECK(secs <= MAIL_SESSION_FLOOR_MS / 1000 + 5);
}

// --- the work after login ---

static struct {
    int lists, items;
    char last_list[64];
    char delim;
    unsigned attrs;
    uint64_t messages;
} got;

static void w_list(void *ctx, unsigned attrs, char delim, const char *name, size_t n, bool cut) {
    (void)ctx;
    (void)cut;
    got.lists++;
    got.attrs = attrs;
    got.delim = delim;
    snprintf(got.last_list, sizeof(got.last_list), "%.*s", (int)n, name);
}

static void w_item(void *ctx, const char *mailbox, const char *item, uint64_t value) {
    (void)ctx;
    (void)mailbox;
    got.items++;
    if (!strcmp(item, "MESSAGES"))
        got.messages = value;
}

static const imap_handler_t work = {.list = w_list, .status_item = w_item};

static void ready(const char *caps) {
    reset();
    memset(&got, 0, sizeof(got));
    start();
    say(GREETING_CAPS);
    run();
    char line[160];
    snprintf(line, sizeof(line), "a1 OK [CAPABILITY %s] in\r\n", caps);
    say(line);
    CHECK_EQ(run(), MAIL_S_READY);
    took();
    mail_session_handler(&s, &work, NULL);
}

TEST(a_command_and_its_data) {
    ready("IMAP4rev1");
    imap_cmd_t *c = mail_session_command(&s, "LIST");
    CHECK(c != NULL);
    imap_cmd_string(c, "", 0);
    imap_cmd_string(c, "*", 1);
    CHECK(mail_session_send(&s, now));
    CHECK_EQ(s.st, MAIL_S_BUSY);
    CHECK(mail_session_command(&s, "NOOP") == NULL);     // one at a time
    CHECK(!strcmp(took(), "a2 LIST \"\" \"*\"\r\n"));
    say("* LIST (\\HasNoChildren) \"/\" \"INBOX\"\r\n"
        "* LIST (\\HasNoChildren \\Sent) \"/\" \"[Gmail]/Sent Mail\"\r\n"
        "a2 OK done\r\n");
    CHECK_EQ(run(), MAIL_S_READY);
    CHECK_EQ(got.lists, 2);
    CHECK(!strcmp(got.last_list, "[Gmail]/Sent Mail"));
    CHECK(got.attrs & IMAP_LIST_SENT);
    CHECK_EQ(got.delim, '/');
    CHECK_EQ(mail_session_result(&s), IMAP_OK);
    c = mail_session_command(&s, "STATUS");
    imap_cmd_string(c, "INBOX", 5);
    imap_cmd_raw(c, "(MESSAGES UNSEEN)");
    CHECK(mail_session_send(&s, now));
    CHECK(!strcmp(took(), "a3 STATUS \"INBOX\" (MESSAGES UNSEEN)\r\n"));
    say("* STATUS \"INBOX\" (MESSAGES 24012 UNSEEN 12)\r\na3 OK\r\n");
    CHECK_EQ(run(), MAIL_S_READY);
    CHECK_EQ(got.messages, 24012);
    CHECK_EQ(got.items, 2);
    c = mail_session_command(&s, "STATUS");                    // a NO is a result, not a failure
    imap_cmd_string(c, "Gone", 4);
    imap_cmd_raw(c, "(MESSAGES)");
    mail_session_send(&s, now);
    say("a4 NO [NONEXISTENT] no such folder\r\n");
    CHECK_EQ(run(), MAIL_S_READY);
    CHECK_EQ(mail_session_result(&s), IMAP_NO);
    CHECK(!strcmp(mail_session_text(&s), "no such folder"));
}

TEST(a_literal_waits_for_the_plus) {
    ready("IMAP4rev1");                                        // no LITERAL+
    imap_cmd_t *c = mail_session_command(&s, "STATUS");
    imap_cmd_string(c, "caf\xc3\xa9", 5);                    // 8-bit: a literal
    imap_cmd_raw(c, "(MESSAGES)");
    CHECK(mail_session_send(&s, now));
    CHECK(!strcmp(took(), "a2 STATUS {5}\r\n"));
    CHECK_EQ(run(), MAIL_S_BUSY);
    CHECK_EQ(srv.out_len, 0);                                  // held until the "+"
    say("+ go ahead\r\n");
    CHECK_EQ(run(), MAIL_S_BUSY);
    CHECK(!strcmp(took(), "caf\xc3\xa9 (MESSAGES)\r\n"));
    say("a2 OK\r\n");
    CHECK_EQ(run(), MAIL_S_READY);

    c = mail_session_command(&s, "STATUS");                    // refused before the literal
    imap_cmd_string(c, "caf\xc3\xa9", 5);
    imap_cmd_raw(c, "(MESSAGES)");
    mail_session_send(&s, now);
    took();
    say("a3 NO too long\r\n");
    CHECK_EQ(run(), MAIL_S_READY);
    CHECK_EQ(mail_session_result(&s), IMAP_NO);
    CHECK_EQ(srv.out_len, 0);                                  // the rest never went
    CHECK_EQ(s.out_len, 0);

    say("+ more\r\n");                                       // a "+" with nothing waiting
    CHECK_EQ(run(), MAIL_S_FAILED);
}

TEST(literal_plus_sends_at_once) {
    ready("IMAP4rev1 LITERAL+");
    imap_cmd_t *c = mail_session_command(&s, "STATUS");
    imap_cmd_string(c, "caf\xc3\xa9", 5);
    imap_cmd_raw(c, "(MESSAGES)");
    mail_session_send(&s, now);
    CHECK(!strcmp(took(), "a2 STATUS {5+}\r\ncaf\xc3\xa9 (MESSAGES)\r\n"));
    say("+ unexpected\r\n");
    CHECK_EQ(run(), MAIL_S_FAILED);
    CHECK(!strcmp(mail_session_error(&s), "the server asked for more than the command has"));
}

// --- APPEND with a streamed literal (email-send.md §5.3) -----------------------------------------

static char lit_msg[2048];
static size_t lit_len, lit_pos;
static const char *lit_why;

static int lit_read(void *ctx, uint8_t *buf, size_t cap) {
    (void)ctx;
    size_t n = lit_len - lit_pos < cap ? lit_len - lit_pos : cap;
    memcpy(buf, lit_msg + lit_pos, n);
    lit_pos += n;
    return (int)n;
}

static const char *lit_check(void *ctx) {
    (void)ctx;
    return lit_why;
}

static const mail_source_t lit_src = {lit_read, lit_check, NULL};

// A message of n bytes; the source will give `give` of them (n: all, as declared).
static void lit_message(size_t n, size_t give) {
    for (size_t i = 0; i < sizeof(lit_msg); i++)
        lit_msg[i] = (char)('a' + i % 26);
    memcpy(lit_msg, "Subject: x\r\n\r\n", 15);
    lit_len = give;
    lit_pos = 0;
    lit_why = NULL;
    (void)n;
}

TEST(append_waits_for_the_plus) {
    ready("IMAP4rev1");
    lit_message(1300, 1300);
    CHECK(mail_session_append(&s, "Sent", 4, "(\\Seen)", 1300, &lit_src, now));
    CHECK(!strcmp(took(), "a2 APPEND \"Sent\" (\\Seen) {1300}\r\n"));
    CHECK_EQ(run(), MAIL_S_BUSY);
    CHECK_EQ(srv.out_len, 0);                                  // held until the "+"
    say("+ ready\r\n");
    CHECK_EQ(run(), MAIL_S_BUSY);
    CHECK_EQ(srv.out_len, 1302);                               // the literal and the CRLF
    CHECK(!memcmp(srv.out, lit_msg, 1300) && !memcmp(srv.out + 1300, "\r\n", 2));
    took();
    say("a2 OK [APPENDUID 1 9] done\r\n");
    CHECK_EQ(run(), MAIL_S_READY);
    CHECK_EQ(mail_session_result(&s), IMAP_OK);
    CHECK_EQ(s.lit, LIT_NONE);

    lit_message(40, 40);                                       // refused before the literal
    CHECK(mail_session_append(&s, "[Gmail]/Sent Mail", 17, NULL, 40, &lit_src, now));
    CHECK(!strcmp(took(), "a3 APPEND \"[Gmail]/Sent Mail\" {40}\r\n"));
    say("a3 NO [TRYCREATE] no such folder\r\n");
    CHECK_EQ(run(), MAIL_S_READY);
    CHECK_EQ(mail_session_result(&s), IMAP_NO);
    CHECK_EQ(srv.out_len, 0);                                  // no byte of it went
    CHECK_EQ(lit_pos, 0);
    CHECK(!mail_session_append(&s, "Sent", 4, NULL, 0, &lit_src, now));     // nothing to add
    CHECK_EQ(s.st, MAIL_S_READY);
}

TEST(append_with_literal_plus) {
    ready("IMAP4rev1 LITERAL+");
    lit_message(600, 600);
    CHECK(mail_session_append(&s, "Sent", 4, "(\\Seen)", 600, &lit_src, now));
    CHECK_EQ(run(), MAIL_S_BUSY);
    CHECK(!strncmp(srv.out, "a2 APPEND \"Sent\" (\\Seen) {600+}\r\n", 33));
    CHECK_EQ(srv.out_len, 33 + 602);
    CHECK(!memcmp(srv.out + 33, lit_msg, 600));
    took();
    say("a2 OK done\r\n");
    CHECK_EQ(run(), MAIL_S_READY);
}

// An 8-bit folder name is a literal of its own: its "+" first, then the message's.
TEST(append_after_a_folder_literal) {
    ready("IMAP4rev1");
    lit_message(100, 100);
    CHECK(mail_session_append(&s, "Envoy\xc3\xa9s", 8, NULL, 100, &lit_src, now));
    CHECK(!strcmp(took(), "a2 APPEND {8}\r\n"));
    say("+ name\r\n");
    CHECK_EQ(run(), MAIL_S_BUSY);
    CHECK(!strcmp(took(), "Envoy\xc3\xa9s {100}\r\n"));      // the message still waits
    say("+ message\r\n");
    CHECK_EQ(run(), MAIL_S_BUSY);
    CHECK_EQ(srv.out_len, 102);
    took();
    say("a2 OK\r\n");
    CHECK_EQ(run(), MAIL_S_READY);
}

// The bytes aren't the ones confirmed: the literal stops one byte short, the session fails, and
// the server never sees the command end.
TEST(append_refused_before_the_last_byte) {
    ready("IMAP4rev1");
    lit_message(1300, 1300);
    lit_why = "the message changed on the card after it was built";
    CHECK(mail_session_append(&s, "Sent", 4, NULL, 1300, &lit_src, now));
    took();
    say("+ ok\r\n");
    CHECK_EQ(run(), MAIL_S_FAILED);
    CHECK_EQ(srv.out_len, 1299);                               // one short, no CRLF
    CHECK(strstr(mail_session_error(&s), "changed on the card") != NULL);

    ready("IMAP4rev1");                                        // longer than declared
    lit_message(500, 505);
    CHECK(mail_session_append(&s, "Sent", 4, NULL, 500, &lit_src, now));
    took();
    say("+ ok\r\n");
    CHECK_EQ(run(), MAIL_S_FAILED);
    CHECK_EQ(srv.out_len, 499);
    CHECK(strstr(mail_session_error(&s), "more than the literal's size") != NULL);

    ready("IMAP4rev1");                                        // shorter
    lit_message(500, 495);
    CHECK(mail_session_append(&s, "Sent", 4, NULL, 500, &lit_src, now));
    took();
    say("+ ok\r\n");
    CHECK_EQ(run(), MAIL_S_FAILED);
    CHECK(srv.out_len < 500);
    CHECK(strstr(mail_session_error(&s), "ended short") != NULL);
}

TEST(append_cut_in_the_middle) {
    ready("IMAP4rev1");                                        // the server speaks mid-literal
    lit_message(1300, 1300);
    CHECK(mail_session_append(&s, "Sent", 4, NULL, 1300, &lit_src, now));
    took();
    srv.wlimit = srv.wtotal + 700;                             // the transport stalls part-way
    say("+ ok\r\n");
    CHECK_EQ(run(), MAIL_S_BUSY);
    CHECK(srv.out_len >= 512 && srv.out_len < 1300);
    say("a2 NO quota\r\n");
    CHECK_EQ(run(), MAIL_S_FAILED);
    CHECK(strstr(mail_session_error(&s), "answered") != NULL);    // before the literal ended
    srv.wlimit = 0;

    ready("IMAP4rev1");                                        // the connection drops
    lit_message(1300, 1300);
    CHECK(mail_session_append(&s, "Sent", 4, NULL, 1300, &lit_src, now));
    took();
    srv.wlimit = srv.wtotal + 700;
    say("+ ok\r\n");
    CHECK_EQ(run(), MAIL_S_BUSY);
    srv.write_fails = true;
    srv.wlimit = 0;
    CHECK_EQ(run(), MAIL_S_FAILED);
    srv.write_fails = false;
}

TEST(a_bad_command_fails_the_session) {
    ready("IMAP4rev1");
    imap_cmd_t *c = mail_session_command(&s, "STATUS");
    imap_cmd_string(c, "a\0b", 3);                            // a NUL can't be sent
    CHECK(!mail_session_send(&s, now));
    CHECK_EQ(s.st, MAIL_S_FAILED);
}

int main(void) {
    RUN(a_dripping_answer_after_login_meets_the_floor);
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
    RUN(a_login_by_someone_else);
    RUN(a_stalled_write_then_the_rest);
    RUN(a_dripping_server_meets_the_login_deadline);
    RUN(a_command_and_its_data);
    RUN(a_literal_waits_for_the_plus);
    RUN(literal_plus_sends_at_once);
    RUN(append_waits_for_the_plus);
    RUN(append_with_literal_plus);
    RUN(append_after_a_folder_literal);
    RUN(append_refused_before_the_last_byte);
    RUN(append_cut_in_the_middle);
    RUN(a_bad_command_fails_the_session);
    RUN(an_abort_ends_it_at_once);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
