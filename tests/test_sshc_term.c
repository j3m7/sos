// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What passes between the terminal and an interactive SSH session (src/ssh/sshc_term.c).

#include "ssh/sshc_term.h"

#include <stdio.h>
#include <string.h>

#include "termsim.h"
#include "test.h"

static char out[4096];

// The filter's output for `in`, given in pieces of `piece` bytes.
static const char *filtered(const char *in, size_t len, size_t piece) {
    static sshc_term_t t;
    sshc_term_init(&t);
    size_t n = 0;
    for (size_t i = 0; i < len; i += piece)
        n += sshc_term_filter(&t, (const uint8_t *)in + i, len - i < piece ? len - i : piece,
                              out + n);
    out[n] = '\0';
    return out;
}

static void gives(const char *in, const char *want) {
    for (size_t piece = 1; piece <= strlen(in) + 1; piece++) {
        const char *got = filtered(in, strlen(in), piece);
        CHECK(!strcmp(got, want));
        if (strcmp(got, want)) {
            fprintf(stderr, "    for \"");
            for (const char *p = in; *p; p++)
                fprintf(stderr, *p >= 0x20 && *p < 0x7f ? "%c" : "\\x%02x", (unsigned char)*p);
            fprintf(stderr, "\"\n");
            return;
        }
    }
}

TEST(what_programs_draw_with_passes) {
    static const char *const as_is[] = {
        "plain text\r\n\ttab\b\a", "gr\xc3\xbc\xc3\x9f \xe6\xbc\xa2 \xf0\x9f\x98\x80",
        "\x1b[H\x1b[2J\x1b[12;40H\x1b[K\x1b[1;31;48;5;200m\x1b[38:2:1:2:3m\x1b[m",
        "\x1b[5A\x1b[B\x1b[3L\x1b[M\x1b[4P\x1b[2@\x1b[7X\x1b[2;20r\x1b[S\x1b[3T\x1b[4h\x1b[4l",
        "\x1b" "7\x1b" "8\x1bM\x1b" "D\x1b" "E\x1b=\x1b>\x1b(0\x1b(B\x1b)A\x0e\x0f",
        "\x1b[?1h\x1b[?1049h\x1b[?25l\x1b[?7l\x1b[?2004h\x1b[?5h\x1b[s\x1b[u\x1b[80b",
    };
    for (unsigned i = 0; i < sizeof(as_is) / sizeof(as_is[0]); i++)
        gives(as_is[i], as_is[i]);
}

TEST(the_rest_is_dropped_whole) {
    gives("a\x1b]0;title\ab", "ab");                    // the title, the clipboard, links
    gives("a\x1b]52;c;aGk=\x1b\\b", "ab");
    gives("a\x1b]8;;http://x\x1b\\b", "ab");
    gives("a\x1bPq#0\nabc\x1b\\b\x1b_x\x1b\\c\x1b^x\x1b\\d\x1bXx\x1b\\e", "abcde");
    gives("a\x1b[cb\x1b[>cc\x1b[6nd\x1b[?6ne\x1b[5nf\x1bZg", "abcdefg");     // it would answer
    gives("a\x1b[18tb\x1b[>0qc\x1b[?u\x1b[>1u\x1b[=1;1ud\x1b[?996ne\x1b[1$pf", "abcdef");
    gives("a\x1b[?1000hb\x1b[?1006hc\x1b[?1;2;3;4;5Td\x1b[1;2;3;4;5Te", "abcde");   // the mouse
    gives("a\x1b[5ib\x1b[?5ic\x1b" "cd\x1b#8e\x1b%Gf\x1b(Kg\x1bNh", "abcdefgh");
    gives("a\x1b[20hb\x1b[?3hc\x1b[?6hd\x1b[2;4he\x1b[!pf\x1b[2 qg", "abcdefg");
    gives("a\x1bHb\x1b[gc\x1b[3gd\x1b[3Je\x1b[2;3Jf\x1b[03Jg", "abcdefg");  // tab stops, the scrollback
    gives("a\x1b[99999bb\x1b[1;123456mc", "abc");       // work for the terminal
    gives("a\xc2\x9b" "31mb", "a.31mb");                // 8-bit controls, bidi
    gives("a\x9b" "31mb\xe2\x80\xae" "c", "a.31mb.c");
    gives("a\x1b[31\x9bmb", "ab");
    gives("a\x7f\x01\x05\x16" "b", "ab");
}

TEST(of_several_modes_the_known_ones_pass) {
    gives("\x1b[?12;25h", "\x1b[?25h");
    gives("\x1b[?1000;1049;7l", "\x1b[?1049;7l");
    gives("\x1b[?;25h", "\x1b[?25h");
    gives("\x1b[?25;h", "\x1b[?25h");
    gives("\x1b[?25:1h", "");
    gives("\x1b[?h", "");
}

TEST(a_cut_or_interrupted_sequence) {
    gives("a\x1b[31\x1b[32mb", "a\x1b[32mb");           // ESC starts anew
    gives("a\x1b]0;x\x1b[1mb", "a\x1b[1mb");
    gives("a\x1b[31\x18mb", "amb");                     // CAN and SUB end it
    gives("a\x1b]0;x\x1a" "b", "ab");
    gives("a\x1b[3\r\n1mb", "a\r\n\x1b[31mb");          // a control inside acts at once
    gives("a\x1b[31", "a");                             // never whole: never shown
    gives("a\xc3\x1b[1mb", "a.\x1b[1mb");
    char longer[200] = "a\x1b[", *p = longer + 3;
    for (int i = 0; i < 70; i++)
        *p++ = i % 2 ? '1' : ';';
    strcpy(p, "mb");
    gives(longer, "ab");
    CHECK(!strcmp(filtered("a\0b", 3, 3), "ab"));
}

TEST(the_terminal_is_put_back) {
    static const char *const left[] = {
        "$ exit\r\n", "\x1b[8mhidden", "\x1b[8;31m\x1b[?1049h\x1b[mvi", "\x0e\x1b[?1049h\x0f",
        "\x1b(0\x1b)0\x1b[?1049h\x1b(B\x1b)B", "\x1b[7m\x1b[?1049h\x1b[2;20r\x1b[m",
        "\x1b[7m\x1b" "7\x1b[m\x1b[2;20r", "\x1b[?1h\x1b=\x1b[?5h\x1b[?2004h\x1b[4h",
        "\x1b[?7;25l", "\x1b[7m\x1b[?1048h\x1b[m\x1b[?47h", "\x1b[?1049h\x1b[?1h\x1b[?25l\x1b[4h",
        "\x1b[?5;.9h\x1b[?1049;:h", "\x1b[?1h\x1b[?1l\x1b[?25l\x1b[?25h\x1b[4h\x1b[4l\x1b=\x1b>",
    };
    char end[SSHC_TERM_RESET];
    for (unsigned i = 0; i < sizeof(left) / sizeof(left[0]); i++) {
        sshc_term_t t;
        termsim_t sim = {0};
        sshc_term_init(&t);
        size_t n = sshc_term_filter(&t, (const uint8_t *)left[i], strlen(left[i]), out);
        termsim_feed(&sim, out, n);
        termsim_t then = sim;
        n = sshc_term_reset(&t, end);
        CHECK(n < sizeof(end));
        termsim_feed(&sim, end, n);
        CHECK(termsim_clean(&sim));
        if (!termsim_clean(&sim))
            fprintf(stderr, "    after line %u\n", i);
        sim = (termsim_t){0};                           // the console's lock, or another terminal
        n = sshc_term_again(&t, end);
        CHECK(n < sizeof(end));
        termsim_feed(&sim, end, n);
        CHECK(termsim_same_modes(&sim, &then));
        if (!i)
            CHECK_EQ(n, 0);
    }
    sshc_term_t t;                                      // what moves the cursor: only if need be
    sshc_term_init(&t);
    size_t n = sshc_term_filter(&t, (const uint8_t *)"$ exit\r\n", 8, out);
    CHECK_EQ(n, 8);
    n = sshc_term_reset(&t, end);
    CHECK(!strstr(end, "1049") && !strstr(end, "\x1b[r") && end[n - 1] == 'm');
    sshc_term_filter(&t, (const uint8_t *)"$ ", 2, out);
    n = sshc_term_reset(&t, end);
    CHECK(!strcmp(end + n - 2, "\r\n"));                // the prompt gets a line of its own
}

// The window's size is asked for in the far corner; other questions about the cursor aren't told.
TEST(a_question_for_the_size_is_told) {
    static const struct {
        const char *in;
        bool asked;
    } t[] = {
        {"\x1b[999;999H\x1b[6n", true}, {"\x1b" "7\x1b[r\x1b[9999;9999f\x1b[6n\x1b" "8", true},
        {"\x1b[999;999H\x1b[6nmore\x1b[H", true}, {"\x1b[6n", false}, {"\x1b[24;80H\x1b[6n", false},
        {"\x1b[999H\x1b[6n", false}, {"\x1b[999;1H\x1b[6n", false}, {"\x1b[1;999H\x1b[6n", false},
        {"\x1b[1;999;999H\x1b[6n", false}, {"\x1b[999;999Hx\x1b[6n", false},
        {"\x1b[999;999H\r\x1b[6n", false}, {"\x1b[999;999H\x1b[A\x1b[6n", false},
        {"\x1b[999;999H\x1b" "8\x1b[6n", false}, {"\x1b[999;999H\x1b[5n", false},
        {"\x1b[999;999H\x1b[?6n", false}, {"\x1b[999;999H", false},
    };
    for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++)
        for (size_t len = strlen(t[i].in), piece = 1; piece <= len; piece++) {
            sshc_term_t f;
            sshc_term_init(&f);
            for (size_t at = 0; at < len; at += piece) {
                size_t n = sshc_term_filter(&f, (const uint8_t *)t[i].in + at,
                                            len - at < piece ? len - at : piece, out);
                out[n] = '\0';
                CHECK(!strstr(out, "6n"));
            }
            CHECK_EQ(f.size_asked, t[i].asked);
        }
}

static const char *typed(const char *in, char action[8]) {
    static sshc_esc_t e;
    memset(&e, 0, sizeof(e));
    size_t n = 0, k, a = 0;
    for (; *in; in++) {
        sshc_key_action_t act = sshc_esc_feed(&e, *in, out + n, &k);
        n += k;
        if (act != SSHC_KEY_SEND)
            action[a++] = act == SSHC_KEY_LEAVE ? '.' : '?';
    }
    out[n] = action[a] = '\0';
    return out;
}

TEST(the_escape_counts_at_the_start_of_a_line) {
    static const struct {
        const char *in, *sent, *action;
    } t[] = {
        {"ls ~.\r", "ls ~.\r", ""}, {"~.", "", "."}, {"ls\r~.", "ls\r", "."}, {"~~.", "~.", ""},
        {"~?x", "x", "?"}, {"~?~.", "", "?."}, {"~a\r", "~a\r", ""}, {"~\r~.", "~\r", "."},
        {"\x03~.", "\x03~.", ""}, {"~", "", ""},
    };
    char action[8];
    for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        CHECK(!strcmp(typed(t[i].in, action), t[i].sent));
        CHECK(!strcmp(action, t[i].action));
    }
}

TEST(the_size_is_taken_out_of_the_typing) {
    static const struct {
        const char *in, *typed;
        unsigned rows, cols;
    } t[] = {
        {"\x1b[24;80R", "", 24, 80}, {"ab\x1b[50;132Rcd", "abcd", 50, 132},
        {"\x1b[A\x1b[24;80R", "\x1b[A", 24, 80}, {"\x1b\x1b[24;80R", "\x1b", 24, 80},
        {"\x1b[1;5Cx", "\x1b[1;5Cx", 0, 0}, {"\x1b[;5Rx", "\x1b[;5Rx", 0, 0},
        {"\x1b[12345;1Rx", "\x1b[12345;1Rx", 0, 0}, {"\x1b[9999;9999R", "", 9999, 9999},
        {"\x1b[1;2;3Rx", "\x1b[1;2;3Rx", 0, 0},
    };
    for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        sshc_size_t s = {0};
        unsigned rows = 0, cols = 0;
        size_t n = 0, k;
        for (const char *p = t[i].in; *p; p++) {
            sshc_size_feed(&s, *p, out + n, &k, &rows, &cols);
            n += k;
        }
        out[n] = '\0';
        CHECK(!strcmp(out, t[i].typed));
        CHECK_EQ(rows, t[i].rows);
        CHECK_EQ(cols, t[i].cols);
        CHECK_EQ(s.len, 0);
    }
}

TEST_MAIN(
    RUN(what_programs_draw_with_passes);
    RUN(the_rest_is_dropped_whole);
    RUN(of_several_modes_the_known_ones_pass);
    RUN(a_cut_or_interrupted_sequence);
    RUN(the_terminal_is_put_back);
    RUN(a_question_for_the_size_is_told);
    RUN(the_escape_counts_at_the_start_of_a_line);
    RUN(the_size_is_taken_out_of_the_typing);
)
