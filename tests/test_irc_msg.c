// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/irc/irc_msg.c: lines out of a stream, lines taken apart and put together, and text made
// plain.

#include <string.h>

#include "irc/irc_msg.h"

#include "test.h"

#define EQ(a, b) CHECK(!strcmp((a), (b)))

// The lines of `s`, joined with '|', fed `chunk` bytes at a time.
static const char *lines(const char *s, size_t n, size_t chunk) {
    static char out[4096];
    static irc_reader_t r;
    irc_reader_init(&r);
    out[0] = '\0';
    while (n) {
        size_t piece = n < chunk ? n : chunk;
        while (piece) {
            size_t used;
            if (irc_reader_feed(&r, (const uint8_t *)s, piece, &used)) {
                strcat(out, r.line);
                strcat(out, "|");
            }
            CHECK(used > 0 && used <= piece);
            s += used;
            piece -= used;
            n -= used;
        }
    }
    return out;
}

#define LINES(s, chunk) lines((s), sizeof(s) - 1, (chunk))

TEST(lines_end_in_cr_lf_or_either) {
    static const char s[] = "PING a\r\nPING b\nPING c\rPING d\r\n\r\n\nrest";
    for (size_t chunk = 1; chunk < 12; chunk++)
        EQ(LINES(s, chunk), "PING a|PING b|PING c|PING d|");
}

TEST(tags_are_skipped_and_a_nul_shows) {
    for (size_t chunk = 1; chunk < 40; chunk += 6) {
        EQ(LINES("@time=1;x=:y :a PRIVMSG b :c\r\n@only\r\n@t PING\r\n", chunk),
           ":a PRIVMSG b :c|PING|");
        EQ(LINES("PI\0NG\r\n", chunk), "PI?NG|");
    }
    EQ(LINES("PRIVMSG a :@not a tag\r\n", 99), "PRIVMSG a :@not a tag|");
}

TEST(a_long_line_is_cut_and_the_next_one_whole) {
    char s[3000];
    memset(s, 'x', sizeof(s));
    memcpy(s + 2900, "\r\nPING y\r\n", 10);
    irc_reader_t r;
    irc_reader_init(&r);
    size_t used;
    CHECK(irc_reader_feed(&r, (uint8_t *)s, 2910, &used));
    CHECK_EQ(used, 2901);
    CHECK_EQ(strlen(r.line), IRC_LINE_MAX);
    CHECK(r.cut);
    CHECK(irc_reader_feed(&r, (uint8_t *)s + used, 2910 - used, &used));
    EQ(r.line, "PING y");
    CHECK(!r.cut);
    // Tags without an end take no room either.
    memset(s, '@', sizeof(s));
    for (int i = 0; i < 10; i++)
        CHECK(!irc_reader_feed(&r, (uint8_t *)s, sizeof(s), &used));
    CHECK_EQ(r.len, 0);
}

TEST(a_message_is_taken_apart) {
    irc_msg_t m;
    char a[] = ":nick!user@host.example privmsg #chan :hello  there :)";
    CHECK(irc_parse(a, &m));
    EQ(m.source, "nick");
    EQ(m.userhost, "user@host.example");
    EQ(m.cmd, "PRIVMSG");
    CHECK_EQ(m.num, 0);
    CHECK_EQ(m.argc, 2);
    EQ(m.arg[0], "#chan");
    EQ(m.arg[1], "hello  there :)");
    EQ(m.arg[2], "");
    char b[] = ":irc.example 001 me   :Welcome";
    CHECK(irc_parse(b, &m));
    CHECK_EQ(m.num, 1);
    EQ(m.userhost, "");
    CHECK_EQ(m.argc, 2);
    EQ(m.arg[1], "Welcome");
    char c[] = "PING token";
    CHECK(irc_parse(c, &m));
    EQ(m.source, "");
    EQ(m.arg[0], "token");
    char d[] = "TOPIC #a :";
    CHECK(irc_parse(d, &m));
    CHECK_EQ(m.argc, 2);
    EQ(m.arg[1], "");
    char e[] = "X 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16";
    CHECK(irc_parse(e, &m));
    CHECK_EQ(m.argc, 15);
    EQ(m.arg[14], "15 16");                     // the last takes the rest
    char f[] = ":nick@host JOIN #a ";
    CHECK(irc_parse(f, &m));
    EQ(m.source, "nick");
    EQ(m.userhost, "host");
    CHECK_EQ(m.argc, 1);
}

TEST(what_is_no_message_is_refused) {
    static const char *const bad[] = {"", " ", ":", ":src", ":src ", "12", "1234", "000", "P1NG x",
                                      "\x02PING", ":a : b"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        char s[32];
        strcpy(s, bad[i]);
        irc_msg_t m;
        CHECK(!irc_parse(s, &m));
    }
}

static const char *built(const char *cmd, unsigned n, const char *a, const char *b, const char *c) {
    static char out[IRC_LINE_MAX + 3];
    const char *args[] = {a, b, c};
    size_t len = irc_build(out, sizeof(out), cmd, args, n);
    CHECK_EQ(len, strlen(out));
    return out;
}

TEST(a_line_is_put_together) {
    EQ(built("QUIT", 0, 0, 0, 0), "QUIT\r\n");
    EQ(built("JOIN", 1, "#a", 0, 0), "JOIN #a\r\n");
    EQ(built("PRIVMSG", 2, "#a", "one word", 0), "PRIVMSG #a :one word\r\n");
    EQ(built("PRIVMSG", 2, "#a", ":)", 0), "PRIVMSG #a ::)\r\n");
    EQ(built("TOPIC", 2, "#a", "", 0), "TOPIC #a :\r\n");
    // Nothing that would make another line, or other arguments.
    EQ(built("PRIVMSG", 2, "#a", "x\r\nQUIT", 0), "");
    EQ(built("PRIVMSG", 2, "#a", "x\nQUIT", 0), "");
    EQ(built("PRIVMSG", 2, "#a b", "x", 0), "");
    EQ(built("PRIVMSG", 2, "", "x", 0), "");
    EQ(built("PRIVMSG", 2, ":a", "x", 0), "");
    EQ(built("A B", 0, 0, 0, 0), "");
}

TEST(a_line_is_never_over_its_limit) {
    char text[600], out[IRC_LINE_MAX + 3];
    const char *args[] = {"#a", text};
    memset(text, 'x', sizeof(text));
    text[IRC_LINE_MAX - 11] = '\0';             // "PRIVMSG #a " is 11
    CHECK_EQ(irc_build(out, sizeof(out), "PRIVMSG", args, 2), IRC_LINE_MAX + 2);
    text[IRC_LINE_MAX - 11] = 'x';
    text[IRC_LINE_MAX - 10] = '\0';
    CHECK_EQ(irc_build(out, sizeof(out), "PRIVMSG", args, 2), 0);
    CHECK_EQ(irc_build(out, 12, "PRIVMSG", args, 1), 0);
    CHECK_EQ(irc_build(out, 13, "PRIVMSG", args, 1), 12);
}

static const char *plain(const char *s) {
    static char out[128];
    CHECK_EQ(irc_plain(out, sizeof(out), s), strlen(out));
    return out;
}

TEST(formatting_codes_are_left_out) {
    EQ(plain("\x02" "bold\x02 \x1dit\x0f \x16r"), "bold it r");
    EQ(plain("\x03" "4red\x03 \x03" "04,12both\x03"), "red both");
    EQ(plain("\x03" "4,text \x03,1 \x03" "123"), ",text ,1 3");
    EQ(plain("\x04" "ff0000red\x04" "ff0000,00ff00x \x04zz"), "redx zz");
}

TEST(what_a_terminal_acts_on_is_left_out) {
    EQ(plain("a\x1b[2Jb\x07" "c\x7f"), "a.[2Jb.c.");
    EQ(plain("a\tb"), "a b");
    EQ(plain("x\xe2\x80\xaey"), "x.y");         // U+202E
    EQ(plain("x\xe2\x80\x8by"), "x.y");         // U+200B
    EQ(plain("\x9b" "31m"), ".31m");
    EQ(plain("caf\xc3\xa9 \xe6\x97\xa5"), "caf\xc3\xa9 \xe6\x97\xa5");
    EQ(plain("\xc3"), ".");
    EQ(plain("\xe2\x80\x02\xae"), "..");        // a code inside a character
}

TEST(a_name_is_one_word) {
    char out[32];
    static const struct {
        const char *in, *want;
    } t[] = {
        {"ann", "ann"}, {"", ""}, {"a\tb c", "a.b.c"}, {"a\xc2\xa0", "a."}, {"\xe3\x80\x80z", ".z"},
        {"a\xe2\x80\x80" "b\xe2\x80\x8a" "c\xe2\x80\xaf" "d\xe2\x81\x9f" "e\xe1\x9a\x80", "a.b.c.d.e."},
        {"\xe2\x80\x93\xc3\xa9", "\xe2\x80\x93\xc3\xa9"},            // a dash and a letter stay
        {"\x02" "b\x1b", "b."},
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        CHECK_EQ(irc_plain_name(out, sizeof(out), t[i].in), strlen(t[i].want));
        EQ(out, t[i].want);
    }
    CHECK_EQ(irc_plain_name(out, 4, "a\tbcd"), 3);
    EQ(out, "a.b");
}

TEST(plain_text_is_cut_on_a_character) {
    char out[6];
    CHECK_EQ(irc_plain(out, sizeof(out), "abcd\xc3\xa9"), 4);
    EQ(out, "abcd");
    CHECK_EQ(irc_plain(out, sizeof(out), "abc\xc3\xa9z"), 5);
    CHECK_EQ(irc_plain(out, 1, "abc"), 0);
}

TEST(ctcp) {
    char w[8];
    const char *rest;
    char a[] = "\x01" "ACTION waves a hand\x01";
    CHECK(irc_ctcp(a, w, sizeof(w), &rest));
    EQ(w, "ACTION");
    EQ(rest, "waves a hand");
    char b[] = "\x01version";
    CHECK(irc_ctcp(b, w, sizeof(w), &rest));
    EQ(w, "VERSION");
    EQ(rest, "");
    char c[] = "\x01" "ALONGERWORD x\x01";
    CHECK(irc_ctcp(c, w, sizeof(w), &rest));
    EQ(w, "ALONGER");
    EQ(rest, "x");
    char d[] = "hi", e[] = "\x01", f[] = "\x01\x01", g[] = "\x01 x\x01", h[] = "";
    CHECK(!irc_ctcp(d, w, sizeof(w), &rest));
    CHECK(!irc_ctcp(e, w, sizeof(w), &rest));
    CHECK(!irc_ctcp(f, w, sizeof(w), &rest));
    CHECK(!irc_ctcp(g, w, sizeof(w), &rest));
    CHECK(!irc_ctcp(h, w, sizeof(w), &rest));
}

TEST(names) {
    CHECK(irc_same("Nick[a]", "nICK{A}", true));
    CHECK(!irc_same("Nick[a]", "nICK{A}", false));
    CHECK(irc_same("a~", "A^", true));
    CHECK(!irc_same("ab", "abc", true));
    CHECK(!irc_same("abc", "ab", true));
    CHECK(irc_nick_ok("sos-board_1"));
    CHECK(irc_nick_ok("[a]"));
    CHECK(!irc_nick_ok(""));
    CHECK(!irc_nick_ok("1a"));
    CHECK(!irc_nick_ok("-a"));
    CHECK(!irc_nick_ok("a b"));
    CHECK(!irc_nick_ok("a!b"));
    CHECK(!irc_nick_ok("caf\xc3\xa9"));
    CHECK(!irc_nick_ok("a234567890123456789012345678901"));
    CHECK(irc_is_channel("#a"));
    CHECK(irc_is_channel("&local"));
    CHECK(!irc_is_channel("a"));
    CHECK(!irc_is_channel("#a,#b"));
    CHECK(!irc_is_channel("#a b"));
    CHECK(!irc_is_channel("#a\x07"));
    CHECK(irc_target_ok("NickServ"));
    CHECK(!irc_target_ok(":x"));
    CHECK(!irc_target_ok(""));
    char longname[IRC_NAME_MAX + 1];
    memset(longname, 'a', sizeof(longname));
    longname[IRC_NAME_MAX] = '\0';
    CHECK(!irc_target_ok(longname));
    longname[IRC_NAME_MAX - 1] = '\0';
    CHECK(irc_target_ok(longname));
}

TEST_MAIN(
    RUN(lines_end_in_cr_lf_or_either);
    RUN(tags_are_skipped_and_a_nul_shows);
    RUN(a_long_line_is_cut_and_the_next_one_whole);
    RUN(a_message_is_taken_apart);
    RUN(what_is_no_message_is_refused);
    RUN(a_line_is_put_together);
    RUN(a_line_is_never_over_its_limit);
    RUN(formatting_codes_are_left_out);
    RUN(what_a_terminal_acts_on_is_left_out);
    RUN(a_name_is_one_word);
    RUN(plain_text_is_cut_on_a_character);
    RUN(ctcp);
    RUN(names);
)
