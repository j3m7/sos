// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/irc/irc_session.c against a scripted server: the exact lines of the login, with and without
// SASL, a taken nickname, PING both ways, the sending rate, the time limits, how it ends, and that
// the password is gone once sent.

#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>

#include "irc/irc_session.h"

#include "test.h"

#define EQ(a, b) CHECK(!strcmp((a), (b)))
#define PW   "secret pw"
#define B64  "AGFsaWNlAHNlY3JldCBwdw=="      // "\0" "alice" "\0" PW

static struct {
    char in[8192];
    size_t in_len, in_pos, chunk, wchunk;
    bool closed, blocked, broken;
    char out[8192];
    size_t out_len;
} srv;

static int rd(void *ctx, uint8_t *buf, size_t cap) {
    (void)ctx;
    size_t left = srv.in_len - srv.in_pos, n = left < cap ? left : cap;
    if (!left)
        return srv.closed ? -1 : 0;
    if (srv.chunk && n > srv.chunk)
        n = srv.chunk;
    memcpy(buf, srv.in + srv.in_pos, n);
    srv.in_pos += n;
    return (int)n;
}

static int wr(void *ctx, const uint8_t *buf, size_t n) {
    (void)ctx;
    if (srv.broken)
        return -1;
    if (srv.blocked)
        return 0;
    if (srv.wchunk && n > srv.wchunk)
        n = srv.wchunk;
    CHECK(srv.out_len + n < sizeof(srv.out));
    memcpy(srv.out + srv.out_len, buf, n);
    srv.out_len += n;
    srv.out[srv.out_len] = '\0';
    return (int)n;
}

static irc_session_t s;
static uint32_t now;
static char seen[1024];                     // the messages handed over: "CMD/last argument|"

static void on_message(void *ctx, irc_msg_t *m) {
    CHECK(ctx == &srv);
    strcat(seen, m->cmd);
    strcat(seen, "/");
    strcat(seen, m->arg[m->argc ? m->argc - 1 : 0]);
    strcat(seen, "|");
}

static bool start(const char *nick, const char *user, const char *pw) {
    memset(&srv, 0, sizeof(srv));
    seen[0] = '\0';
    now = 5000;
    static const irc_io_t io = {rd, wr, NULL, NULL};
    return irc_session_start(&s, &io, on_message, &srv, nick, user, pw, pw ? strlen(pw) : 0, now);
}

// The server sends `text`; some steps, no time passing. What the client sent since the last one.
static const char *say(const char *text) {
    srv.in_len = srv.in_pos = 0;
    srv.out_len = 0;
    srv.out[0] = '\0';
    CHECK(strlen(text) < sizeof(srv.in));
    strcpy(srv.in, text);
    srv.in_len = strlen(text);
    for (int i = 0; i < 40 || srv.in_pos < srv.in_len; i++)
        if (irc_session_step(&s, now) == IRC_S_FAILED)
            break;
    return srv.out;
}

static bool holds(const void *p, size_t n, const char *what) {
    return memmem(p, n, what, strlen(what)) != NULL;
}

static void welcome(void) {
    CHECK(start("sos", NULL, NULL));
    say("");
    say(":irc.example 001 sos :Welcome\r\n");
    CHECK_EQ(s.st, IRC_S_READY);
    seen[0] = '\0';
}

TEST(login_without_a_password) {
    CHECK(start("sos", NULL, NULL));
    EQ(say(""), "NICK sos\r\nUSER sos 0 * sos\r\n");
    CHECK_EQ(s.st, IRC_S_LOGIN);
    CHECK_EQ(irc_session_send(&s, "JOIN", (const char *[]){"#a"}, 1), IRC_OFFLINE);
    EQ(say(":irc NOTICE * :looking up\r\nPING :abc def\r\n"), "PONG :abc def\r\n");
    EQ(seen, "NOTICE/looking up|");
    EQ(say(":irc 001 SOS9 :Welcome\r\n:irc 005 SOS9 CASEMAPPING=ascii :are\r\n"), "");
    CHECK_EQ(s.st, IRC_S_READY);
    EQ(s.nick, "SOS9");                             // the server's word for who we are
    CHECK(irc_session_is_me(&s, "sos9"));
    CHECK(s.ascii);
}

// A caller that hasn't the password: it sends that line, whole, in as many calls as it needs.
static int login_calls, login_fails_at;
static int login(void *ctx) {
    (void)ctx;
    login_calls++;
    if (login_calls == login_fails_at)
        return -1;
    if (login_calls == 1)
        return wr(NULL, (const uint8_t *)"AUTHENTICATE ", 13) * 0;
    if (login_calls == 2)
        return 0;
    return wr(NULL, (const uint8_t *)"XYZ\r\n", 5);
}

TEST(login_by_the_caller) {
    static const irc_io_t io = {rd, wr, NULL, login}, without = {rd, wr, NULL, NULL};
    CHECK(!irc_session_start(&s, &without, on_message, &srv, "sos", "alice", NULL, 0, now));
    for (login_fails_at = 0; login_fails_at < 3; login_fails_at++) {
        memset(&srv, 0, sizeof srv);
        login_calls = 0;
        CHECK(irc_session_start(&s, &io, on_message, &srv, "sos", "alice", NULL, 0, now));
        EQ(say(""), "CAP LS 302\r\nNICK sos\r\nUSER sos 0 * sos\r\n");
        say(":irc CAP * LS :sasl=PLAIN\r\n:irc CAP sos ACK :sasl\r\n");
        CHECK_EQ(login_calls, 0);
        // A PING comes in the middle: its answer waits for the line's end.
        EQ(say("AUTHENTICATE +\r\nPING :x\r\n"), login_fails_at == 1 ? "" : login_fails_at == 2 ? "AUTHENTICATE " :
                                                  "AUTHENTICATE XYZ\r\nPONG x\r\n");
        CHECK_EQ(s.st, login_fails_at ? IRC_S_FAILED : IRC_S_LOGIN);
        if (login_fails_at) {
            EQ(irc_session_error(&s), "the login couldn't be sent");
            continue;
        }
        CHECK_EQ(login_calls, 3);
        EQ(say("AUTHENTICATE +\r\n:irc 903 sos :ok\r\n"), "CAP END\r\n");
        CHECK_EQ(login_calls, 3);
        say(":irc 001 sos :Welcome\r\n");
        CHECK_EQ(s.st, IRC_S_READY);
    }
}

// A server that asks before it has heard which way: the lines keep their order.
TEST(login_by_the_caller_asked_early) {
    static const irc_io_t io = {rd, wr, NULL, login};
    memset(&srv, 0, sizeof srv);
    login_calls = login_fails_at = 0;
    CHECK(irc_session_start(&s, &io, on_message, &srv, "sos", "alice", NULL, 0, now));
    say("");
    EQ(say(":irc CAP * LS :sasl\r\n:irc CAP sos ACK :sasl\r\nAUTHENTICATE +\r\n"),
       "CAP REQ sasl\r\nAUTHENTICATE PLAIN\r\nAUTHENTICATE XYZ\r\n");
}

TEST(login_works_however_the_bytes_come) {
    for (size_t chunk = 1; chunk < 9; chunk++) {
        CHECK(start("sos", "alice", PW));
        srv.chunk = srv.wchunk = chunk;
        for (int i = 0; i < 100; i++)
            irc_session_step(&s, now);
        EQ(srv.out, "CAP LS 302\r\nNICK sos\r\nUSER sos 0 * sos\r\n");
        srv.chunk = srv.wchunk = chunk;
        say(":irc CAP * LS * :multi-prefix sts\r\n:irc CAP * LS :sasl=EXTERNAL,PLAIN x\r\n");
        for (int i = 0; i < 100; i++)
            irc_session_step(&s, now);
        EQ(srv.out, "CAP REQ sasl\r\n");
        say(":irc CAP sos ACK :sasl\r\n");
        EQ(srv.out, "AUTHENTICATE PLAIN\r\n");
        say("AUTHENTICATE +\r\n");
        EQ(srv.out, "AUTHENTICATE " B64 "\r\n");
        // Nothing of the password is left in the session.
        CHECK(!holds(&s, sizeof(s), PW));
        CHECK(!holds(&s, sizeof(s), B64));
        CHECK(!holds(&s, sizeof(s), "AGFsaWNl"));
        EQ(say("AUTHENTICATE +\r\n"), "");           // and it isn't sent again
        EQ(say(":irc 900 sos a!b@c alice :ok\r\n:irc 903 sos :ok\r\n"), "CAP END\r\n");
        say(":irc 001 sos :Welcome\r\n");
        CHECK_EQ(s.st, IRC_S_READY);
    }
}

// The session has failed with `why`, and holds no password.
static void failed(const char *why) {
    CHECK_EQ(s.st, IRC_S_FAILED);
    if (strcmp(irc_session_error(&s), why) != 0)
        printf("    \"%s\"\n", irc_session_error(&s));
    EQ(irc_session_error(&s), why);
    CHECK(!holds(&s, sizeof(s), PW));
    CHECK(!holds(&s, sizeof(s), "AGFsaWNl"));
}

TEST(a_password_is_used_or_the_login_fails) {
    start("sos", "alice", PW);
    say(":irc CAP * LS :multi-prefix saslx\r\n");
    failed("the server takes no login with a password (SASL)");
    start("sos", "alice", PW);
    say(":irc CAP * LS :sasl=EXTERNAL,SCRAM-SHA-256\r\n");
    failed("the server takes no login with a password (SASL PLAIN)");
    start("sos", "alice", PW);
    say(":irc CAP * LS :sasl\r\n:irc CAP * NAK :sasl\r\n");
    failed("the server refused a login with a password (SASL)");
    start("sos", "alice", PW);
    say(":irc 001 sos :Welcome\r\n");
    failed("the server didn't ask for the password");
    start("sos", "alice", PW);
    say(":irc CAP * LS :sasl\r\n:irc CAP * ACK :sasl\r\nAUTHENTICATE +\r\n"
        ":irc 904 sos :SASL \x02" "failed\r\n");
    failed("the login name or password was refused: SASL failed");
    // Asked for before its turn, it isn't given.
    start("sos", "alice", PW);
    say("");
    EQ(say("AUTHENTICATE +\r\n"), "");
    EQ(say(":irc 903 sos :ok\r\n"), "");
    // Given back when the connection goes.
    start("sos", "alice", PW);
    srv.closed = true;
    irc_session_step(&s, now);
    failed("the connection was closed");
}

TEST(what_cant_be_sent_is_refused_at_the_start) {
    CHECK(!start("no spaces", NULL, NULL));
    failed("that nickname can't be used");
    char big[IRC_PASS_MAX + 2];
    memset(big, 'x', sizeof(big));
    big[IRC_PASS_MAX + 1] = '\0';
    CHECK(!start("sos", "alice", big));
    failed("that login name or password can't be sent");
    CHECK(!start("sos", "alice", ""));
    CHECK(!start("sos", "", PW));
    big[IRC_PASS_MAX] = '\0';
    char user[IRC_USER_MAX + 1];
    memset(user, 'u', IRC_USER_MAX);
    user[IRC_USER_MAX] = '\0';
    CHECK(start("sos", user, big));                 // the longest of both fits
    CHECK_EQ(strlen(s.sasl), 260);
    irc_session_wipe(&s);
    CHECK_EQ(s.sasl[0], 0);
}

TEST(a_taken_nickname_gets_another) {
    start("sos", NULL, NULL);
    say("");
    EQ(say(":irc 433 * sos :in use\r\n"), "NICK sos_\r\n");
    EQ(say(":irc 433 * sos_ :in use\r\n"), "NICK sos__\r\n");
    EQ(say(":irc 433 * sos__ :in use\r\n"), "NICK sos___\r\n");
    say(":irc 433 * sos___ :in use\r\n");
    failed("the nickname is taken, and so are the ones like it");
    start("a23456789012345678901234567890", NULL, NULL);
    say("");
    EQ(say(":irc 433 * x :in use\r\n"), "NICK a2345678901234567890123456789_\r\n");
    EQ(say(":irc 433 * x :in use\r\n"), "NICK a234567890123456789012345678__\r\n");
    start("sos", NULL, NULL);
    say(":irc 432 * sos :Erroneous\x1b nickname\r\n");
    failed("the server doesn't take that nickname: Erroneous. nickname");
    // Once logged in, a refusal is the caller's to show.
    welcome();
    EQ(say(":irc 433 sos other :in use\r\n"), "");
    CHECK_EQ(s.st, IRC_S_READY);
    EQ(seen, "433/in use|");
}

TEST(our_nickname_follows_the_server) {
    welcome();
    say(":other!u@h NICK :third\r\n");
    EQ(s.nick, "sos");
    say(":SOS!u@h NICK :new[1]\r\n");
    EQ(s.nick, "new[1]");
    CHECK(irc_session_is_me(&s, "NEW{1}"));
    say(":new[1]!u@h NICK :\r\n");                  // nonsense isn't taken
    EQ(s.nick, "new[1]");
}

TEST(lines_go_out_at_a_rate) {
    welcome();
    say("");
    const char *args[] = {"#a", "hello"};
    for (int i = 0; i < 8; i++)
        CHECK_EQ(irc_session_send(&s, "PRIVMSG", args, 2), IRC_SENT);
    CHECK_EQ(strlen(say("")), IRC_BURST * strlen("PRIVMSG #a hello\r\n"));
    CHECK(!irc_session_busy(&s, now));
    // A PING is answered meanwhile.
    EQ(say("PING x\r\n"), "PONG x\r\n");
    now += IRC_LINE_MS - 1;
    EQ(say(""), "");
    now += 1;
    CHECK(irc_session_busy(&s, now));
    EQ(say(""), "PRIVMSG #a hello\r\n");
    now += 20 * IRC_LINE_MS;                        // no more than the rest, however long it was
    CHECK_EQ(strlen(say("")), 2 * strlen("PRIVMSG #a hello\r\n"));
    // The queue is only so long, and what doesn't fit is refused whole.
    char text[300];
    memset(text, 'x', sizeof(text));
    text[299] = '\0';
    args[1] = text;
    int sent = 0;
    while (irc_session_send(&s, "PRIVMSG", args, 2) == IRC_SENT)
        sent++;
    CHECK_EQ(sent, 3);
    CHECK_EQ(irc_session_send(&s, "PRIVMSG", args, 2), IRC_FULL);
    args[1] = "a\r\nQUIT";
    CHECK_EQ(irc_session_send(&s, "PRIVMSG", args, 2), IRC_BAD);
}

TEST(many_pings_get_the_newest_answer) {
    welcome();
    srv.blocked = true;
    for (int i = 0; i < 50; i++)
        say("PING a\r\nPING b\r\nPING c\r\n");
    srv.blocked = false;
    size_t n = strlen(say("PING d\r\n"));
    CHECK(n <= 2 * strlen("PONG a\r\n"));
    CHECK(strstr(srv.out, "PONG d\r\n") != NULL);
    // The longest token there is still makes one line.
    static char ping[IRC_LINE_MAX + 3];
    memset(ping, 'x', IRC_LINE_MAX);
    memcpy(ping, "PING ", 5);
    strcpy(ping + IRC_LINE_MAX, "\r\n");
    CHECK_EQ(strlen(say(ping)), IRC_LINE_MAX + 2);
}

TEST(a_silent_server_is_asked_and_then_given_up) {
    welcome();
    now += IRC_SILENT_MS - 1;
    EQ(say(""), "");
    now += 1;
    EQ(say(""), "PING sos\r\n");
    now += 1000;
    say(":irc PONG irc sos\r\n");
    EQ(seen, "");
    now += IRC_SILENT_MS;
    EQ(say(""), "PING sos\r\n");
    now += IRC_ANSWER_MS - 1;
    // Bytes that make no line are no answer.
    say("xxxxxxxx");
    CHECK_EQ(s.st, IRC_S_READY);
    now += 1;
    say("");
    failed("the server doesn't answer");
    start("sos", NULL, NULL);
    now += IRC_LOGIN_MS;
    say(":irc NOTICE * :wait\r\n");
    failed("the login took too long");
}

TEST(our_ping_needs_no_room_in_the_queue) {
    // Always more of the user's to send than fits: a server that says nothing but its PONGs is
    // asked in time, and stays.
    welcome();
    static char text[300];
    memset(text, 'x', sizeof(text) - 1);
    const char *args[] = {"#a", text};
    int asked = 0;
    for (int i = 0; i < 1200; i++) {                // 10 minutes
        while (irc_session_send(&s, "PRIVMSG", args, 2) == IRC_SENT)
            ;
        now += 500;
        if (strstr(say(""), "PING sos\r\n")) {
            asked++;
            say(":irc PONG irc sos\r\n");
        }
        CHECK_EQ(s.st, IRC_S_READY);
    }
    CHECK_EQ(asked, 5);                             // one for every 2 minutes of silence
    // The connection takes nothing for a while: the PING waits as a flag, and is work to do.
    welcome();
    srv.blocked = true;
    say("PING a\r\n");
    now += IRC_SILENT_MS;
    say("");
    srv.blocked = false;
    EQ(say(""), "PONG a\r\nPING sos\r\n");
}

TEST(a_step_takes_so_many_lines) {
    welcome();
    srv.in_len = srv.in_pos = 0;
    static char many[2 * IRC_READ_MAX + 1];
    for (size_t i = 0; i + 1 < sizeof(many); i += 2)
        memcpy(many + i, "A\n", 2);
    memcpy(srv.in, many, sizeof(many));
    srv.in_len = sizeof(many) - 1;
    srv.closed = true;                              // what came before the end is still read
    size_t steps = 0;
    while (s.st == IRC_S_READY) {
        size_t before = strlen(seen);
        irc_session_step(&s, now);
        CHECK(strlen(seen) - before <= IRC_LINES_MAX * strlen("A/|"));
        CHECK(irc_session_busy(&s, now));           // (the last one: it is over)
        seen[0] = '\0';
        steps++;
    }
    CHECK_EQ(steps, IRC_READ_MAX / IRC_LINES_MAX + 1);
    failed("the connection was closed");
    // Lines that end just where what was read does: more may wait in the connection all the same,
    // whether or not it takes anything from us now.
    for (int blocked = 0; blocked < 2; blocked++) {
        welcome();
        srv.blocked = blocked != 0;
        irc_session_send(&s, "JOIN", (const char *[]){"#a"}, 1);
        srv.in_pos = 0;
        srv.in_len = 512 * 8;
        for (size_t i = 0; i < 512; i++)
            memcpy(srv.in + 8 * i, "PONG xx\n", 8);
        for (steps = 0; srv.in_pos < srv.in_len; steps++) {
            irc_session_step(&s, now);
            CHECK_EQ(s.got_at, s.got_len);
            CHECK(irc_session_busy(&s, now));
        }
        CHECK_EQ(steps, 512 / IRC_LINES_MAX);
        irc_session_step(&s, now);
        CHECK(!irc_session_busy(&s, now));
    }
}

TEST(names_compare_as_the_server_says) {
    static const struct {
        const char *says;
        bool same;
    } t[] = {{"A=b", true}, {"CASEMAPPING=rfc1459", true}, {"CASEMAPPING=ascii", false},
             {"CASEMAPPING=rfc7613", false}, {"CASEMAPPING=rfc1459-strict", false}};
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        start("a[b", NULL, NULL);
        char line[100];
        snprintf(line, sizeof(line), ":irc 001 a[b :hi\r\n:irc 005 a[b %s :are\r\n", t[i].says);
        say(line);
        CHECK_EQ(irc_session_is_me(&s, "A{B"), t[i].same);
        CHECK(irc_session_is_me(&s, "A[B"));
    }
}

TEST(how_it_ends) {
    welcome();
    say("ERROR :Closing link: \x03" "4flood\r\n");
    failed("the server closed the connection: Closing link: flood");
    welcome();
    srv.broken = true;
    irc_session_send(&s, "JOIN", (const char *[]){"#a"}, 1);
    irc_session_step(&s, now);
    failed("the connection was lost");
    // QUIT goes ahead of what waits.
    welcome();
    for (int i = 0; i < 9; i++)
        irc_session_send(&s, "JOIN", (const char *[]){"#a"}, 1);
    irc_session_quit(&s, "good night", now);
    EQ(say("ERROR :bye\r\n:a PRIVMSG sos :late\r\n"), "QUIT :good night\r\n");
    EQ(seen, "");
    CHECK_EQ(s.st, IRC_S_QUIT);
    srv.closed = true;
    CHECK_EQ(irc_session_step(&s, now), IRC_S_DONE);
    // ... and nothing goes after it: neither an answer nor a PING that was owed, nor a new answer.
    welcome();
    now += IRC_SILENT_MS;
    srv.blocked = true;
    irc_session_send(&s, "JOIN", (const char *[]){"#a"}, 1);
    irc_session_step(&s, now);
    say("PING x\r\n");
    s.ping_due = true;
    irc_session_quit(&s, NULL, now);
    srv.blocked = false;
    CHECK(strstr(say("PING y\r\n"), "QUIT\r\n") != NULL);
    CHECK(!strcmp(strstr(srv.out, "QUIT\r\n"), "QUIT\r\n"));
    CHECK(!strstr(srv.out, "PONG x"));
    EQ(say("PING z\r\n"), "");
    welcome();
    srv.broken = true;                              // nor is a connection that breaks then
    irc_session_quit(&s, NULL, now);
    CHECK_EQ(irc_session_step(&s, now), IRC_S_DONE);
    EQ(irc_session_error(&s), "");
    // A connection that takes nothing isn't work to do.
    welcome();
    srv.blocked = true;
    say("PING a\r\n");
    CHECK(!irc_session_busy(&s, now));
    welcome();
    irc_session_quit(&s, NULL, now);
    EQ(say(""), "QUIT\r\n");
    now += IRC_QUIT_MS;
    CHECK_EQ(irc_session_step(&s, now), IRC_S_DONE);
    start("sos", "alice", PW);
    irc_session_quit(&s, "x", now);
    CHECK_EQ(s.st, IRC_S_DONE);
    CHECK_EQ(s.sasl[0], 0);
}

TEST_MAIN(
    RUN(login_without_a_password);
    RUN(login_by_the_caller);
    RUN(login_by_the_caller_asked_early);
    RUN(login_works_however_the_bytes_come);
    RUN(a_password_is_used_or_the_login_fails);
    RUN(what_cant_be_sent_is_refused_at_the_start);
    RUN(a_taken_nickname_gets_another);
    RUN(our_nickname_follows_the_server);
    RUN(lines_go_out_at_a_rate);
    RUN(many_pings_get_the_newest_answer);
    RUN(a_silent_server_is_asked_and_then_given_up);
    RUN(our_ping_needs_no_room_in_the_queue);
    RUN(a_step_takes_so_many_lines);
    RUN(names_compare_as_the_server_says);
    RUN(how_it_ends);
)
