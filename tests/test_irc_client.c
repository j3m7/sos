// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/irc/irc_client.c: what the server's messages show, what typed lines send, the
// conversations, and how much a server can make it keep.

#include <stdio.h>
#include <string.h>

#include "irc/irc_client.h"

#include "test.h"

#define EQ(a, b) do {                                                       \
        const char *a_ = (a), *b_ = (b);                                    \
        CHECK(!strcmp(a_, b_));                                             \
        if (strcmp(a_, b_) != 0)                                            \
            printf("    got \"%s\", expected \"%s\"\n", a_, b_);            \
    } while (0)

static char in[4096], out[4096];
static size_t in_len, in_pos;
static irc_client_t c;
static char logbuf[IRC_LOG_MIN];
static uint32_t now;

static int rd(void *ctx, uint8_t *buf, size_t cap) {
    (void)ctx;
    size_t n = in_len - in_pos < cap ? in_len - in_pos : cap;
    memcpy(buf, in + in_pos, n);
    in_pos += n;
    return (int)n;
}

static int wr(void *ctx, const uint8_t *buf, size_t n) {
    (void)ctx;
    size_t at = strlen(out);
    CHECK(at + n < sizeof(out));
    memcpy(out + at, buf, n);
    out[at + n] = '\0';
    return (int)n;
}

static size_t mark;                         // the log's end before the last say() or type()

// The lines added since the mark, joined with '|', without their times.
static const char *added(void) {
    static char all[8192];
    all[0] = '\0';
    for (size_t at = mark; at < irc_log_end(&c.log); at += strlen(irc_log_line(&c.log, at)) + 1) {
        const char *l = irc_log_line(&c.log, at);
        if (all[0])
            strcat(all, "|");
        CHECK(!strncmp(l, "12:34 ", 6));
        strcat(all, l + 6);
    }
    return all;
}

static void steps(void) {
    for (int i = 0; i < 20 || in_pos < in_len; i++)
        irc_session_step(&c.s, now);
}

// What the client shows for `text` from the server.
static const char *say(const char *text) {
    mark = irc_log_end(&c.log);
    out[0] = '\0';
    in_len = strlen(text);
    in_pos = 0;
    CHECK(in_len < sizeof(in));
    memcpy(in, text, in_len);
    steps();
    return added();
}

static irc_did_t did;

// What the client sends for a typed line (added(): what it shows). The rate limit is out of the
// way.
static const char *type(const char *text) {
    char line[300];
    snprintf(line, sizeof(line), "%s", text);
    mark = irc_log_end(&c.log);
    out[0] = '\0';
    in_len = in_pos = 0;
    now += 10000;
    c.s.heard_ms = now;
    did = irc_client_input(&c, line, now);
    steps();
    return out;
}

static void begin(void) {
    static const irc_io_t io = {rd, wr, NULL, NULL};
    in_len = in_pos = 0;
    irc_client_init(&c, logbuf, sizeof(logbuf));
    strcpy(c.stamp, "12:34");
    CHECK(irc_client_start(&c, &io, "me", NULL, NULL, 0, now));
    say("");
    EQ(say(":irc 001 me :Welcome, me\r\n:irc 002 me :host\r\n:irc 005 me A=b :are\r\n"),
       "-!- Welcome, me");
}

// In a channel the user asked for.
static void join(const char *channel) {
    char line[200];
    snprintf(line, sizeof(line), "/join %s", channel);
    type(line);
    did = IRC_DID;
    snprintf(line, sizeof(line), ":me!u@h JOIN %s\r\n", channel);
    say(line);
}

TEST(a_channel) {
    begin();
    EQ(type("/join #sos"), "JOIN #sos\r\n");
    CHECK_EQ(c.targets, 0);                         // the server says so first
    EQ(say(":me!u@h JOIN #sos\r\n:irc 332 me #sos :all about \x02SOS\x02\r\n:irc 333 me #sos x 1\r\n"
           ":irc 353 me = #sos :@ann me bob\r\n:irc 353 me = #sos :cat\r\n:irc 366 me #sos :End\r\n"),
       "#sos -!- me has joined|#sos -!- the topic: all about SOS|#sos -!- here: @ann me bob|"
       "#sos -!- 4 people here");
    EQ(c.target[c.current].name, "#sos");
    EQ(type("hello all"), "PRIVMSG #sos :hello all\r\n");
    EQ(added(), "#sos <me> hello all");
    EQ(type("//tmp is a path"), "PRIVMSG #sos :/tmp is a path\r\n");
    EQ(type("/me waves"), "PRIVMSG #sos :\x01" "ACTION waves\x01\r\n");
    EQ(added(), "#sos * me waves");
    EQ(say(":bob!u@h PRIVMSG #sos :hi \x03" "4me\r\n:bob!u@h PRIVMSG #SOS :\x01" "ACTION nods\x01\r\n"
           ":bob!u@h NOTICE #sos :psst\r\n:ann!u@h PRIVMSG @#sos :ops only\r\n"),
       "#sos <bob> hi me|#SOS * bob nods|#sos -bob- psst|#sos <ann> ops only");
    EQ(say(":bob!u@h PART #sos :tea\r\n:cat!u@h QUIT :gone\r\n:ann!u@h NICK :anna\r\n"
           ":anna!u@h TOPIC #sos :new\r\n:anna!u@h MODE #sos +o me\r\n"),
       "#sos -!- bob has left: tea|-!- cat has left IRC: gone|-!- ann is now anna|"
       "#sos -!- anna set the topic: new|-!- anna: MODE #sos +o me");
    EQ(say(":anna!u@h KICK #sos me :out\r\n"), "#sos -!- me was put out by anna: out");
    CHECK(!c.target[0].in);
    EQ(type("still here?"), "");
    CHECK_EQ(did, IRC_KEEP);
    EQ(added(), "-!- you aren't in that channel: /join it again");
    join("#sos");
    CHECK_EQ(c.targets, 1);
    CHECK(c.target[0].in);
    EQ(type("/part #sos good night"), "PART #sos :good night\r\n");
    CHECK_EQ(c.targets, 0);
    CHECK_EQ(c.current, -1);
    EQ(type("anyone?"), "");
    CHECK_EQ(did, IRC_KEEP);
    EQ(added(), "-!- nobody to send it to: /join a channel, or /query somebody");
}

TEST(people) {
    begin();
    EQ(say(":ann!u@h PRIVMSG me :hello\r\n:ann!u@h PRIVMSG me :\x01" "ACTION waves\x01\r\n"),
       "*ann* hello|*ann* * ann waves");
    CHECK_EQ(c.targets, 1);
    EQ(type("hi ann"), "");                         // she wrote first: that chooses nothing
    CHECK_EQ(did, IRC_KEEP);
    EQ(added(), "-!- no conversation is chosen: Ctrl-N goes to the next one");
    irc_client_turn(&c, 1);
    EQ(type("hi ann"), "PRIVMSG ann :hi ann\r\n");
    EQ(added(), "-> *ann* hi ann");
    EQ(type("/msg bob see you"), "PRIVMSG bob :see you\r\n");
    CHECK_EQ(c.targets, 1);                         // /msg opens no conversation
    EQ(type("/query cat how are you"), "PRIVMSG cat :how are you\r\n");
    EQ(c.target[c.current].name, "cat");
    say(":ann!u@h PRIVMSG me :still there?\r\n:cat!u@h NICK :kitty\r\n");
    CHECK_EQ(c.target[0].unread, 1);
    EQ(c.target[1].name, "kitty");
    irc_client_turn(&c, 1);
    EQ(c.target[c.current].name, "ann");
    CHECK_EQ(c.target[0].unread, 0);
    irc_client_turn(&c, -1);
    EQ(c.target[c.current].name, "kitty");
    type("/me nods");
    EQ(added(), "-> *kitty* * me nods");
    EQ(type("/part"), "");                          // a person isn't told
    CHECK_EQ(c.targets, 1);
    EQ(c.target[c.current].name, "ann");
    // Notices open nothing, and questions to the program get no answer.
    EQ(say(":irc NOTICE me :maintenance\r\n:eve!u@h PRIVMSG me :\x01VERSION\x01\r\n"
           ":eve!u@h NOTICE me :\x01PING 1\x01\r\n"),
       "-irc- maintenance|-!- eve asked this client for VERSION: no answer goes out");
    EQ(out, "");
    CHECK_EQ(c.targets, 1);
}

TEST(the_other_commands) {
    begin();
    EQ(type("/nick you"), "NICK you\r\n");
    EQ(say(":me!u@h NICK :you\r\n"), "-!- me is now you");
    EQ(c.s.nick, "you");
    EQ(type("/nick no good"), "NICK no\r\n");
    EQ(type("/nick 1st"), "");
    EQ(type("/join sos"), "");
    EQ(added(), "-!- usage: /join #channel [key]");
    EQ(type("/join #a,#b"), "");
    EQ(type("/join #key secret"), "JOIN #key secret\r\n");
    EQ(type("/msg bob"), "");
    EQ(type("/msg a,b x"), "");
    EQ(type("/query #a"), "");
    EQ(type("/part"), "");
    EQ(type("/me"), "");
    EQ(type("/oper x y"), "");
    CHECK_EQ(did, IRC_KEEP);
    EQ(added(), "-!- no such command: /help lists them");
    EQ(type("   "), "");
    EQ(added(), "");
    EQ(type("/help"), "");
    CHECK(strstr(added(), "/join #channel") != NULL);
    type("/channels");
    CHECK_EQ(did, IRC_SHOW_CHANNELS);
    EQ(say(":irc 433 you me :Nickname is in use\r\n:irc 401 you zed :No such nick\r\n"),
       "-!- me Nickname is in use|-!- zed No such nick");
    EQ(type("/quit good night"), "QUIT :good night\r\n");
    CHECK_EQ(did, IRC_LEAVE);
    CHECK_EQ(c.s.st, IRC_S_QUIT);
    EQ(type("too late"), "");
}

TEST(too_much_to_send_stays_with_the_user) {
    begin();
    join("#a");
    char line[] = "words";
    int sent = 0;
    while (irc_client_input(&c, line, now) == IRC_DID)
        sent++;
    CHECK_EQ(sent, IRC_QUEUE_MAX / (int)strlen("PRIVMSG #a words\r\n"));
    CHECK(strstr(irc_log_line(&c.log, irc_log_before(&c.log, irc_log_end(&c.log))),
                 "try again in a few seconds") != NULL);
}

// Where a typed line goes is the user's to say.
TEST(only_the_user_changes_the_conversation) {
    begin();
    join("#a");
    EQ(c.target[c.current].name, "#a");
    type("/query bob");
    say(":me!u@h JOIN #public\r\n:eve!u@h PRIVMSG me :psst\r\n");     // nobody asked for either
    CHECK_EQ(c.targets, 4);
    EQ(type("for bob"), "PRIVMSG bob :for bob\r\n");
    // Asked for, but the server puts us somewhere else; then the late answer after another choice.
    type("/join #b");
    say(":me!u@h JOIN ##b\r\n");
    EQ(c.target[c.current].name, "bob");
    type("/query bob");
    say(":me!u@h JOIN #b\r\n");
    EQ(c.target[c.current].name, "bob");
    // Asked for while a line is being typed: the line stays where it was typed for.
    type("/join #c");
    c.typing = true;
    say(":me!u@h JOIN #c\r\n");
    c.typing = false;
    EQ(type("for bob too"), "PRIVMSG bob :for bob too\r\n");
    say(":me!u@h PART #c\r\n:me!u@h JOIN #c\r\n");                 // nor when it comes again
    EQ(c.target[c.current].name, "bob");
    // Refused: that /join is over, however much later a join comes. So is one that was followed by
    // a line said here.
    static const int refused[] = {403, 405, 471, 473, 474, 475, 476, 477, 489, 926};
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        char no[80];
        type("/join #x");
        snprintf(no, sizeof(no), ":irc %d me #X :no\r\n", refused[i]);
        say(no);
        now += 3600000;
        say(":me!u@h JOIN #x\r\n");
        EQ(c.target[c.current].name, "bob");
        say(":me!u@h PART #x\r\n");
    }
    type("/join #x");
    say(":irc 401 me zed :No such nick\r\n:irc 473 me #y :no\r\n");   // about something else
    say(":me!u@h JOIN #x\r\n");
    EQ(c.target[c.current].name, "#x");
    type("/part");
    type("/query bob");
    type("/join #x");
    type("/me waits");
    say(":me!u@h JOIN #x\r\n");
    EQ(c.target[c.current].name, "bob");
    type("/part #x");
    // The last of several, and one we are in already.
    type("/join #d");
    type("/join #E[");
    say(":me!u@h JOIN #e{\r\n");
    EQ(c.target[c.current].name, "#e{");
    say(":me!u@h JOIN #d\r\n");
    EQ(c.target[c.current].name, "#e{");
    EQ(type("/join #a"), "");
    EQ(c.target[c.current].name, "#a");
    // The person's new name goes along; no person becomes a channel, and no channel another.
    type("/query bob");
    say(":bob!u@h NICK :#public2\r\n");
    EQ(c.target[c.current].name, "bob");
    say(":bob!u@h NICK :rob\r\n");
    EQ(c.target[c.current].name, "rob");
    irc_client_go(&c, 0);
    say(":#a NICK :eve2\r\n");
    EQ(c.target[c.current].name, "#a");
}

// With no conversation, a line under way was meant for none: the channel asked for takes it, and
// only that one.
TEST(the_first_channel_comes_under_the_typed_line) {
    begin();
    type("/join #a");
    c.typing = true;
    say(":eve!u@h PRIVMSG me :hi\r\n:me!u@h JOIN #public\r\n");
    CHECK_EQ(c.current, -1);
    say(":me!u@h JOIN #a\r\n");
    EQ(c.target[c.current].name, "#a");
    c.typing = false;
    EQ(type("hello all"), "PRIVMSG #a :hello all\r\n");
}

TEST(closing_goes_to_one_the_user_knows) {
    begin();
    say(":eve!u@h PRIVMSG me :hi\r\n");
    join("#a");
    say(":zoe!u@h PRIVMSG me :hi\r\n");
    join("#b");
    CHECK_EQ(c.targets, 4);
    type("/join #c");                               // still to come while another is closed
    type("/part");
    EQ(c.target[c.current].name, "#a");
    say(":me!u@h JOIN #c\r\n");
    EQ(c.target[c.current].name, "#c");
    type("/part");
    type("/part");
    CHECK_EQ(c.current, -1);                        // eve and zoe are left
    EQ(type("hello"), "");
    irc_client_turn(&c, -1);
    EQ(c.target[c.current].name, "zoe");
    irc_client_turn(&c, 1);
    EQ(c.target[c.current].name, "eve");
}

// A server that sends the shortest lines there are doesn't make each of them move the log.
TEST(a_flood_moves_little) {
    static char big[8192];
    begin();
    irc_client_t *l = &c;
    memcpy(big, l->log.buf, l->log.len);
    l->log.buf = big;
    l->log.cap = sizeof(big);
    for (int i = 0; i < 2000; i++)
        say("A\r\n");
    CHECK(c.log.len > sizeof(big) / 2);
    size_t moved = 0, most = 0, lines = 0;
    for (int step = 0; step < 100; step++) {
        size_t here = 0;
        for (int i = 0; i < IRC_LINES_MAX; i++, lines++) {
            size_t first = c.log.first, one = strlen("12:34 -!- : A") + 1;
            say("A\r\n");
            if (c.log.first != first)
                here += c.log.len - one;            // what was kept was moved, once
            CHECK(c.log.len <= c.log.cap);
        }
        moved += here;
        most = here > most ? here : most;
    }
    CHECK(moved > 0);
    CHECK(most <= sizeof(big));                     // a step's lines: once
    CHECK(moved / lines < 64);                      // (all of it for each line was 8 KB)
}

TEST(what_a_server_can_fill) {
    begin();
    char line[256];
    for (int i = 0; i < 40; i++) {
        snprintf(line, sizeof(line), ":n%d!u@h PRIVMSG me :hi\r\n", i);
        say(line);
    }
    CHECK_EQ(c.targets, IRC_TARGETS_THEIRS);
    for (int i = 0; i < 40; i++) {
        snprintf(line, sizeof(line), ":me!u@h JOIN #c%d\r\n", i);
        say(line);                                  // joins nobody asked for
    }
    CHECK_EQ(c.targets, IRC_TARGETS);
    CHECK_EQ(c.current, -1);
    EQ(type("/join #more"), "");
    EQ(type("/query more"), "");
    // The log keeps whole lines, the newest, whatever comes.
    char big[2000];
    for (int i = 0; i < 200; i++) {
        int n = snprintf(big, sizeof(big), ":nick%d!u@h PRIVMSG #c1 :%d ", i, i);
        memset(big + n, "x\x1b\xff\x02 "[i % 5], (size_t)(i * 7 % 900));
        strcpy(big + n + i * 7 % 900, "\r\n");
        say(big);
        CHECK(c.log.len <= c.log.cap);
        CHECK_EQ(c.log.buf[c.log.len - 1], '\0');
        size_t at = c.log.first, lines = 0;
        for (; at < irc_log_end(&c.log); at += strlen(irc_log_line(&c.log, at)) + 1, lines++)
            CHECK(!strncmp(irc_log_line(&c.log, at), "12:34 ", 6));
        CHECK_EQ(at, irc_log_end(&c.log));
        size_t back = 0;
        for (size_t was; (was = at, at = irc_log_before(&c.log, at)) != was;)
            back++;
        CHECK_EQ(back, lines);
    }
    char want[32];
    snprintf(want, sizeof(want), "<nick199> 199 ");
    CHECK(strstr(irc_log_line(&c.log, irc_log_before(&c.log, irc_log_end(&c.log))), want) != NULL);
}

TEST(what_is_shown_is_plain) {
    begin();
    EQ(say(":ann>\tI\tam\t<bob!u@h PRIVMSG #a :x\ty\r\n:a\xc2\xa0!u@h NOTICE me :z\r\n"),
       "#a <ann>.I.am.<bob> x y|-a.- z");
    EQ(say(":a\x1b[2J!u@h PRIVMSG #\x1b]0;x :\x1b[31mred\xe2\x80\xae\r\n"
           ":x\x07y NICK :\x1bz\r\n:s\x1b FOO \x1b[H\r\n:irc 372 me :- \x1b[5mmotd\r\n"),
       "#.]0;x <a.[2J> .[31mred.|-!- x.y is now .z|-!- s.: FOO .[H|-!- - .[5mmotd");
}

TEST_MAIN(
    RUN(a_channel);
    RUN(people);
    RUN(the_other_commands);
    RUN(too_much_to_send_stays_with_the_user);
    RUN(only_the_user_changes_the_conversation);
    RUN(the_first_channel_comes_under_the_typed_line);
    RUN(closing_goes_to_one_the_user_knows);
    RUN(a_flood_moves_little);
    RUN(what_a_server_can_fill);
    RUN(what_is_shown_is_plain);
)
