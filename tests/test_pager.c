// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/edit/pager.c: the pager's window, keys and screen. The screen output goes
// through the tiny terminal in termemu.h, so the tests check what a terminal would show.

#include <stdio.h>
#include <stdlib.h>

#include "core/heap.h"
#include "edit/pager.h"
#include "rowscratch.h"
#include "shell/keys.h"
#include "termemu.h"
#include "test.h"

// --- helpers -------------------------------------------------------------------------------------

static pager_t pg;

// The heap's free bytes as core/heap.c would say (heaptag.c's heap_alloc_reserved() asks): plenty,
// unless a test says otherwise (#541).
static size_t fake_heap_free = 1024 * 1024;
size_t heap_free(void) {
    return fake_heap_free;
}


// A source over a text in RAM that counts its reads, and can fail from an offset on.
typedef struct {
    const char *text;
    size_t len;
    int reads;
    size_t largest;                         // the biggest read asked for
    size_t bytes;                           // bytes read in all
    size_t fail_from;                       // reads reaching this offset fail (0: never)
} src_t;

static src_t source;

static size_t src_read(void *ctx, size_t off, char *buf, size_t n) {
    src_t *s = ctx;
    s->reads++;
    s->bytes += n;
    if (n > s->largest)
        s->largest = n;
    if (s->fail_from && off + n > s->fail_from)
        return off < s->fail_from ? s->fail_from - off : 0;
    CHECK(off + n <= s->len);
    memcpy(buf, s->text + off, n);
    return n;
}

// A size, with a row scratch of exactly that width (rowscratch.h).
static void resize(int rows, int cols) {
    scratch_for(&pg.scr, cols);
    pager_resize(&pg, rows, cols);
}

static void open_text(const char *text, int rows, int cols, size_t window) {
    source = (src_t){ .text = text, .len = strlen(text) };
    pager_source_t src = { .read = src_read, .ctx = &source, .size = source.len };
    CHECK(pager_init(&pg, "test.txt", src, window));
    scratch_for(&pg.scr, 80);
    t_reset(rows, cols);
    resize(rows, cols);
}

// The clock pager_step() is given: a second a step, so each step may redraw the progress.
static uint64_t clock_us;
static uint64_t step_clock(void) {
    clock_us += PAGER_PROGRESS_US;
    return clock_us;
}

static void draw(void) {
    static char out[65536];
    while (!screen_drawn(&pg.scr)) {
        size_t n = screen_draw(&pg.scr, out, sizeof(out));
        CHECK(n > 0);
        t_feed(out, n);
    }
}

static pager_action_t key(int k) {
    return pager_key(&pg, k);
}

static void keys(const char *s) {
    for (; *s; s++)
        pager_key(&pg, (unsigned char)*s);
}

// The status row (the last one).
static const char *status(void) {
    return t_line(t_rows - 1);
}

// 1..n lines of "line <i> ..." text.
static char *numbered(int n, const char *tail) {
    char *text = malloc((size_t)n * 64 + 1);
    size_t o = 0;
    for (int i = 1; i <= n; i++)
        o += (size_t)sprintf(text + o, "line %d%s\n", i, tail);
    return text;
}

#define CHECK_LINE(r, expected) do {                                                        \
        const char *l_ = t_line(r);                                                         \
        test_checks++;                                                                      \
        if (strcmp(l_, (expected))) {                                                       \
            test_failures++;                                                                \
            fprintf(stderr, "%s:%d: %s: row %d is \"%s\", expected \"%s\"\n",                \
                    __FILE__, __LINE__, test_current, (r), l_, (expected));                 \
        }                                                                                   \
    } while (0)

// Row r's reverse-video cells, as t_rev_line() shows them ('^' under each).
#define CHECK_REV(r, expected) do {                                                         \
        const char *l_ = t_rev_line(r);                                                     \
        test_checks++;                                                                      \
        if (strcmp(l_, (expected))) {                                                       \
            test_failures++;                                                                \
            fprintf(stderr, "%s:%d: %s: row %d inverted \"%s\", expected \"%s\"\n",         \
                    __FILE__, __LINE__, test_current, (r), l_, (expected));                 \
        }                                                                                   \
    } while (0)

// --- tests ---------------------------------------------------------------------------------------

TEST(shows_text_and_status) {
    open_text("one\ntwo\nthree\n", 6, 40, 0);
    draw();
    CHECK_LINE(0, "one");
    CHECK_LINE(1, "two");
    CHECK_LINE(2, "three");
    CHECK_LINE(3, "~");                     // no empty line after the last newline
    CHECK_LINE(4, "~");
    CHECK(strstr(status(), "q quits") != NULL);     // the first status is the hint
    key('j');                               // nothing to scroll: the text fits
    draw();
    CHECK_LINE(0, "one");
    CHECK(strstr(status(), "test.txt") != NULL);
    CHECK(strstr(status(), "lines 1-3/3 END") != NULL);
    CHECK(!t_cursor_on);                    // no cursor while reading
    pager_free(&pg);
}

TEST(no_newline_at_the_end_and_empty_text) {
    open_text("one\ntwo", 5, 40, 0);
    key('j');
    draw();
    CHECK_LINE(0, "one");
    CHECK_LINE(1, "two");
    CHECK(strstr(status(), "lines 1-2/2 END") != NULL);
    pager_free(&pg);

    open_text("", 5, 40, 0);
    key('j');
    draw();
    CHECK_LINE(0, "~");
    CHECK(strstr(status(), "empty") != NULL);
    pager_free(&pg);
}

TEST(pages_lines_and_ends) {
    char *text = numbered(100, "");
    open_text(text, 12, 40, 0);                // 11 text rows
    key('h');
    draw();
    CHECK(strstr(status(), "Space/b page") != NULL);

    key(' ');
    draw();
    CHECK_LINE(0, "line 12");
    CHECK(strstr(status(), "lines 12-22") != NULL);
    CHECK(strstr(status(), "/100") == NULL);        // the total isn't known yet
    CHECK(strstr(status(), "%") != NULL);
    key('b');
    draw();
    CHECK_LINE(0, "line 1");
    CHECK(strstr(status(), "lines 1-11 ") != NULL);
    key(KEY_PGDN);
    key('j');
    key('\r');
    key(KEY_DOWN);
    draw();
    CHECK_LINE(0, "line 15");
    key('k');
    key(KEY_UP);
    draw();
    CHECK_LINE(0, "line 13");
    key('d');                               // half a page: 5 lines
    draw();
    CHECK_LINE(0, "line 18");
    key('u');
    draw();
    CHECK_LINE(0, "line 13");
    key('G');                               // the last line on the bottom row
    draw();
    CHECK_LINE(0, "line 90");
    CHECK_LINE(10, "line 100");
    CHECK(strstr(status(), "lines 90-100/100 END") != NULL);
    key(' ');                               // can't go further
    draw();
    CHECK_LINE(0, "line 90");
    key('k');
    draw();
    CHECK_LINE(0, "line 89");
    CHECK(strstr(status(), "lines 89-99/100 ") != NULL);
    CHECK(strstr(status(), "END") == NULL);
    key('g');
    draw();
    CHECK_LINE(0, "line 1");
    CHECK(strstr(status(), "lines 1-11/100 ") != NULL);
    key(KEY_END);
    draw();
    CHECK_LINE(10, "line 100");
    key(KEY_HOME);
    draw();
    CHECK_LINE(0, "line 1");
    pager_free(&pg);
    free(text);
}

TEST(a_small_window_reads_the_text_in_pieces) {
    char *text = numbered(300, " of the text");            // about 5.5 KB
    open_text(text, 10, 40, 64);                           // 64 bytes of it at a time
    CHECK_EQ(pg.win_cap, 64);
    draw();
    CHECK_LINE(0, "line 1 of the text");
    CHECK_LINE(8, "line 9 of the text");
    CHECK(source.largest <= 64);
    for (int i = 0; i < 20; i++)
        key(' ');
    draw();
    CHECK_LINE(0, "line 181 of the text");
    CHECK(strstr(status(), "lines 181-189") != NULL);
    key('G');
    draw();
    CHECK_LINE(8, "line 300 of the text");
    CHECK(strstr(status(), "lines 292-300/300 END") != NULL);
    for (int i = 0; i < 7; i++)
        key('k');
    draw();
    CHECK_LINE(0, "line 285 of the text");
    key('g');
    keys("/line 250 \r");                   // across many windows
    draw();
    CHECK_LINE(0, "line 250 of the text");
    CHECK(strstr(status(), "found on line 250") != NULL);
    CHECK(source.reads > 50);               // it really went through the window
    CHECK(source.largest <= 64);
    pager_free(&pg);
    free(text);
}

TEST(the_window_is_loaded_only_at_its_edge) {
    char *text = numbered(300, " of the text");            // about 5.5 KB
    open_text(text, 10, 40, 1024);
    draw();
    int reads = source.reads;
    for (int i = 0; i < 40; i++)            // to the end, 9 lines a time
        key(' ');
    draw();
    CHECK(strstr(status(), "END") != NULL);
    // Forward through 5.5 KB in 1 KB windows, plus the walk back from the end: a handful of
    // reads, not one per line.
    CHECK(source.reads - reads < 20);
    reads = source.reads;
    for (int i = 0; i < 40; i++)
        key('b');
    draw();
    CHECK_LINE(0, "line 1 of the text");
    CHECK(source.reads - reads < 20);
    pager_free(&pg);
    free(text);
}

TEST(a_match_across_the_window_edge) {
    static char text[200];
    memset(text, '0', 60);
    strcpy(text + 60, "needle\nmore\nlast\n");           // "needle" at 60..65 crosses 64
    open_text(text, 6, 80, 64);
    keys("/needle\r");                     // on the top line, through the edge
    draw();
    CHECK_EQ(pg.top, 0);
    CHECK(strstr(status(), "found on line 1") != NULL);
    CHECK_EQ(pg.hit, 60);
    pager_free(&pg);

    memset(text, '0', 62);
    strcpy(text + 62, "\nmore\nlast\n");                 // a match starting with the '\n' at 62
    open_text(text, 6, 80, 64);
    strcpy(pg.last_find, "\nmore");          // (a '\n' can't be typed at the prompt)
    key('n');
    draw();
    CHECK_EQ(pg.hit, 62);
    CHECK_EQ(pg.top, 0);                    // the line holding the match's start
    CHECK_EQ(pg.top_line, 0);
    CHECK(strstr(status(), "found on line 1") != NULL);
    key('n');                               // past it: none, around to the same one
    draw();
    CHECK_EQ(pg.hit, 62);
    CHECK(strstr(status(), "search wrapped around: found on line 1") != NULL);
    pager_free(&pg);
}

TEST(a_taller_terminal_pulls_the_view_back_to_the_end) {
    char *text = numbered(30, "");
    open_text(text, 6, 40, 0);
    key('G');
    CHECK_EQ(pg.top_line, 25);
    resize(20, 40);              // 19 text rows: the last screenful starts at line 12
    t_reset(20, 40);
    draw();
    CHECK_LINE(0, "line 12");
    CHECK_LINE(18, "line 30");
    CHECK(strstr(status(), "lines 12-30/30 END") != NULL);
    pager_free(&pg);
    free(text);
}

TEST(search_forward_wraps_and_fails) {
    char *text = numbered(60, "");
    open_text(text, 6, 40, 0);                 // 5 text rows
    keys("/line 4\r");
    draw();
    CHECK_LINE(0, "line 4");
    CHECK(strstr(status(), "found on line 4") != NULL);
    key('j');                               // any key: the status row is back
    key('k');
    draw();
    CHECK(strstr(status(), "lines 4-8") != NULL);
    key('n');
    draw();
    CHECK_LINE(0, "line 40");
    key('n');
    draw();
    CHECK_LINE(0, "line 41");
    for (int i = 0; i < 8; i++)
        key('n');
    draw();
    CHECK_LINE(0, "line 49");
    key('n');                               // none after: around to the first
    draw();
    CHECK_LINE(0, "line 4");
    CHECK(strstr(status(), "search wrapped around") != NULL);
    keys("/line 59\r");                     // in the last screenful: the end is shown
    draw();
    CHECK_LINE(0, "line 56");
    CHECK_LINE(3, "line 59");
    CHECK(strstr(status(), "found on line 59") != NULL);
    key('x');                               // a key that does nothing clears the message
    draw();
    CHECK(strstr(status(), "lines 56-60/60 END") != NULL);
    keys("/nothing here\r");
    draw();
    CHECK(strstr(status(), "not found") != NULL);
    CHECK_LINE(0, "line 56");               // didn't move
    keys("\x06" "abc");                     // Ctrl-F opens the prompt too
    draw();
    CHECK(strstr(status(), "Search: abc") != NULL);
    CHECK(t_cursor_on);
    CHECK_EQ(t_col, 11);
    keys("\x7f\x7f\x7f\x7f");               // backspace past the start
    key('\r');                              // empty: the last search again
    draw();
    CHECK(strstr(status(), "not found") != NULL);
    keys("/x");
    key(0x03);
    draw();
    CHECK(!pg.finding);
    pager_free(&pg);
    free(text);
}

// The search prompt takes whole characters only (the shared prompt line, #964): one that doesn't
// fit at the cap is refused, so the search never ends in half a character.
TEST(the_search_prompt_takes_only_whole_characters_at_its_cap) {
    open_text("one\ntwo\n", 10, 40, 0);
    key('/');
    for (int i = 0; i < PAGER_FIND_MAX - 1; i++)
        key('a');
    keys("\xe6\xbc\xa2");                   // 3 bytes into the 1 left: none of it
    CHECK_EQ(pg.prompt.len, (size_t)PAGER_FIND_MAX - 1);
    key('b');                               // one byte still fits
    CHECK_EQ(pg.prompt.len, (size_t)PAGER_FIND_MAX);
    key(0x03);
    CHECK(!pg.finding);
    pager_free(&pg);
}

TEST(a_match_on_a_page_shorter_than_the_screen_is_shown) {
    open_text("NAME\n    cat - show a file\nDESCRIPTION\n    a secure secure boot\n    more\n", 10, 40, 0);
    keys("/secure\r");
    draw();
    CHECK_EQ(pg.top, 0);                    // nothing to scroll
    CHECK(strstr(status(), "found on line 4") != NULL);
    CHECK_LINE(3, "    a secure secure boot");
    CHECK_REV(3, "      ^^^^^^ ^^^^^^");     // every match on screen
    CHECK_REV(1, "");
    CHECK(!t_rev_on);                       // switched off at the end of each one
    key('n');                               // the next one, on the same line
    draw();
    CHECK_EQ(pg.hit, (size_t)(strstr(source.text, "secure secure") - source.text) + 7);
    CHECK(strstr(status(), "found on line 4") != NULL);
    key('n');                               // none after: around to the first
    draw();
    CHECK(strstr(status(), "search wrapped around: found on line 4") != NULL);
    keys("/e\r");                           // no capital: NAME's E matches too
    draw();
    CHECK_REV(0, "   ^");
    CHECK_REV(1, "                    ^");    // "show a file": the 'e'
    pager_free(&pg);

    open_text("aaaa b aa\n", 5, 40, 0);     // overlapping matches: one span
    keys("/aa\r");
    draw();
    CHECK_REV(0, "^^^^   ^^");
    pager_free(&pg);
}

TEST(a_new_search_starts_on_the_top_line) {
    char *text = numbered(30, "");
    open_text(text, 6, 40, 0);
    keys("/line 1\r");
    draw();
    CHECK_LINE(0, "line 1");
    CHECK_EQ(pg.hit, 0);
    CHECK(strstr(status(), "found on line 1") != NULL);
    CHECK_REV(0, "^^^^^^");
    key('n');                               // then past it
    draw();
    CHECK_LINE(0, "line 10");
    key('j');
    key('j');
    keys("/line 1\r");                      // a new search: from the top line shown, line 12
    draw();
    CHECK_LINE(0, "line 12");
    pager_free(&pg);
    free(text);
}

TEST(n_goes_through_the_last_screenful_and_wraps) {
    char *text = numbered(30, "");
    open_text(text, 6, 40, 0);              // 5 text rows: the last screenful is lines 26-30
    keys("/line 2\r");
    draw();
    CHECK_LINE(0, "line 2");
    for (int i = 20; i <= 26; i++) {
        key('n');
        draw();
        char want[16];
        snprintf(want, sizeof(want), "line %d", i);
        CHECK_LINE(0, want);
    }
    // The view is on the last screenful: n still goes on, line by line, without moving it.
    for (int i = 27; i <= 29; i++) {
        key('n');
        draw();
        char want[32];
        snprintf(want, sizeof(want), "found on line %d", i);
        CHECK(strstr(status(), want) != NULL);
        CHECK_LINE(0, "line 26");
        CHECK_REV(i - 26, "^^^^^^");
    }
    key('n');                               // none after line 29: around to line 2
    draw();
    CHECK_LINE(0, "line 2");
    CHECK(strstr(status(), "search wrapped around: found on line 2") != NULL);
    key('G');                               // scrolled away from the match: n starts at the top
    key('k');
    key('k');                               // top: line 24
    key('n');
    draw();
    CHECK_LINE(0, "line 24");
    CHECK(strstr(status(), "found on line 24") != NULL);
    pager_free(&pg);
    free(text);
}

TEST(a_search_without_capitals_ignores_case) {
    open_text("Secure boot\nSECURE\nsecure\n", 6, 40, 0);
    keys("/secure\r");
    draw();
    CHECK(strstr(status(), "found on line 1") != NULL);
    CHECK_REV(0, "^^^^^^");
    CHECK_REV(1, "^^^^^^");
    CHECK_REV(2, "^^^^^^");
    keys("/SECURE\r");                      // a capital: exact
    draw();
    CHECK(strstr(status(), "found on line 2") != NULL);
    CHECK_REV(0, "");
    CHECK_REV(1, "^^^^^^");
    CHECK_REV(2, "");
    keys("/Boot\r");
    draw();
    CHECK(strstr(status(), "not found") != NULL);
    pager_free(&pg);
}

TEST(a_match_cut_by_an_edge_leaves_nothing_inverted) {
    open_text("0123456789abcdefghijklmnopqrstuvwxyz\nshort\n", 4, 20, 0);
    keys("/hijklm\r");                      // cut by the right edge
    draw();
    CHECK_REV(0, "                 ^^^");
    CHECK(!t_rev_on);
    key(KEY_RIGHT);                         // and by the left one: columns 10.. shown
    draw();
    CHECK_LINE(0, "abcdefghijklmnopqrst");
    CHECK_REV(0, "       ^^^^^^");
    CHECK(!t_rev_on);
    key(KEY_RIGHT);                         // only its end is shown: columns 20..
    keys("/fghijk\r");
    draw();
    CHECK_LINE(0, "klmnopqrstuvwxyz");
    CHECK_REV(0, "^");
    CHECK(!t_rev_on);
    pager_free(&pg);
}

TEST(matches_in_wide_and_marked_text) {
    // "日本" is two wide characters; "é" a letter with a combining mark (one column).
    open_text("ab 日本 x e\xcc\x81" "e\xcc\x81 z\n", 4, 20, 0);
    keys("/日本\r");
    draw();
    CHECK_REV(0, "   ^^^^");
    keys("/e\r");                           // matches the letter: the unit is shown inverted
    draw();
    CHECK_REV(0, "          ^^");
    keys("/\xcc\x81" "e\r");                // starts on a mark, inside a unit
    draw();
    CHECK(strstr(status(), "found on line 1") != NULL);
    CHECK_REV(0, "          ^^");
    CHECK(!t_rev_on);
    pager_free(&pg);
}

TEST(long_lines_scroll_sideways) {
    open_text("0123456789abcdefghijklmnopqrstuvwxyz\nshort\n", 4, 20, 0);
    key('j');
    draw();
    CHECK_LINE(0, "0123456789abcdefghij");
    CHECK_LINE(1, "short");
    key(KEY_RIGHT);                         // half a screen
    draw();
    CHECK_LINE(0, "abcdefghijklmnopqrst");
    CHECK_LINE(1, "");
    key(KEY_RIGHT);
    draw();
    CHECK_LINE(0, "klmnopqrstuvwxyz");
    key(KEY_LEFT);
    key(KEY_LEFT);
    key(KEY_LEFT);
    draw();
    CHECK_LINE(0, "0123456789abcdefghij");
    pager_free(&pg);
}

TEST(controls_and_wide_characters) {
    open_text("a\tb\x01" "c\n\xe6\xbc\xa2\xe5\xad\x97 wide\n", 4, 20, 0);
    key('j');
    draw();
    CHECK_LINE(0, "a       b?c");
    CHECK_LINE(1, "\xe6\xbc\xa2\xe5\xad\x97 wide");
    pager_free(&pg);
}

TEST(quit_resize_and_log_messages) {
    open_text("x\n", 5, 80, 0);
    key('h');
    draw();
    CHECK(strstr(status(), "q quit") != NULL);     // the whole key list fits 80 columns
    CHECK_EQ(key('q'), PAGER_QUIT);
    CHECK_EQ(key('Q'), PAGER_QUIT);
    CHECK_EQ(key(0x11), PAGER_QUIT);        // Ctrl-Q
    CHECK_EQ(key(0x03), PAGER_QUIT);        // Ctrl-C
    CHECK_EQ(key(0x0c), PAGER_RESIZE);      // Ctrl-L
    CHECK_EQ(key('j'), PAGER_NONE);
    pager_set_log_waiting(&pg, 2);
    draw();
    CHECK(strstr(status(), "2 log messages held (dmesg)") != NULL);
    resize(1000, 1000);
    CHECK_EQ(pg.scr.rows, SCREEN_ROWS_MAX);
    CHECK_EQ(pg.scr.cols, SCREEN_COLS_MAX);
    pager_free(&pg);
}

TEST(a_read_error_is_reported) {
    char *text = numbered(200, " of the text");
    open_text(text, 8, 40, 128);
    source.fail_from = 1000;
    key('G');                               // counting the lines reads past the failure
    draw();
    CHECK(strstr(status(), "read error") != NULL);
    CHECK(pg.failed);
    key('g');                               // the message stays, and no total was kept
    draw();
    CHECK(strstr(status(), "read error") != NULL);
    CHECK_EQ(pg.lines, -1);
    pager_free(&pg);
    free(text);
}

TEST(frames_in_small_pieces_show_the_same) {
    char *text = numbered(30, " of the text, a bit longer than the screen is wide");
    open_text(text, 8, 30, 0);
    static char out[24];
    int calls = 0;
    while (!screen_drawn(&pg.scr) && calls < 10000) {
        t_feed(out, screen_draw(&pg.scr, out, sizeof(out)));
        calls++;
    }
    CHECK(screen_drawn(&pg.scr));
    CHECK_LINE(0, "line 1 of the text, a bit long");
    CHECK_LINE(6, "line 7 of the text, a bit long");
    key(' ');
    while (!screen_drawn(&pg.scr))
        t_feed(out, screen_draw(&pg.scr, out, sizeof(out)));
    CHECK_LINE(0, "line 8 of the text, a bit long");
    CHECK(strstr(status(), "lines 8-14") != NULL);
    pager_free(&pg);
    free(text);
}

// An SSH shell attached again (ssh/detach.h): a new, blank terminal, with a row cut short on the
// old one. screen_new_terminal() drops the rest of that row and redraws everything.
TEST(a_new_terminal_gets_a_whole_frame) {
    char *text = numbered(30, " of the text, a bit longer than the screen is wide");
    open_text(text, 8, 30, 0);
    static char out[24];
    for (int i = 0; i < 3; i++)                     // a frame begun, a row cut, on the old one
        t_feed(out, screen_draw(&pg.scr, out, sizeof(out)));
    CHECK(!screen_drawn(&pg.scr));
    t_reset(8, 30);                                 // the new terminal: nothing on it
    screen_new_terminal(&pg.scr);
    draw();
    CHECK_LINE(0, "line 1 of the text, a bit long");
    CHECK_LINE(6, "line 7 of the text, a bit long");
    CHECK(strstr(status(), "q quits") != NULL);     // the status row too (still the hint)
    // Also after a whole frame: every row is drawn again, not only the changed ones.
    t_reset(8, 30);
    screen_new_terminal(&pg.scr);
    draw();
    CHECK_LINE(0, "line 1 of the text, a bit long");
    CHECK_LINE(3, "line 4 of the text, a bit long");
    pager_free(&pg);
    free(text);
}

TEST(a_big_terminal_is_used_whole) {
    char *text = numbered(500, "");
    open_text(text, 150, 300, 0);
    key('j');
    draw();
    CHECK_LINE(0, "line 2");
    CHECK_LINE(148, "line 150");
    CHECK(strstr(status(), "lines 2-150") != NULL);
    key('G');
    draw();
    CHECK_LINE(148, "line 500");
    CHECK(strstr(status(), "lines 352-500/500 END") != NULL);
    pager_free(&pg);
    free(text);
}

TEST(random_keys_keep_invariants) {
    srand(4321);
    char *text = numbered(400, " words to find");
    open_text(text, 9, 30, 100);
    static const int pool[] = {
        ' ', 'b', 'j', 'k', 'd', 'u', 'g', 'G', 'n', '/', 'l', 'i', '\r', 0x7f, 'h',
        KEY_UP, KEY_DOWN, KEY_PGUP, KEY_PGDN, KEY_LEFT, KEY_RIGHT, KEY_HOME, KEY_END,
    };
    static char out[300];
    for (int i = 0; i < 5000; i++) {
        key(pool[rand() % (int)(sizeof(pool) / sizeof(pool[0]))]);
        CHECK(pg.top <= pg.src.size);
        CHECK(pg.top_line >= 0);
        if (i % 5 == 0)
            while (!screen_drawn(&pg.scr))
                t_feed(out, screen_draw(&pg.scr, out, sizeof(out)));
    }
    CHECK(!pg.failed);
    pager_free(&pg);
    free(text);
}

// --- a text that grows while it is shown ---------------------------------------------------------

static char *grow_buf;                      // the growing text, re-pointed as it moves
static size_t grow_len, grow_cap;

static void grow_open(int rows, int cols, size_t window) {
    grow_len = 0;
    grow_cap = 16;
    grow_buf = malloc(grow_cap);
    pager_source_t src = { .read = pager_read_mem, .ctx = grow_buf, .size = 0, .growing = true };
    CHECK(pager_init(&pg, "grow.txt", src, window));
    scratch_for(&pg.scr, 80);
    t_reset(rows, cols);
    resize(rows, cols);
}

// Append text the way a caller does: realloc, re-point, tell the pager.
static void grow_add(const char *s) {
    size_t n = strlen(s);
    if (grow_len + n > grow_cap) {
        while (grow_len + n > grow_cap)
            grow_cap *= 2;
        grow_buf = realloc(grow_buf, grow_cap);     // may move: the pager is told below
        pg.src.ctx = grow_buf;
    }
    memcpy(grow_buf + grow_len, s, n);
    grow_len += n;
    pager_grow(&pg, grow_len);
}

static void grow_close(void) {
    pager_free(&pg);
    free(grow_buf);
    grow_buf = NULL;
}

TEST(a_growing_source_gets_the_whole_window) {
    grow_open(6, 40, 0);
    CHECK_EQ(pg.win_cap, PAGER_WINDOW);
    key('j');                               // the hint gives way to the status
    draw();
    CHECK_LINE(0, "~");
    CHECK(strstr(status(), "empty") != NULL);
    grow_add("first\n");
    draw();
    CHECK_LINE(0, "first");
    CHECK_LINE(1, "~");
    grow_close();
    open_text("abc\n", 6, 40, 0);           // a fixed source keeps the small window
    CHECK_EQ(pg.win_cap, 4);
    pager_free(&pg);
}

TEST(growth_while_the_view_is_at_the_end) {
    grow_open(6, 40, 0);                    // 5 text rows
    grow_add("one\ntwo\n");
    key('j');
    draw();
    CHECK_LINE(1, "two");
    CHECK_LINE(2, "~");
    CHECK(strstr(status(), "lines 1-2/... END") != NULL);   // no total while growing
    grow_add("three\nfour\nfive\nsix\nseven\n");   // the realloc moves the block more than once
    draw();
    CHECK_LINE(0, "one");                   // the view didn't move: more is below it now
    CHECK_LINE(4, "five");
    CHECK(strstr(status(), "END") == NULL);
    key('G');                               // the end so far
    draw();
    CHECK_LINE(0, "three");
    CHECK_LINE(4, "seven");
    CHECK(strstr(status(), "lines 3-7/... END") != NULL);
    grow_add("eight\n");                    // rows past the end were showing: the frame changes
    CHECK(!screen_drawn(&pg.scr));
    draw();
    CHECK_LINE(4, "seven");
    key(' ');
    key('G');
    draw();
    CHECK_LINE(4, "eight");
    grow_add("nine");                       // a last line without its '\n'
    key('G');
    draw();
    CHECK_LINE(4, "nine");
    grow_add(" and more\n");                // the same line, longer
    draw();
    CHECK_LINE(4, "nine and more");
    grow_close();
}

TEST(growth_while_scrolled_back_does_not_move_the_view) {
    grow_open(6, 40, 0);
    for (int i = 1; i <= 20; i++) {
        char l[32];
        snprintf(l, sizeof(l), "line %d\n", i);
        grow_add(l);
    }
    key('G');
    key('b');                               // a page back from the end so far
    draw();
    CHECK_LINE(0, "line 11");
    char before[64];
    snprintf(before, sizeof(before), "%s", status());
    size_t top = pg.top;
    long top_line = pg.top_line;
    grow_add("line 21\nline 22\nline 23\n");
    CHECK(!screen_drawn(&pg.scr));          // the percentage changed
    draw();
    CHECK_LINE(0, "line 11");
    CHECK_EQ(pg.top, top);
    CHECK_EQ(pg.top_line, top_line);
    CHECK(strcmp(before, status()) != 0);
    CHECK(strstr(status(), "lines 11-15/...") != NULL);
    key('G');
    draw();
    CHECK_LINE(4, "line 23");
    grow_close();
}

// A fresh count of the growing text: '\n's, plus one for a last line without one.
static long fresh_count(void) {
    long n = 0;
    for (size_t i = 0; i < grow_len; i++)
        n += grow_buf[i] == '\n';
    return grow_len > 0 && grow_buf[grow_len - 1] != '\n' ? n + 1 : n;
}

TEST(the_line_count_after_growth_is_a_fresh_count) {
    const char *pieces[] = { "a\nb\n", "c", "d\ne", "\n", "\n\nf\n", "g", "h", "\n" };
    grow_open(6, 40, 64);
    for (size_t i = 0; i < sizeof(pieces) / sizeof(pieces[0]); i++) {
        key('G');
        draw();
        CHECK_EQ(pg.lines, fresh_count());  // counted, as the end was on screen
        grow_add(pieces[i]);
        CHECK_EQ(pg.lines, fresh_count());  // extended, not forgotten
    }
    pager_set_growing(&pg, false);
    key('G');
    draw();
    CHECK(strstr(status(), "/8 END") != NULL);
    grow_close();
}

TEST(the_status_row_while_growing) {
    grow_open(6, 70, 0);
    grow_add("x\ny\n");
    key('h');
    draw();
    CHECK(strstr(status(), "F follow") != NULL);
    key('j');
    draw();
    CHECK(strstr(status(), "lines 1-2/... END") != NULL);
    pager_set_growing(&pg, false);          // complete: the total shows
    draw();
    CHECK(strstr(status(), "lines 1-2/2 END") != NULL);
    CHECK(strstr(status(), "...") == NULL);
    grow_close();
}

TEST(follow_stays_on_the_end_until_a_movement_key) {
    grow_open(5, 40, 0);                    // 4 text rows
    grow_add("1\n2\n3\n4\n5\n6\n");
    key('F');
    draw();
    CHECK_LINE(0, "3");
    CHECK(strstr(status(), "FOLLOW") != NULL);
    grow_add("7\n8\n");
    draw();
    CHECK_LINE(0, "5");
    CHECK_LINE(3, "8");
    key('h');                               // not a movement key
    CHECK(pg.follow);
    key('k');
    CHECK(!pg.follow);
    grow_add("9\n");
    draw();
    CHECK_LINE(0, "4");                     // stayed where it was left
    CHECK(strstr(status(), "FOLLOW") == NULL);
    key('F');
    grow_add("10\n");
    draw();
    CHECK_LINE(3, "10");
    pager_set_growing(&pg, false);
    CHECK(!pg.follow);
    grow_close();
}

TEST(random_keys_with_growth_keep_invariants) {
    srand(8765);
    grow_open(9, 30, 100);
    static const int pool[] = {
        ' ', 'b', 'j', 'k', 'd', 'u', 'g', 'G', 'n', '/', 'l', 'i', '\r', 0x7f, 'h', 'F',
        KEY_UP, KEY_DOWN, KEY_PGUP, KEY_PGDN, KEY_LEFT, KEY_RIGHT, KEY_HOME, KEY_END,
    };
    static char out[300];
    int lines = 0;
    for (int i = 0; i < 5000; i++) {
        if (rand() % 4 == 0) {
            char l[64];
            snprintf(l, sizeof(l), rand() % 7 ? "line %d words to find\n" : "line %d no end", lines++);
            grow_add(l);
        } else {
            key(pool[rand() % (int)(sizeof(pool) / sizeof(pool[0]))]);
        }
        CHECK(pg.top <= pg.src.size);
        CHECK(pg.top_line >= 0);
        if (i % 5 == 0)
            while (!screen_drawn(&pg.scr))
                t_feed(out, screen_draw(&pg.scr, out, sizeof(out)));
    }
    CHECK(!pg.failed);
    grow_close();
}

// --- scans of a big text (#540) ----------------------------------------------------------------

#define BIG_LINES 400000                    // about 10 MB
#define BIG_NEEDLE_LINE 390001              // the line holding "zzz" (1-based)

static char *big_text(void) {
    char *text = malloc((size_t)BIG_LINES * 32 + 1);
    size_t o = 0;
    for (int i = 1; i <= BIG_LINES; i++)
        o += (size_t)sprintf(text + o, i == BIG_NEEDLE_LINE ? "line %d zzz here\n"
                                                             : "line %d of a long file\n", i);
    return text;
}

// One step reads at most a step's worth plus a few windows, whatever the text's size: at() loads
// whole windows, a search that wraps loads one at the start, and a match found then loads the
// line's start and the last screenful.
#define STEP_READ_MAX (PAGER_SCAN_STEP + 3 * PAGER_WINDOW)

// Step a scan to its end: the steps taken, each checked against STEP_READ_MAX.
static unsigned finish_scan(void) {
    unsigned steps = 0;
    while (pager_busy(&pg) && steps < 100000) {
        size_t before = source.bytes;
        pager_step(&pg, step_clock());
        CHECK(source.bytes - before <= STEP_READ_MAX);
        steps++;
    }
    return steps;
}

TEST(the_end_key_on_a_big_text_counts_in_steps) {
    char *text = big_text();
    open_text(text, 10, 60, 0);
    CHECK(source.len > 9u * 1024 * 1024);
    draw();
    source.bytes = 0;
    key('G');
    CHECK(source.bytes <= STEP_READ_MAX);   // the key itself: one step, not the whole text
    CHECK(pager_busy(&pg));
    CHECK_EQ(pg.top, 0u);                   // the view moves once the count is done
    draw();
    CHECK(strstr(status(), "counting lines:") != NULL);
    CHECK(strstr(status(), "Ctrl-C stops") != NULL);
    unsigned steps = finish_scan();
    CHECK(steps > 100);
    CHECK(!pager_busy(&pg));
    CHECK_EQ(pg.lines, (long)BIG_LINES);    // what one synchronous pass gave
    draw();
    CHECK_LINE(8, "line 400000 of a long file");
    char want[64];
    snprintf(want, sizeof(want), "lines %d-%d/%d END", BIG_LINES - 8, BIG_LINES, BIG_LINES);
    CHECK(strstr(status(), want) != NULL);
    source.bytes = 0;
    key('g');
    key('G');                               // counted: the end at once
    CHECK(!pager_busy(&pg));
    CHECK(source.bytes <= 2 * PAGER_WINDOW);
    pager_free(&pg);
    free(text);
}

TEST(a_search_on_a_big_text_runs_in_steps) {
    char *text = big_text();
    open_text(text, 10, 60, 0);
    draw();
    source.bytes = 0;
    keys("/zzz\r");
    CHECK(source.bytes <= STEP_READ_MAX);
    CHECK(pager_busy(&pg));
    draw();
    CHECK(strstr(status(), "searching:") != NULL);
    finish_scan();
    draw();
    CHECK_LINE(0, "line 390001 zzz here");
    char want[64];
    snprintf(want, sizeof(want), "found on line %d", BIG_NEEDLE_LINE);
    CHECK(strstr(status(), want) != NULL);
    // n wraps around: on from the match to the end, then from the start back to it.
    key('n');
    finish_scan();
    draw();
    CHECK(strstr(status(), "search wrapped around: found on line 390001") != NULL);
    // Not found: both parts, then the view stays.
    keys("/no such words\r");
    finish_scan();
    draw();
    CHECK(strstr(status(), "not found") != NULL);
    CHECK_LINE(0, "line 390001 zzz here");
    pager_free(&pg);
    free(text);
}

TEST(a_scan_stops_on_ctrl_c_and_q_quits) {
    char *text = big_text();
    open_text(text, 10, 60, 0);
    draw();
    keys("/no such words\r");
    CHECK(pager_busy(&pg));
    CHECK_EQ(key('j'), PAGER_NONE);         // other keys wait for the scan
    CHECK_EQ(pg.top, 0u);
    CHECK_EQ(key(0x03), PAGER_NONE);          // Ctrl-C
    CHECK(!pager_busy(&pg));
    draw();
    CHECK(strstr(status(), "stopped") != NULL);
    CHECK_LINE(0, "line 1 of a long file");
    key('j');                               // the pager goes on
    draw();
    CHECK_LINE(0, "line 2 of a long file");
    key('G');
    CHECK(pager_busy(&pg));
    CHECK_EQ(key('q'), PAGER_QUIT);
    CHECK(!pager_busy(&pg));
    pager_free(&pg);
    free(text);
}

// Whole UTF-8 sequences only (the lead byte's length, then continuation bytes).
static bool whole_utf8(const char *s) {
    for (const unsigned char *p = (const unsigned char *)s; *p;) {
        int n = *p < 0x80 ? 1 : *p >= 0xf0 ? 4 : *p >= 0xe0 ? 3 : *p >= 0xc0 ? 2 : 0;
        if (!n)
            return false;
        for (int k = 1; k < n; k++)
            if ((p[k] & 0xc0) != 0x80)
                return false;
        p += n;
    }
    return true;
}

// A long name's end, and a message too long for its line, are cut on a character boundary
// (#886): 100 three-byte characters and "x", 301 bytes.
TEST(long_names_and_messages_keep_whole_characters) {
    char name[400] = "";
    for (int i = 0; i < 100; i++)
        strcat(name, "\xe4\xb8\xad");
    strcat(name, "x");
    static const char text[] = "one\n";
    source = (src_t){ .text = text, .len = strlen(text) };
    pager_source_t src = { .read = src_read, .ctx = &source, .size = source.len };
    CHECK(pager_init(&pg, name, src, 0));
    scratch_for(&pg.scr, 80);
    CHECK(!strncmp(pg.name, "...", 3) && whole_utf8(pg.name));
    CHECK_EQ(strlen(pg.name), 3 + 19 * 3 + 1);      // 19 whole characters and "x"
    pager_message(&pg, name);
    CHECK(whole_utf8(pg.prompt.msg) && strlen(pg.prompt.msg) == 126);   // 42 characters of 127 bytes' room
    pager_free(&pg);
}

// The pager's window leaves HEAP_RESERVE free for TLS (#541): refused when it wouldn't, opened
// when it would.
TEST(the_window_leaves_the_heap_reserve) {
    static const char text[] = "one\ntwo\n";
    source = (src_t){ .text = text, .len = strlen(text) };
    pager_source_t src = { .read = src_read, .ctx = &source, .size = source.len, .growing = true };
    fake_heap_free = HEAP_RESERVE + PAGER_WINDOW - 1;           // a whole window: one byte short
    CHECK(!pager_init(&pg, "test.txt", src, 0));
    scratch_for(&pg.scr, 80);
    fake_heap_free = HEAP_RESERVE + PAGER_WINDOW;
    CHECK(pager_init(&pg, "test.txt", src, 0));
    scratch_for(&pg.scr, 80);
    pager_free(&pg);
    fake_heap_free = 1024 * 1024;
}

// A run with no '\n' for megabytes (a disk image, a file of zeros): each key and each frame reads
// a bounded amount, however long the run, as the counts and searches do (PAGER_SCAN_STEP).
#define RUN_LEN (4u * 1024 * 1024)
#define RUN_ROWS 6
// A frame: per text row, the row itself and the walk to the next line, each within two
// PAGER_LINE_MAX; the window may have to be reloaded for each.
#define RUN_FRAME_MAX ((size_t)RUN_ROWS * 4 * (PAGER_LINE_MAX + PAGER_WINDOW))

TEST(a_long_run_without_newlines_reads_a_bounded_amount_a_key) {
    char *text = malloc(RUN_LEN + 8);
    memset(text, 'A', RUN_LEN);
    memcpy(text + RUN_LEN, "\nend\n", 6);
    open_text(text, RUN_ROWS, 60, 0);
    source.bytes = 0;
    draw();                                 // `more <file>`: the first frame
    CHECK(source.bytes <= RUN_FRAME_MAX);
    static const int moves[] = {'j', 'j', ' ', 'k', 'b', 'k'};
    for (size_t i = 0; i < sizeof(moves) / sizeof(moves[0]); i++) {
        source.bytes = 0;
        key(moves[i]);
        draw();
        CHECK(source.bytes <= RUN_FRAME_MAX);
    }
    source.bytes = 0;
    for (int i = 0; i < 2000; i++)          // far to the right in the run
        key(KEY_RIGHT);
    draw();
    CHECK(source.bytes <= RUN_FRAME_MAX);
    pager_free(&pg);
    free(text);
}

// With no share (a caller that steps only while a scan runs, as the mail program's viewer): a size
// seen during a scan is seen to when a key stops the scan.
TEST(a_size_seen_during_a_stopped_scan_needs_no_step) {
    char *text = numbered(5000, "");
    open_text(text, 6, 60, 0);
    key('G');
    while (pager_busy(&pg))
        pager_step(&pg, step_clock());
    key('/');
    keys("zz");
    key('\r');
    CHECK(pager_busy(&pg));
    t_reset(10, 60);
    resize(10, 60);
    CHECK(pager_busy(&pg));
    key(0x03);
    CHECK(!pager_busy(&pg) && !pager_moving(&pg));
    size_t top = pg.top;
    key('k');
    CHECK(pg.top < top);
    pager_free(&pg);
    free(text);
}

// --- lines longer than PAGER_LINE_MAX (pager.h) -----------------------------------------------

#define LM PAGER_LINE_MAX

// The line starts the rule gives, found the slow way: 0, past each '\n' (not at the end), and each
// multiple of LM inside the text with no '\n' in the LM bytes before it.
static size_t ref_starts(const char *t, size_t len, size_t *starts, size_t cap) {
    size_t n = 0;
    for (size_t c = 0; c < len; c++) {
        bool start = c == 0 || t[c - 1] == '\n';
        if (!start && c % LM == 0) {
            start = true;
            for (size_t k = c - LM; k < c; k++)
                if (t[k] == '\n')
                    start = false;
        }
        if (start) {
            CHECK(n < cap);
            if (n < cap)
                starts[n++] = c;
        }
    }
    return n;
}

static char *runs(const char *spec) {       // "A40000\nB5\n": letter, count; other bytes as is
    size_t cap = 1024, len = 0;
    char *t = malloc(cap);
    for (const char *s = spec; *s;) {
        char ch = *s++;
        size_t k = 1;
        if (*s >= '0' && *s <= '9') {
            char *e;
            k = strtoul(s, &e, 10);
            s = e;
        }
        while (len + k + 1 > cap)
            t = realloc(t, cap *= 2);
        memset(t + len, ch, k);
        len += k;
    }
    t[len] = '\0';
    return t;
}

static const char *const long_texts[] = {
    "A16384", "A16385", "A32768", "A32769", "A16383", "A16383\n", "A16384\n", "A16384\nB3",
    "x\nA32868\nend\n", "A16383\nA16384\n", "\nA49152\n\nA16389", "A20000\nB40000\nC10",
    "A16380\nB16380\nC16380\nD3", "A65536", "A65537\n",
};

// Down to the end one line at a time, then back up: the same starts as the rule, the same
// numbers, and the count (the end key) agrees.
TEST(split_lines_walk_and_count_as_the_rule_says) {
    for (size_t t = 0; t < sizeof(long_texts) / sizeof(long_texts[0]); t++) {
        char *text = runs(long_texts[t]);
        size_t want[64];
        size_t n = ref_starts(text, strlen(text), want, 64);
        open_text(text, 4, 40, 0);
        size_t rows = (size_t)pg.scr.rows - 1;
        size_t last = n > rows ? n - rows : 0;  // the top of the last screenful
        draw();
        size_t i = 0;
        for (;;) {
            CHECK_EQ(pg.top, want[i]);
            CHECK_EQ(pg.top_line, (long)i);
            size_t before = pg.top;
            key('j');
            if (pg.top == before)
                break;
            i++;
        }
        CHECK_EQ(i, last);
        draw();                                 // the frame shows the rest, to the last line
        CHECK_EQ(pg.shown, (int)(n - last));
        for (; i > 0; i--) {
            key('k');
            CHECK_EQ(pg.top, want[i - 1]);
            CHECK_EQ(pg.top_line, (long)(i - 1));
        }
        key('G');
        while (pager_busy(&pg))
            pager_step(&pg, step_clock());
        CHECK_EQ(pg.lines, (long)n);
        CHECK_EQ(pg.top, want[last]);
        CHECK_EQ(pg.top_line, (long)last);
        if (test_failures)
            fprintf(stderr, "  text %zu: %s\n", t, long_texts[t]);
        pager_free(&pg);
        free(text);
    }
}

// The count kept as text arrives in uneven pieces is the rule's, splits at the old end included.
TEST(growth_counts_split_lines_as_the_rule_says) {
    char *text = runs("A16383\nA20000B16385\n\nC32768D1\nE16384");
    size_t len = strlen(text);
    static const size_t pieces[] = {1, 16382, 2, 16383, 1, 9000, 16384, 3, 7, 32768, 1, 1};
    grow_open(4, 40, 0);
    key('G');
    draw();
    size_t at = 0;
    for (size_t k = 0; at < len; k++) {
        size_t m = k < sizeof(pieces) / sizeof(pieces[0]) ? pieces[k] : len - at;
        if (m > len - at)
            m = len - at;
        char piece[40000];
        memcpy(piece, text + at, m);
        piece[m] = '\0';
        grow_add(piece);
        at += m;
        size_t want[64];
        CHECK_EQ(pg.lines, (long)ref_starts(grow_buf, grow_len, want, 64));
    }
    grow_close();
    free(text);
}

// A search reports the line the walks and the count agree on: a match inside a split line, one
// across a split (it is found, on the line it starts on), and n on from a match that ends just
// before a split.
// A scan stepped to its end, then the frame drawn (the status row is read from the terminal).
static void settle(void) {
    while (pager_busy(&pg))
        pager_step(&pg, step_clock());
    draw();
}

TEST(a_search_counts_split_lines) {
    char *text = runs("x\nA32765");             // the line from 2 splits at 32768
    size_t len = strlen(text);
    text = realloc(text, len + 64);
    strcpy(text + len, "XYa50QZ\nend\n");     // X at 32767, Y at 32768: across the split
    open_text(text, 4, 40, 0);
    draw();
    keys("/XY\r");
    settle();
    CHECK(strstr(status(), "found on line 2") != NULL);
    CHECK_EQ(pg.top, 2u);
    CHECK_EQ(pg.top_line, 1);
    keys("/QZ\r");                              // past the split: line 3
    settle();
    CHECK(strstr(status(), "found on line 3") != NULL);
    CHECK_EQ(pg.hit, 32772u);                   // in the last screenful, which is shown
    CHECK_EQ(pg.hit_line, 2);
    key('g');
    keys("/Y\r");                               // Y starts the split line
    settle();
    CHECK(strstr(status(), "found on line 3") != NULL);
    keys("/X\r");
    settle();
    CHECK(strstr(status(), "found on line 2") != NULL);   // ends just before the split
    key('n');                                   // on from just past it, which is line 3
    settle();
    CHECK(strstr(status(), "found on line 2") != NULL);   // wrapped around to the same X
    CHECK(strstr(status(), "wrapped") != NULL);
    keys("/end\r");
    settle();
    CHECK(strstr(status(), "found on line 4") != NULL);
    key('G');
    settle();
    CHECK_EQ(pg.lines, 4);
    pager_free(&pg);
    free(text);
}

// A split inside a two-byte character: each side shows its byte as an invalid one ('?'), in its
// own row and column, and the row before the split reads nothing past it.
TEST(a_split_inside_a_character_shows_both_halves_as_invalid) {
    char *text = runs("x\nA32765");             // e-acute's two bytes at 32767 and 32768
    size_t len = strlen(text);
    text = realloc(text, len + 16);
    strcpy(text + len, "\xc3\xa9tail\n");
    open_text(text, 5, 40, 0);
    draw();
    CHECK_LINE(0, "x");
    CHECK_LINE(2, "?tail");
    for (int i = 0; i < 1638; i++)              // col_off 32760: the end of line 2
        key(KEY_RIGHT);
    draw();
    CHECK_LINE(1, "AAAAA?");
    CHECK_LINE(2, "");
    pager_free(&pg);
    free(text);
}

// A scan's progress is redrawn once a PAGER_PROGRESS_US, not at every step: a frame renders every
// text row, and on a text without '\n's each row is its own PAGER_LINE_MAX part to read again.
// The end of the scan is drawn at once.
TEST(scan_progress_is_redrawn_once_a_second) {
    char *text = runs("A1048576");                  // 1 MB, no '\n': 64 split lines
    open_text(text, 24, 80, 0);
    draw();
    key('G');                                       // the key's frame shows the count starting
    CHECK(!screen_drawn(&pg.scr));
    draw();
    uint64_t t = 5000000;
    unsigned steps = 0, frames = 0;
    size_t step_bytes = 0;
    while (pager_busy(&pg) && steps < 1000) {
        size_t before = source.bytes;
        t += PAGER_PROGRESS_US / 4;                 // four steps a second
        pager_step(&pg, t);
        steps++;
        if (pager_busy(&pg))
            step_bytes = source.bytes - before > step_bytes ? source.bytes - before : step_bytes;
        if (!screen_drawn(&pg.scr)) {
            frames++;
            draw();
        }
    }
    CHECK(!pager_busy(&pg));
    CHECK(steps >= 30);
    // A redraw at the first second, then every fourth step, and the end: not one a step.
    CHECK(frames >= steps / 4 - 1 && frames <= steps / 4 + 2);
    // A step without a frame reads its step's worth (and a window), not the screen's rows.
    CHECK(step_bytes <= PAGER_SCAN_STEP + PAGER_WINDOW);
    CHECK_EQ(pg.lines, 64);
    CHECK(strstr(status(), "lines 42-64/64 END") != NULL);
    pager_free(&pg);
    free(text);
}

// The row scratch is as big as the width in use needs, no more (#1332; rowscratch.h gives the
// tests one of exactly that size): rows of the text that takes the most bytes a column
// (four-byte characters with two four-byte marks each), every other one a match in reverse video
// (a switch of attributes beside each), fit at every width, on rows whose number takes three
// digits too.
TEST(worst_case_rows_fit_the_scratch_of_their_width) {
    static const int widths[] = {20, 21, 33, 80, 132, 399, 400};
    static char text[110 * (402 * 12 + 1) + 1];
    for (size_t w = 0; w < sizeof(widths) / sizeof(widths[0]); w++) {
        int cols = widths[w], rows = cols > 132 ? 24 : 110;
        size_t n = 0;
        for (int r = 0; r < rows; r++) {
            for (int c = 0; c < cols + 2; c++) {        // U+1D400 and U+1D401 in turn
                memcpy(text + n, c % 2 ? "\xf0\x9d\x90\x81\xf0\x9d\x85\xa7\xf0\x9d\x85\xa7"
                                       : "\xf0\x9d\x90\x80\xf0\x9d\x85\xa7\xf0\x9d\x85\xa7", 12);
                n += 12;
            }
            text[n++] = '\n';
        }
        text[n] = '\0';
        open_text(text, rows + 1, cols, 0);
        draw();
        keys("/\xf0\x9d\x90\x81\xf0\x9d\x85\xa7\xf0\x9d\x85\xa7\r");
        finish_scan();
        draw();
        CHECK(strstr(status(), "found on line 1") != NULL);
        // Every other unit (three cells each on the test terminal, which doesn't know that
        // U+1D167 is a mark).
        CHECK(!t_rev[0][0] && t_rev[0][3] && !t_rev[0][6] && t_rev[0][9]);
        key(KEY_RIGHT);                                 // scrolled sideways
        draw();
        pager_free(&pg);
    }
}

// --- a share a pass (pager_t.pass_read) ---------------------------------------------------------

// What a pass may read: a share for the keys and one for the frame, each past its limit by a row
// or a line at most; a scan's step is within the keys' share.
#define PASS_MAX (2 * (PAGER_PASS_READ + 2 * PAGER_WINDOW))
#define TALL 200

// The passes a caller makes after a key until nothing is left: a step, then the frame as far as
// it goes. Each reads at most PASS_MAX; the key's own reads (from `from` on) are the first's.
static int settle_passes(size_t from) {
    static char out[65536];
    int passes = 0;
    do {
        pager_step(&pg, step_clock());
        size_t n;
        while (!screen_drawn(&pg.scr) && (n = screen_draw(&pg.scr, out, sizeof(out))) > 0)
            t_feed(out, n);
        CHECK(source.bytes - from <= PASS_MAX);
        from = source.bytes;
    } while (++passes < 2000 &&
             (pager_keys_wait(&pg) || pager_busy(&pg) || !screen_drawn(&pg.scr)));
    CHECK(passes < 2000);
    return passes;
}

static int press(int k) {
    size_t from = source.bytes;
    CHECK_EQ(pager_key(&pg, k), PAGER_NONE);
    return settle_passes(from);
}

// A 4 MB run without '\n' on a terminal of 200 rows, from a file on the card: no key and no frame
// reads more than a pass's share at once.
TEST(a_tall_terminal_reads_a_share_a_pass) {
    char *text = malloc(RUN_LEN + 1);
    memset(text, 'A', RUN_LEN);
    text[RUN_LEN] = '\0';
    memcpy(text + 5 * LM + 10, "needle", 6);
    open_text(text, 6, 60, 0);
    pg.pass_read = PAGER_PASS_READ;
    t_reset(TALL, 60);
    source.bytes = 0;
    resize(TALL, 60);                       // the view at the start: the end isn't looked for
    CHECK_EQ(source.bytes, 0);
    CHECK(settle_passes(source.bytes) > 10);
    const size_t last = RUN_LEN / LM - (TALL - 1);

    CHECK(press(' ') > 10);
    CHECK_EQ(pg.top, last * LM);
    CHECK_EQ(pg.top_line, last);
    // A key that changes nothing reads nothing and starts no frame.
    size_t at_end = source.bytes;
    CHECK_EQ(pager_key(&pg, ' '), PAGER_NONE);
    CHECK(screen_drawn(&pg.scr) && !pager_keys_wait(&pg));
    CHECK_EQ(source.bytes, at_end);
    press('b');
    CHECK_EQ(pg.top, 0);
    press('j');
    CHECK_EQ(pg.top, LM);
    press('G');                             // counts the lines first
    CHECK_EQ(pg.top_line, last);
    CHECK_EQ(pg.lines, RUN_LEN / LM);

    press('g');
    press('/');
    keys("needle");
    press('\r');
    CHECK_EQ(pg.top_line, 5);
    CHECK(strstr(status(), "found on line 6") != NULL);
    size_t from = source.bytes;
    CHECK_EQ(pager_key(&pg, 'n'), PAGER_NONE);
    CHECK(source.bytes - from <= PASS_MAX);     // the match is on screen: no walk down the rows
    settle_passes(from);
    CHECK(strstr(status(), "wrapped") != NULL);
    // The view away from where the match was shown: still no walk down the rows.
    press('g');
    from = source.bytes;
    CHECK_EQ(pager_key(&pg, 'n'), PAGER_NONE);
    CHECK(source.bytes - from <= PASS_MAX);
    settle_passes(from);
    CHECK_EQ(pg.top_line, 5);

    // A resize during a scan: the keys still reach the scan, and the size is seen to after it.
    press('G');
    press('g');
    press('/');
    keys("zz");
    pager_key(&pg, '\r');
    CHECK(pager_busy(&pg));
    press('\x07');                          // stopped, then again from further down
    press('G');
    press('/');
    keys("zz");
    pager_key(&pg, '\r');
    CHECK(pager_busy(&pg));
    scratch_for(&pg.scr, 60);
    pager_resize(&pg, 100, 60);
    CHECK(pager_busy(&pg));
    CHECK(!pager_keys_wait(&pg));
    // The frame goes on meanwhile, to its status row: the size's goal doesn't restart it.
    t_reset(100, 60);
    static char out[65536];
    for (int i = 0; i < 100 && pager_busy(&pg); i++) {
        pager_step(&pg, step_clock());
        for (size_t n; !screen_drawn(&pg.scr) && (n = screen_draw(&pg.scr, out, sizeof(out))) > 0;)
            t_feed(out, n);
    }
    CHECK(pager_busy(&pg));
    CHECK(strstr(status(), "searching") != NULL);
    CHECK_EQ(pager_key(&pg, 0x03), PAGER_NONE);     // stops the scan, not the pager
    CHECK(!pager_busy(&pg));
    settle_passes(source.bytes);
    scratch_for(&pg.scr, 60);

    // A shorter terminal, to its end, then taller again: the view is pulled back.
    press('g');
    t_reset(100, 60);
    from = source.bytes;
    resize(100, 60);
    settle_passes(from);
    press('G');
    CHECK_EQ(pg.top_line, RUN_LEN / LM - 99);
    t_reset(TALL, 60);
    from = source.bytes;
    resize(TALL, 60);
    settle_passes(from);
    CHECK_EQ(pg.top_line, last);

    // While a move is under way only leaving counts.
    press('g');
    pager_key(&pg, ' ');
    CHECK(pager_moving(&pg) && pager_keys_wait(&pg));
    CHECK_EQ(pager_key(&pg, 'b'), PAGER_NONE);
    CHECK_EQ(pager_key(&pg, 'q'), PAGER_QUIT);
    CHECK_EQ(pager_key(&pg, 0x03), PAGER_QUIT);
    pager_free(&pg);
    free(text);
}

TEST_MAIN(
    RUN(worst_case_rows_fit_the_scratch_of_their_width);
    RUN(shows_text_and_status);
    RUN(no_newline_at_the_end_and_empty_text);
    RUN(pages_lines_and_ends);
    RUN(a_small_window_reads_the_text_in_pieces);
    RUN(the_window_is_loaded_only_at_its_edge);
    RUN(a_match_across_the_window_edge);
    RUN(a_taller_terminal_pulls_the_view_back_to_the_end);
    RUN(search_forward_wraps_and_fails);
    RUN(the_search_prompt_takes_only_whole_characters_at_its_cap);
    RUN(a_match_on_a_page_shorter_than_the_screen_is_shown);
    RUN(a_new_search_starts_on_the_top_line);
    RUN(n_goes_through_the_last_screenful_and_wraps);
    RUN(a_search_without_capitals_ignores_case);
    RUN(a_match_cut_by_an_edge_leaves_nothing_inverted);
    RUN(matches_in_wide_and_marked_text);
    RUN(long_lines_scroll_sideways);
    RUN(controls_and_wide_characters);
    RUN(quit_resize_and_log_messages);
    RUN(a_read_error_is_reported);
    RUN(frames_in_small_pieces_show_the_same);
    RUN(a_new_terminal_gets_a_whole_frame);
    RUN(a_big_terminal_is_used_whole);
    RUN(random_keys_keep_invariants);
    RUN(a_growing_source_gets_the_whole_window);
    RUN(growth_while_the_view_is_at_the_end);
    RUN(growth_while_scrolled_back_does_not_move_the_view);
    RUN(the_line_count_after_growth_is_a_fresh_count);
    RUN(the_status_row_while_growing);
    RUN(follow_stays_on_the_end_until_a_movement_key);
    RUN(random_keys_with_growth_keep_invariants);
    RUN(the_end_key_on_a_big_text_counts_in_steps);
    RUN(a_search_on_a_big_text_runs_in_steps);
    RUN(a_scan_stops_on_ctrl_c_and_q_quits);
    RUN(the_window_leaves_the_heap_reserve);
    RUN(long_names_and_messages_keep_whole_characters);
    RUN(a_long_run_without_newlines_reads_a_bounded_amount_a_key);
    RUN(a_tall_terminal_reads_a_share_a_pass);
    RUN(a_size_seen_during_a_stopped_scan_needs_no_step);
    RUN(split_lines_walk_and_count_as_the_rule_says);
    RUN(growth_counts_split_lines_as_the_rule_says);
    RUN(a_search_counts_split_lines);
    RUN(a_split_inside_a_character_shows_both_halves_as_invalid);
    RUN(scan_progress_is_redrawn_once_a_second);
)
