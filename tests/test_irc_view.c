// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/irc/irc_view.c on a terminal emulator: wrapping, scrolling while lines come and go, the
// typed line, and rows drawn while the log moves on under the frame.

#include <stdio.h>
#include <string.h>

#include "irc_view.h"
#include "line.h"

#include "termemu.h"
#include "test.h"
#include "uihost.h"

#define EQ(a, b) do {                                                       \
        const char *a_ = (a), *b_ = (b);                                    \
        CHECK(!strcmp(a_, b_));                                             \
        if (strcmp(a_, b_) != 0)                                            \
            printf("    got \"%s\", expected \"%s\"\n", a_, b_);            \
    } while (0)
#define CTRL(ch) ((ch) & 0x1f)

static irc_client_t c;
static irc_view_t v;
static char logbuf[IRC_LOG_MIN];

static void draw(void) {
    static char out[SCREEN_ROW_BYTES];
    if (v.behind) {
        v.behind = false;
        ui_screen_changed(v.scr);
    }
    while (!screen_drawn(ui_host_screen)) {
        size_t n = screen_draw(ui_host_screen, out, sizeof(out));
        CHECK(n > 0);
        t_feed(out, n);
    }
}

static void size(int rows, int cols) {
    t_reset(rows, cols);
    ui_host_size(v.scr, rows, cols);
    draw();
}

static void begin(int rows, int cols) {
    irc_client_init(&c, logbuf, sizeof(logbuf));
    strcpy(c.s.nick, "me");
    ui_screen_free(v.scr);
    ui_line_free(v.typed);
    ui_host_screen = NULL;
    CHECK(irc_view_init(&v, &c, "irc.example"));
    size(rows, cols);
}

static void add(const char *text) {
    irc_client_say(&c, text);
    irc_view_log_changed(&v);
    draw();
}

static irc_view_did_t key(int k) {
    irc_view_did_t d = irc_view_key(&v, k);
    draw();
    return d;
}

static void type(const char *s) {
    for (; *s; s++)
        key((unsigned char)*s);
}

TEST(lines_and_status) {
    begin(8, 60);
    EQ(t_line(0), "");
    CHECK(strstr(t_line(6), "(no channel) | me on irc.example") != NULL);
    EQ(t_line(7), ">");
    add("one");
    add("two");
    EQ(t_line(0), "-!- one");
    EQ(t_line(1), "-!- two");
    for (int i = 0; i < 9; i++) {
        char s[8];
        snprintf(s, sizeof(s), "l%d", i);
        add(s);
    }
    EQ(t_line(0), "-!- l3");                        // the newest at the bottom
    EQ(t_line(5), "-!- l8");
    irc_view_state(&v, "disconnected");
    draw();
    CHECK(strstr(t_line(6), "disconnected | /help") != NULL);
    irc_view_message(&v, "a message");
    draw();
    EQ(t_line(6), "a message");
    key('x');
    CHECK(strstr(t_line(6), "irc.example") != NULL);
}

TEST(long_lines_wrap_at_words) {
    begin(10, 20);
    add("the quick brown fox jumps");
    EQ(t_line(0), "-!- the quick brown");
    EQ(t_line(1), "  fox jumps");
    add("abcdefghijklmnopqrstuvwxyz0123456789ABCDEFGH");
    EQ(t_line(2), "-!-");
    EQ(t_line(3), "  abcdefghijklmnopqr");
    EQ(t_line(4), "  stuvwxyz0123456789");
    EQ(t_line(5), "  ABCDEFGH");
    // A wide character isn't cut in two by the edge.
    begin(10, 20);
    add("1234567890\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5");
    EQ(t_line(0), "-!-");
    EQ(t_line(1), "  1234567890\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5");
    EQ(t_line(2), "  \xe6\x97\xa5\xe6\x97\xa5");
}

TEST(scrolling_stays_where_it_is) {
    begin(6, 40);
    for (int i = 0; i < 20; i++) {
        char s[8];
        snprintf(s, sizeof(s), "l%d", i);
        add(s);
    }
    EQ(t_line(3), "-!- l19");
    key(KEY_PGUP);
    EQ(t_line(0), "-!- l13");
    CHECK(strstr(t_line(4), "scrolled") != NULL);
    add("new");
    EQ(t_line(0), "-!- l13");
    key(KEY_UP);
    EQ(t_line(0), "-!- l12");
    key(KEY_DOWN);
    key(KEY_PGDN);
    key(KEY_PGDN);
    EQ(t_line(3), "-!- new");
    CHECK(v.follow);
    add("newer");
    EQ(t_line(3), "-!- newer");
    for (int i = 0; i < 20; i++)
        key(KEY_PGUP);
    EQ(t_line(0), "-!- l0");
    // The line at the top goes from the log: the oldest there is takes its place.
    char big[500];
    memset(big, 'x', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    for (int i = 0; i < 12; i++)
        add(big);
    CHECK(c.log.first > 0);
    CHECK_EQ(v.top.line, c.log.first);
    CHECK(!v.follow);
    key(KEY_CTRL_END);
    CHECK(v.follow);
    size(12, 80);
    CHECK(strstr(t_line(9), "xxx") != NULL);
    key(KEY_PGUP);
    size(4, 20);
    size(200, 400);
    key(KEY_PGDN);
    CHECK(v.follow);
}

// The list of conversations over it closes: the same size again.
TEST(the_same_size_moves_nothing) {
    begin(6, 20);
    for (int i = 0; i < 6; i++)
        add("the quick brown fox jumps");
    key(KEY_PGUP);
    while (!v.top.at)
        key(KEY_UP);
    irc_row_t top = v.top;
    size(6, 20);
    CHECK(v.top.line == top.line && v.top.at == top.at);
    EQ(t_line(0), "  fox jumps");
    size(6, 30);
    CHECK_EQ(v.top.at, 0);
}

TEST(the_log_moves_on_under_a_frame) {
    begin(20, 40);
    for (int i = 0; i < 15; i++)
        add("short");
    ui_screen_changed(v.scr);
    screen_invalidate(ui_host_screen);
    // A few bytes at a time, with lines coming in between that push the oldest out.
    char out[64], big[600];
    memset(big, 'y', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    int rounds = 0;
    while (!screen_drawn(ui_host_screen) && rounds < 2000) {
        size_t n = screen_draw(ui_host_screen, out, sizeof(out));
        t_feed(out, n);
        irc_client_say(&c, big);
        irc_view_log_changed(&v);
        rounds++;
    }
    CHECK(rounds < 2000);                           // the frame ends, whatever comes
    EQ(t_line(19), ">");
    draw();
    CHECK(strstr(t_line(17), "yyy") != NULL);
}

TEST(typing) {
    char line[IRC_VIEW_LINE + 1];
    begin(6, 20);
    type("hello");
    EQ(t_line(5), "> hello");
    CHECK_EQ(t_row, 5);
    CHECK_EQ(t_col, 7);
    key(KEY_HOME);
    type("oh ");
    key(CTRL('E'));
    key(0x7f);
    CHECK_EQ(key('\r'), IRC_VIEW_ENTER);
    CHECK(irc_view_line(&v, line));
    EQ(line, "oh hell");
    irc_view_clear_line(&v);
    draw();
    EQ(t_line(5), ">");
    // Longer than the row: the cursor stays in it.
    type("0123456789abcdefghijklmnop");
    CHECK(t_col < 20);
    CHECK(strstr(t_line(5), "p") != NULL);
    key(KEY_HOME);
    EQ(t_line(5), "> 0123456789abcdefgh");
    CHECK_EQ(t_col, 2);
    key(CTRL('E'));
    key(CTRL('W'));
    EQ(t_line(5), ">");
    key(CTRL('Y'));
    CHECK(strstr(t_line(5), "p") != NULL);
    key(CTRL('U'));
    EQ(t_line(5), ">");
    // Whole characters, and none a terminal would act on.
    type("caf\xc3\xa9 \xe2\x80\xae\x9b\xc3z\x1b\t");
    CHECK(irc_view_line(&v, line));
    EQ(line, "caf\xc3\xa9 z");
    // Too long: said, not cut.
    for (int i = 0; i <= IRC_VIEW_LINE; i++)
        key('a');
    CHECK(!irc_view_line(&v, line));
    CHECK_EQ(strlen(line), IRC_VIEW_LINE);          // its own limit, though there is room for more
    CHECK_EQ(key(CTRL('N')), IRC_VIEW_NEXT);
    CHECK_EQ(key(CTRL('P')), IRC_VIEW_PREV);
    CHECK_EQ(key(CTRL('O')), IRC_VIEW_CHANNELS);
    CHECK_EQ(key(CTRL('Q')), IRC_VIEW_LEAVE);
}

// sdk/view/line.c by itself: which keys are the line's, and both ends of a status row.
TEST(a_line_and_a_status_row) {
    ui_line_t l;
    char out[SCREEN_ROW_BYTES], text[9];
    ui_line_init(&l, 8);
    CHECK(ui_line_empty(&l));
    static const int not[] = { '\r', '\n', KEY_UP, KEY_DOWN, KEY_PGUP, KEY_PGDN, CTRL('C'), CTRL('G'), CTRL('N'), 0x1b, KEYS_NONE, KEY_RESIZED };
    for (size_t i = 0; i < sizeof(not) / sizeof(*not); i++)
        CHECK(!ui_line_key(&l, not[i]));
    CHECK(ui_line_empty(&l));
    for (const char *p = "abcdefgh"; *p; p++)
        CHECK(ui_line_key(&l, *p));
    CHECK(ui_line_text(&l, text));
    EQ(text, "abcdefgh");
    CHECK(ui_line_key(&l, 'i'));                    // the line's key, and the line is full
    CHECK(!ui_line_text(&l, text));
    EQ(text, "abcdefgh");
    // Six columns: "$ ", three and the cursor's own. It goes to the middle when it was outside.
    CHECK_EQ(ui_line_cursor(&l, "$ ", 6), 4);
    out[ui_line_row(&l, "$ ", out, 0, 6)] = '\0';
    EQ(out, "$ h");
    CHECK(ui_line_key(&l, KEY_HOME));
    CHECK_EQ(ui_line_cursor(&l, "$ ", 6), 3);
    out[ui_line_row(&l, "$ ", out, 0, 6)] = '\0';
    EQ(out, "$ abcd");
    ui_line_clear(&l);
    CHECK(ui_line_empty(&l) && ui_line_text(&l, text));
    ui_line_init(&l, 0);                            // not "no limit"
    CHECK(ui_line_key(&l, 'a') && ui_line_key(&l, 'b'));
    CHECK(!ui_line_text(&l, text));
    EQ(text, "a");
    out[ui_status_row(out, 0, 10, "left", "right")] = '\0';
    EQ(out, "\x1b[7mleft right\x1b[m");
    out[ui_status_row(out, 0, 10, "longer", "right")] = '\0';
    EQ(out, "\x1b[7mlongeright\x1b[m");
    out[ui_status_row(out, 0, 4, "left", "right")] = '\0';
    EQ(out, "\x1b[7mrigh\x1b[m");
    out[ui_status_row(out, 0, 6, "\x1b[2J", "")] = '\0';   // nothing a terminal would act on
    EQ(out, "\x1b[7m?[2J  \x1b[m");
}

TEST(rows_keep_to_their_room) {
    // Every width, with the characters that take the most bytes a column.
    for (int cols = SCREEN_COLS_MIN; cols <= 90; cols++) {
        begin(9, cols);
        char s[400] = "";
        for (int i = 0; i < 40; i++)
            strcat(s, i % 9 == 8 ? " " : "e\xcc\x81\xcc\x82");
        add(s);
        strcpy(c.target[0].name, "#abcdefghijklmnopqrstuvwxyz0123456789abcdefghijklmnopqrstuvwxyz");
        c.targets = 1;
        c.current = 0;
        irc_view_state(&v, "disconnected");
        draw();
        for (int i = 0; i < 30; i++)
            type("e\xcc\x81");
    }
}

TEST_MAIN(
    RUN(lines_and_status);
    RUN(long_lines_wrap_at_words);
    RUN(scrolling_stays_where_it_is);
    RUN(the_same_size_moves_nothing);
    RUN(the_log_moves_on_under_a_frame);
    RUN(typing);
    RUN(a_line_and_a_status_row);
    RUN(rows_keep_to_their_room);
)
