// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/edit/list.c, the list for full-screen programs (#966): the cursor and the
// scrolling at every size, an empty list, one row, rows changing underneath, the search, the
// program's keys, what is asked of the source. The screen output goes through the tiny terminal
// in termemu.h, so the tests check what a terminal would show.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "edit/list.h"
#include "rowscratch.h"
#include "shell/keys.h"
#include "termemu.h"
#include "test.h"

// --- helpers -------------------------------------------------------------------------------------

#define CTRL_C 0x03
#define CTRL_F 0x06
#define CTRL_G 0x07
#define CTRL_L 0x0c
#define CTRL_Q 0x11
#define CTRL_X 0x18

static list_t ls;

// A source of `n` made-up rows, "item 00001" on, that notes what it is asked. A test can give
// some rows other text (`special`) and attributes (`attrs`).
typedef struct {
    size_t n;
    const char *(*special)(size_t i);       // NULL, or a row's own text (NULL: the made-up one)
    unsigned (*attrs)(size_t i);
    long asked;                             // rows asked for, in all
    long counted;                           // times the count was asked
    size_t lowest, highest;                 // ... and the range of them
    size_t win_first, win_n;                // the last window told
    long windows;
    size_t cols;                            // the width the last row was asked for
    bool outside;                           // a row was asked for outside the window told
    bool no_nul;                            // rows fill the buffer and don't end their text
} src_t;

static src_t source;

static size_t src_count(void *ctx) {
    ((src_t *)ctx)->counted++;
    return ((src_t *)ctx)->n;
}

static void src_row(void *ctx, size_t i, char *out, size_t cap, size_t cols) {
    src_t *s = ctx;
    CHECK(i < s->n);
    s->asked++;
    s->cols = cols;
    if (i < s->lowest)
        s->lowest = i;
    if (i > s->highest)
        s->highest = i;
    if (i < s->win_first || i >= s->win_first + s->win_n)
        s->outside = true;
    if (s->no_nul) {
        memset(out, 'x', cap);
        return;
    }
    const char *t = s->special ? s->special(i) : NULL;
    if (t)
        snprintf(out, cap, "%s", t);
    else
        snprintf(out, cap, "item %05lu", (unsigned long)i + 1);
}

static unsigned src_attr(void *ctx, size_t i) {
    src_t *s = ctx;
    return s->attrs ? s->attrs(i) : 0;
}

static void src_window(void *ctx, size_t first, size_t n) {
    src_t *s = ctx;
    s->win_first = first;
    s->win_n = n;
    s->windows++;
}

static void forget_asks(void) {
    source.asked = 0;
    source.lowest = SIZE_MAX;
    source.highest = 0;
    source.windows = 0;
}

// A size, with a row scratch of exactly that width (rowscratch.h).
static void resize(int rows, int cols) {
    scratch_for(&ls.scr, cols);
    list_resize(&ls, rows, cols);
}

static void open_list(size_t n, int rows, int cols, const char *keys) {
    const char *(*special)(size_t) = source.special;
    unsigned (*attrs)(size_t) = source.attrs;
    source = (src_t){.n = n, .special = special, .attrs = attrs};
    forget_asks();
    list_source_t src = {.count = src_count, .row = src_row, .attr = src_attr,
                         .window = src_window, .ctx = &source};
    list_init(&ls, "test", src, keys);
    scratch_for(&ls.scr, 80);
    t_reset(rows, cols);
    resize(rows, cols);
}

static void plain(void) {
    source.special = NULL;
    source.attrs = NULL;
}

static void draw_in(size_t piece) {
    static char out[65536];
    while (!screen_drawn(&ls.scr)) {
        size_t n = screen_draw(&ls.scr, out, piece);
        CHECK(n > 0);
        t_feed(out, n);
    }
}

static void draw(void) {
    draw_in(65536);
}

static list_action_t key(int k) {
    return list_key(&ls, k);
}

static void keys(const char *s) {
    for (; *s; s++)
        list_key(&ls, (unsigned char)*s);
}

// Let a search run to its end, a step at a time as the host would.
static uint64_t clock_us;
static void finish(void) {
    while (list_busy(&ls))
        list_step(&ls, clock_us += 1000);
}

// The bottom row.
static const char *status(void) {
    return t_line(t_rows - 1);
}

// The screen row the cursor's bar is on: the one row of the list in reverse video, all of it.
// -1 if there is none, -2 if there is more than one or a bar is not the whole row.
static int bar(void) {
    int at = -1;
    for (int r = 0; r < t_rows - 1; r++) {
        size_t n = strlen(t_rev_line(r));
        if (!n)
            continue;
        if (n != (size_t)t_cols || at >= 0)
            return -2;
        at = r;
    }
    return at;
}

// The made-up text of row i (0-based).
static const char *item(size_t i) {
    static char buf[32];
    snprintf(buf, sizeof(buf), "item %05lu", (unsigned long)i + 1);
    return buf;
}

// What the screen must show for the list's state: each row's item, the bar on the cursor's row,
// nothing past the end, the position in the status row.
static void check_screen(void) {
    draw();
    size_t page = (size_t)t_rows - 1;
    CHECK(ls.cursor < (ls.count ? ls.count : 1));
    CHECK(!ls.count || (ls.cursor >= ls.top && ls.cursor < ls.top + page));
    CHECK(ls.top == 0 || ls.top + page <= ls.count);        // no blank rows while rows are above
    for (size_t r = 0; r < page; r++) {
        size_t i = ls.top + r;
        if (i < ls.count)
            CHECK(!strcmp(t_line((int)r), item(i)));
        else
            CHECK(!strcmp(t_line((int)r), ""));
    }
    CHECK_EQ(bar(), ls.count ? (int)(ls.cursor - ls.top) : -1);
    char pos[48];
    if (ls.count)
        snprintf(pos, sizeof(pos), " %lu/%lu", (unsigned long)ls.cursor + 1,
                 (unsigned long)ls.count);
    else
        snprintf(pos, sizeof(pos), " empty");
    const char *st = status();
    CHECK(strlen(st) >= strlen(pos) && !strcmp(st + strlen(st) - strlen(pos), pos));
    CHECK(!source.outside);
}

// --- tests ---------------------------------------------------------------------------------------

TEST(shows_rows_the_cursor_bar_and_the_status) {
    plain();
    open_list(100, 10, 40, "");
    draw();
    CHECK(!strcmp(t_line(0), "item 00001"));
    CHECK(!strcmp(t_line(8), "item 00009"));
    CHECK_EQ(bar(), 0);
    CHECK(!strncmp(status(), " test", 5));
    CHECK(strstr(status(), " 1/100") != NULL);
    CHECK_EQ(strlen(t_rev_line(9)), 40);            // the status row is in reverse video
    CHECK(!t_cursor_on);                            // the bar is the cursor
    CHECK_EQ(list_cursor(&ls), 0);
    check_screen();
}

TEST(the_cursor_moves_and_the_list_scrolls) {
    plain();
    open_list(100, 10, 40, "");
    for (int i = 0; i < 8; i++)
        key('j');
    check_screen();
    CHECK_EQ(ls.cursor, 8);
    CHECK_EQ(ls.top, 0);                            // still the first screenful
    key(KEY_DOWN);
    check_screen();
    CHECK_EQ(ls.top, 1);                            // scrolled by one row
    CHECK_EQ(bar(), 8);
    key('k');
    key(KEY_UP);
    check_screen();
    CHECK_EQ(ls.cursor, 7);
    CHECK_EQ(ls.top, 1);
    key('G');
    check_screen();
    CHECK_EQ(ls.cursor, 99);
    CHECK(!strcmp(t_line(8), "item 00100"));
    key('j');                                       // nothing past the last row
    CHECK_EQ(ls.cursor, 99);
    key('g');
    check_screen();
    CHECK_EQ(ls.cursor, 0);
    key('k');
    CHECK_EQ(ls.cursor, 0);
    key(' ');                                       // a page: the next 9 rows
    check_screen();
    CHECK_EQ(ls.top, 9);
    CHECK_EQ(ls.cursor, 9);
    key(KEY_PGDN);
    check_screen();
    CHECK_EQ(ls.top, 18);
    key('b');
    key(KEY_PGUP);
    check_screen();
    CHECK_EQ(ls.top, 0);
    CHECK_EQ(ls.cursor, 0);
    key(KEY_END);
    CHECK_EQ(ls.cursor, 99);
    key(KEY_HOME);
    CHECK_EQ(ls.cursor, 0);
    key(KEY_SHIFT_DOWN);                            // Shift is ignored, as in the pager
    CHECK_EQ(ls.cursor, 1);
    check_screen();
}

// Every terminal height against lists shorter than, equal to and longer than the screen.
TEST(scrolling_holds_at_every_size) {
    plain();
    unsigned seed = 12345;
    static const int moves[] = {'j', 'k', ' ', 'b', 'g', 'G', KEY_PGDN, KEY_PGUP, 'j', 'j', 'k'};
    for (int rows = SCREEN_ROWS_MIN; rows <= 30; rows++) {
        size_t page = (size_t)rows - 1;
        size_t counts[] = {0, 1, 2, page - 1, page, page + 1, 2 * page, 3 * page + 1};
        for (size_t c = 0; c < sizeof(counts) / sizeof(counts[0]); c++) {
            open_list(counts[c], rows, 30, "");
            check_screen();
            for (int m = 0; m < 60; m++) {
                seed = seed * 1103515245u + 12345u;
                key(moves[(seed >> 16) % (sizeof(moves) / sizeof(moves[0]))]);
                check_screen();
            }
        }
    }
}

TEST(an_empty_list) {
    plain();
    open_list(0, 10, 40, "d");
    list_set_empty(&ls, "no messages");
    draw();
    CHECK(!strcmp(t_line(0), "no messages"));
    CHECK(!strcmp(t_line(1), ""));
    CHECK_EQ(bar(), -1);
    CHECK(strstr(status(), " empty") != NULL);
    CHECK_EQ(list_cursor(&ls), LIST_NO_ROW);
    keys("jk gGb");
    CHECK_EQ(key('\r'), LIST_NONE);                 // nothing to open
    CHECK_EQ(key('d'), LIST_KEY);                   // the program's keys are still its own
    CHECK_EQ(list_cursor(&ls), LIST_NO_ROW);
    keys("/x\r");
    draw();
    CHECK(!strcmp(status(), "not found"));
    keys("3\r");
    draw();
    CHECK(!strcmp(status(), "no such row: the list is empty"));
    CHECK_EQ(source.asked, 0);                      // no row was ever asked for
    source.n = 3;                                   // and rows arrive
    list_changed(&ls, LIST_KEEP);
    list_message(&ls, "");
    check_screen();
    CHECK_EQ(list_cursor(&ls), 0);
}

TEST(a_list_of_one_row) {
    plain();
    open_list(1, 10, 40, "");
    check_screen();
    keys("jjkk G g b");
    check_screen();
    CHECK_EQ(ls.cursor, 0);
    CHECK_EQ(key('\r'), LIST_OPEN);
    keys("/00001\r");                               // the only row is the match, found by wrapping
    finish();
    draw();
    CHECK(!strcmp(status(), "search wrapped around"));
    CHECK_EQ(ls.cursor, 0);
}

TEST(rows_removed_under_the_cursor) {
    plain();
    open_list(50, 10, 40, "");
    list_goto(&ls, 40);
    check_screen();
    source.n = 10;                                  // the list shrinks to before the cursor
    list_changed(&ls, LIST_KEEP);
    check_screen();
    CHECK_EQ(ls.cursor, 9);
    source.n = 0;
    list_changed(&ls, LIST_KEEP);
    check_screen();
    CHECK_EQ(list_cursor(&ls), LIST_NO_ROW);
}

// The program says where the cursor's item is now: the cursor follows it, and stays on the same
// screen row where it can.
static size_t gone;                                 // rows removed from the front
static const char *shifted(size_t i) {
    return item(i + gone);
}

TEST(the_cursor_follows_its_item_when_the_program_says_where) {
    plain();
    gone = 0;
    source.special = shifted;
    open_list(100, 10, 40, "");
    list_goto(&ls, 30);
    for (int i = 0; i < 4; i++)
        key('k');
    draw();
    CHECK_EQ(ls.cursor, 26);
    int row = bar();
    CHECK(!strcmp(t_line(row), "item 00027"));
    gone = 5;                                       // five rows before it are removed
    source.n = 95;
    list_changed(&ls, 21);
    draw();
    CHECK_EQ(ls.cursor, 21);
    CHECK_EQ(bar(), row);                           // same item, same place on the screen
    CHECK(!strcmp(t_line(row), "item 00027"));
    CHECK(strstr(status(), " 22/95") != NULL);
    list_changed(&ls, 2);                           // near the top: fewer rows above than before
    draw();
    CHECK_EQ(ls.top, 0);
    CHECK_EQ(bar(), 2);
    list_changed(&ls, 5000);                        // a place past the end is clamped
    draw();
    CHECK_EQ(ls.cursor, 94);
    source.n = 200;                                 // rows added at the end: the cursor stays
    list_changed(&ls, LIST_KEEP);
    draw();
    CHECK_EQ(ls.cursor, 94);
    CHECK(strstr(status(), " 95/200") != NULL);
    plain();
}

static const char *needles(size_t i) {
    return i == 5 ? "a Needle in row six" : i == 60 ? "the needle again" : NULL;
}

TEST(search_goes_on_from_the_cursor_and_wraps_once) {
    plain();
    source.special = needles;
    open_list(100, 10, 40, "");
    list_goto(&ls, 10);
    key('/');
    draw();
    CHECK(!strcmp(status(), "Search:"));
    CHECK(t_cursor_on);
    keys("needle");
    draw();
    CHECK(!strcmp(status(), "Search: needle"));
    key('\r');
    finish();
    draw();
    CHECK_EQ(ls.cursor, 60);                        // no capital: case is ignored
    CHECK(!strcmp(status() + strlen(status()) - 7, " 61/100"));
    CHECK(!strcmp(t_line(bar()), "the needle again"));
    key('n');
    finish();
    draw();
    CHECK_EQ(ls.cursor, 5);
    CHECK(!strcmp(status(), "search wrapped around"));
    key('n');
    finish();
    draw();
    CHECK_EQ(ls.cursor, 60);
    CHECK(strstr(status(), "wrapped") == NULL);
    keys("/Needle\r");                              // a capital: the case counts
    finish();
    draw();
    CHECK_EQ(ls.cursor, 5);
    key('n');                                       // the only such row: found again, by wrapping
    finish();
    draw();
    CHECK_EQ(ls.cursor, 5);
    CHECK(!strcmp(status(), "search wrapped around"));
    keys("/haystack\r");
    finish();
    draw();
    CHECK(!strcmp(status(), "not found"));
    CHECK_EQ(ls.cursor, 5);                         // the cursor stays
    keys("/needle\r");
    finish();
    CHECK_EQ(ls.cursor, 60);
    keys("/\r");                                    // empty: the last search again
    finish();
    CHECK_EQ(ls.cursor, 5);
    key(CTRL_F);                                    // Ctrl-F opens it too, and closes it
    draw();
    CHECK(!strcmp(status(), "Search:"));
    key(CTRL_F);
    draw();
    CHECK(strstr(status(), " 6/100") != NULL);
    keys("/x");
    key(CTRL_C);                                    // cancelled: the last search is kept
    key('n');
    finish();
    CHECK_EQ(ls.cursor, 60);
    plain();
}

TEST(n_before_any_search_says_so) {
    plain();
    open_list(10, 10, 40, "");
    key('n');
    draw();
    CHECK(!strcmp(status(), "no search yet: / searches"));
    key('j');                                       // a message lasts until the next key
    draw();
    CHECK(strstr(status(), " 2/10") != NULL);
}

static const char *far_needle(size_t i) {
    return i == 15000 ? "far needle" : NULL;
}

// A search over a long list reads LIST_SCAN_ROWS rows a step, so the main loop keeps turning.
TEST(a_long_search_runs_in_steps_and_can_be_stopped) {
    plain();
    source.special = far_needle;
    open_list(20000, 10, 40, "");
    draw();
    forget_asks();
    keys("/far\r");
    CHECK(list_busy(&ls));
    CHECK_EQ(source.asked, LIST_SCAN_ROWS);         // the first step ran in the key
    draw();
    CHECK(!strncmp(status(), "searching: ", 11));
    CHECK(strstr(status(), "64 of 20000 rows") != NULL);
    CHECK_EQ(key('j'), LIST_NONE);                  // other keys wait
    CHECK_EQ(ls.cursor, 0);
    uint64_t now = 0;
    int steps = 0;
    forget_asks();
    while (list_busy(&ls)) {
        list_step(&ls, now += 1000);
        steps++;
        CHECK(source.asked <= (long)steps * LIST_SCAN_ROWS);
    }
    CHECK(steps > 200);
    CHECK_EQ(ls.cursor, 15000);
    draw();
    CHECK(!strcmp(t_line(bar()), "far needle"));

    key('g');                                       // again, stopped half way
    keys("/far\r");
    list_step(&ls, now += 1000);
    CHECK_EQ(key(CTRL_C), LIST_NONE);
    CHECK(!list_busy(&ls));
    draw();
    CHECK(!strcmp(status(), "stopped"));
    CHECK_EQ(ls.cursor, 0);
    keys("/far\r");                                 // q leaves from a search
    CHECK_EQ(key('q'), LIST_QUIT);
    CHECK(!list_busy(&ls));
    keys("/far\r");                                 // the list changing under it stops it
    list_changed(&ls, LIST_KEEP);
    CHECK(!list_busy(&ls));
    draw();
    CHECK(!strcmp(status(), "search stopped: the list changed"));
    keys("/far\r");                                 // Ctrl-L still redraws
    CHECK_EQ(key(CTRL_L), LIST_RESIZE);
    CHECK(list_busy(&ls));
    key(CTRL_G);
    CHECK(!list_busy(&ls));
    plain();
}

// The progress in the status row is redrawn once a second of the clock, not at every step.
TEST(a_search_redraws_its_progress_sparingly) {
    plain();
    open_list(20000, 10, 40, "");
    draw();
    keys("/nothing like it\r");
    draw();
    uint64_t now = 5000000;
    int frames = 0;
    for (int i = 0; i < 100 && list_busy(&ls); i++) {
        list_step(&ls, now += LIST_PROGRESS_US / 10);
        if (!screen_drawn(&ls.scr)) {
            frames++;
            draw();
        }
    }
    CHECK(list_busy(&ls));
    CHECK(frames >= 8 && frames <= 11);             // 100 steps over 10 seconds
    while (list_busy(&ls))
        list_step(&ls, now += 1000);
    draw();
    CHECK(!strcmp(status(), "not found"));
}

// The list holds no rows: a frame asks for the rows on screen and no others, and says which
// first.
TEST(only_the_rows_on_screen_are_asked_for) {
    plain();
    open_list(20000, 10, 40, "");
    draw();
    CHECK_EQ(source.asked, 9);
    CHECK_EQ(source.windows, 1);
    CHECK_EQ(source.win_first, 0);
    CHECK_EQ(source.win_n, 9);
    CHECK_EQ(source.cols, 40);
    forget_asks();
    list_goto(&ls, 12345);
    draw();
    CHECK_EQ(source.asked, 9);
    CHECK(source.lowest >= 12345 - 8 && source.highest == 12345);
    CHECK_EQ(source.win_first, 12345 - 8);
    forget_asks();
    key('G');
    draw();
    CHECK_EQ(source.highest, 19999);
    CHECK_EQ(source.lowest, 19991);
    CHECK(!source.outside);
    source.n = 4;                                   // fewer rows than the screen: the window is 4
    list_changed(&ls, LIST_KEEP);
    draw();
    CHECK_EQ(source.win_n, 4);
}

// Other words in the status row, and a search's progress, ask for no row of the list.
TEST(the_status_row_alone_asks_for_no_rows) {
    plain();
    open_list(20000, 10, 40, "");
    draw();
    forget_asks();
    list_set_status(&ls, "looking: 64/20000");
    CHECK(!screen_drawn(&ls.scr));
    draw();
    CHECK(strstr(status(), "looking: 64/20000") != NULL);
    CHECK_EQ(source.asked, 0);
    CHECK_EQ(source.windows, 0);
    check_screen();
    keys("/nothing like it\r");
    draw();
    CHECK(list_busy(&ls));
    list_step(&ls, 1000);
    list_step(&ls, 1000 + LIST_PROGRESS_US);        // the search reads its rows
    CHECK(!screen_drawn(&ls.scr));
    forget_asks();
    draw();                                         // ... and the frame none
    CHECK_EQ(source.asked, 0);
    CHECK_EQ(source.windows, 0);
    CHECK(strstr(status(), "searching: ") != NULL);
    finish();
}

// With a whole frame wanted as well, before or after the words, or under way, everything shows,
// however small the pieces it goes out in.
TEST(the_status_row_doesnt_hide_a_wanted_frame) {
    plain();
    for (int part = 0; part <= 700; part += part < 40 ? 1 : 13) {
        for (int how = 0; how < 3; how++) {
            static char out[1024];
            open_list(100, 10, 40, "");
            if (how != 2)
                draw();
            source.n = 90;
            if (how == 0)
                list_set_status(&ls, "one");
            if (how != 2)
                list_changed(&ls, 50);
            if (how == 1)
                list_set_status(&ls, "one");
            if (part >= 16 || part == 0)            // a frame part out, then other words
                t_feed(out, part ? screen_draw(&ls.scr, out, (size_t)part) : 0);
            list_set_status(&ls, how == 2 ? "one" : "two");
            draw_in(33);
            CHECK(strstr(status(), how == 2 ? "one" : "two") != NULL);
            CHECK(strstr(t_line(t_rows - 2), "item") != NULL);
            if (how == 2)
                list_changed(&ls, LIST_KEEP);       // (90 rows now)
            draw();
            check_screen();
        }
    }
}

// The words alone, sent in pieces and changed halfway: the last ones show, whole.
TEST(the_status_row_changed_while_it_goes_out) {
    plain();
    for (size_t part = 16; part < 120; part++) {
        char out[128];
        open_list(100, 10, 40, "");
        draw();
        list_set_status(&ls, "first words");
        t_feed(out, screen_draw(&ls.scr, out, part));
        list_set_status(&ls, "second words");
        draw_in(33);
        CHECK(strstr(status(), "second words") != NULL);
        check_screen();
    }
}

// Moving the cursor sends two rows (the old and the new bar) and the status; a page sends them
// all.
TEST(only_changed_rows_go_out) {
    plain();
    open_list(2000, 24, 80, "");
    draw();
    size_t before = t_bytes;
    key('j');
    draw();
    size_t one = t_bytes - before;
    CHECK(one > 0 && one < 400);
    before = t_bytes;
    key(' ');
    draw();
    size_t page = t_bytes - before;
    CHECK(page > 23 * 10 && page < 24 * 120);
    before = t_bytes;
    key(CTRL_L);                                    // everything again
    draw();
    CHECK(t_bytes - before >= page);
    check_screen();
}

TEST(enter_and_the_programs_keys_are_handed_over) {
    plain();
    open_list(100, 10, 40, "dt");
    keys("jjj");
    CHECK_EQ(key('\r'), LIST_OPEN);
    CHECK_EQ(list_cursor(&ls), 3);
    CHECK_EQ(key('d'), LIST_KEY);
    CHECK_EQ(list_last_key(&ls), 'd');
    CHECK(!list_for_tagged(&ls));
    CHECK_EQ(key('z'), LIST_NONE);                  // not the list's, not the program's
    CHECK_EQ(key('D'), LIST_NONE);
    CHECK_EQ(ls.cursor, 3);

    CHECK_EQ(key(';'), LIST_NONE);                  // ; then a key: for the tagged rows
    draw();
    CHECK(!strcmp(status(), "; then a key: for the tagged rows"));
    CHECK_EQ(key('t'), LIST_KEY);
    CHECK_EQ(list_last_key(&ls), 't');
    CHECK(list_for_tagged(&ls));
    CHECK_EQ(key('t'), LIST_KEY);                   // the next one is plain again
    CHECK(!list_for_tagged(&ls));
    key(';');
    CHECK_EQ(key('j'), LIST_NONE);                  // ; then another key: dropped, both
    CHECK_EQ(ls.cursor, 3);
    draw();
    CHECK(!strcmp(status(), "that key does nothing to tagged rows"));
    CHECK_EQ(key('j'), LIST_NONE);
    CHECK_EQ(ls.cursor, 4);

    CHECK_EQ(key('q'), LIST_QUIT);
    CHECK_EQ(key(CTRL_Q), LIST_QUIT);
    CHECK_EQ(key(CTRL_X), LIST_QUIT);
    CHECK_EQ(key(CTRL_L), LIST_RESIZE);

    open_list(100, 10, 40, NULL);                   // a list with no keys of the program's
    CHECK_EQ(key('d'), LIST_NONE);
    CHECK_EQ(key(';'), LIST_NONE);
    draw();
    CHECK(strstr(status(), " 1/100") != NULL);      // ; means nothing there
    CHECK_EQ(key('j'), LIST_NONE);
    CHECK_EQ(ls.cursor, 1);
}

// g and G are the list's go to the first and last row, unless the program claims them (reply to
// all, say): Home and End stay the list's whichever it does (Ctrl-Home and Ctrl-End too).
TEST(g_and_capital_g_go_to_the_ends_unless_the_program_claims_them) {
    plain();
    open_list(100, 10, 40, "dt");                   // not claimed: as ever
    keys("jjj");
    CHECK_EQ(key('G'), LIST_NONE);
    CHECK_EQ(ls.cursor, 99);
    CHECK_EQ(key('g'), LIST_NONE);
    CHECK_EQ(ls.cursor, 0);
    CHECK_EQ(key(';'), LIST_NONE);                  // ; g: the list's key is no key for the tagged
    CHECK_EQ(key('g'), LIST_NONE);
    CHECK_EQ(ls.cursor, 0);

    open_list(100, 10, 40, "dgGt");                 // both claimed
    keys("jjj");
    CHECK_EQ(key('g'), LIST_KEY);
    CHECK_EQ(list_last_key(&ls), 'g');
    CHECK(!list_for_tagged(&ls));
    CHECK_EQ(ls.cursor, 3);                         // the list did not move
    CHECK_EQ(key('G'), LIST_KEY);
    CHECK_EQ(list_last_key(&ls), 'G');
    CHECK_EQ(ls.cursor, 3);
    CHECK_EQ(key(KEY_END), LIST_NONE);              // Home and End still go to the ends
    CHECK_EQ(ls.cursor, 99);
    CHECK_EQ(key(KEY_HOME), LIST_NONE);
    CHECK_EQ(ls.cursor, 0);
    key(KEY_CTRL_END);
    CHECK_EQ(ls.cursor, 99);
    key(KEY_CTRL_HOME);
    CHECK_EQ(ls.cursor, 0);
    CHECK_EQ(key(';'), LIST_NONE);                  // ; g: asked for the tagged rows
    CHECK_EQ(key('g'), LIST_KEY);
    CHECK_EQ(list_last_key(&ls), 'g');
    CHECK(list_for_tagged(&ls));
    CHECK_EQ(key('G'), LIST_KEY);                   // and the flag is gone again
    CHECK(!list_for_tagged(&ls));

    open_list(100, 10, 40, "G");                    // one of the two: the other is the list's
    keys("jjj");
    CHECK_EQ(key('G'), LIST_KEY);
    CHECK_EQ(ls.cursor, 3);
    CHECK_EQ(key('g'), LIST_NONE);
    CHECK_EQ(ls.cursor, 0);
    open_list(100, 10, 40, "g");
    CHECK_EQ(key('G'), LIST_NONE);
    CHECK_EQ(ls.cursor, 99);
    CHECK_EQ(key('g'), LIST_KEY);
    CHECK_EQ(ls.cursor, 99);

    open_list(100, 10, 40, "g");                    // while a search is typed, g is text
    key('/');
    CHECK_EQ(key('g'), LIST_NONE);
    CHECK_EQ(key('\r'), LIST_NONE);
    finish();
    draw();
    CHECK(!strcmp(status(), "not found"));          // "g" is in no row
    CHECK_EQ(ls.cursor, 0);
}

TEST(a_number_then_enter_goes_to_that_row) {
    plain();
    open_list(100, 10, 40, "");
    key('4');
    draw();
    CHECK(!strcmp(status(), "Row: 4"));
    key('2');
    draw();
    CHECK(!strcmp(status(), "Row: 42"));
    key('\r');
    check_screen();
    CHECK_EQ(ls.cursor, 41);
    keys("100\r");
    CHECK_EQ(ls.cursor, 99);
    keys("1\r");
    CHECK_EQ(ls.cursor, 0);
    keys("101\r");
    draw();
    CHECK(!strcmp(status(), "no such row: there are 1 to 100"));
    CHECK_EQ(ls.cursor, 0);
    keys("0\r");
    draw();
    CHECK(!strcmp(status(), "no such row: there are 1 to 100"));
    keys("4x\r");
    draw();
    CHECK(!strcmp(status(), "no such row: there are 1 to 100"));
    keys("77");
    key(CTRL_C);                                    // cancelled
    draw();
    CHECK(strstr(status(), " 1/100") != NULL);
    keys("5");
    key(0x7f);                                      // the digit erased: Enter on nothing
    key('\r');
    draw();
    CHECK(!strcmp(status(), "no such row: there are 1 to 100"));
}

static unsigned some_attrs(size_t i) {
    return i == 1 ? LIST_BOLD : i == 2 ? LIST_DIM : i == 3 ? LIST_UNDERLINE
         : i == 4 ? LIST_BOLD | LIST_UNDERLINE : 0;
}

TEST(rows_are_drawn_with_their_attributes) {
    plain();
    source.attrs = some_attrs;
    open_list(10, 10, 40, "");
    draw();
    CHECK_EQ(t_attr[0][0], 0);
    CHECK_EQ(t_attr[1][0], T_BOLD);
    CHECK_EQ(t_attr[1][9], T_BOLD);                 // to the end of its text
    CHECK_EQ(t_attr[2][3], T_DIM);
    CHECK_EQ(t_attr[3][3], T_UNDERLINE);
    CHECK_EQ(t_attr[4][3], T_BOLD | T_UNDERLINE);
    CHECK_EQ(t_attr[5][3], 0);
    CHECK_EQ(bar(), 0);
    key('j');                                       // the bar on a bold row: both
    draw();
    CHECK_EQ(bar(), 1);
    CHECK_EQ(t_attr[1][0], T_BOLD);
    CHECK_EQ(t_attr[1][39], T_BOLD);                // the bar's padding too
    key('j');
    draw();
    CHECK_EQ(bar(), 2);
    CHECK_EQ(t_attr[1][0], T_BOLD);                 // and bold alone again
    CHECK_EQ(strlen(t_rev_line(1)), 0);
    CHECK_EQ(t_attr[t_rows - 1][0], 0);             // the status row has none of them
    plain();
}

// Text a terminal could act on, wide characters and marks: laid out as the editor and the pager
// lay text out.
static const char *odd_rows(size_t i) {
    switch (i) {
    case 0: return "caf\xc3\xa9 \xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e end";      // é, three wide
    case 1: return "bell\x07 esc\x1b[2J tab\tend";
    case 2: return "e\xcc\x81" "a\xcc\x80 marks";                  // e + acute, a + grave
    case 3:                                                         // 12 wide ones
        return "\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5"
               "\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5";
    case 4: return "bad \xff\xfe bytes";
    default: return NULL;
    }
}

TEST(rows_with_wide_marked_and_unsafe_text) {
    plain();
    source.special = odd_rows;
    open_list(6, 10, 40, "");
    draw();                                         // (the terminal checks nothing unsafe arrives)
    CHECK(!strcmp(t_line(0), "caf\xc3\xa9 \xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e end"));
    CHECK(!strcmp(t_line(1), "bell? esc?[2J tab?end"));
    CHECK(!strcmp(t_line(2), "e\xcc\x81" "a\xcc\x80 marks"));
    CHECK(!strcmp(t_line(4), "bad ?? bytes"));
    CHECK_EQ(bar(), 0);                             // the bar is 40 columns over wide characters
    t_reset(10, 21);                                // a width that cuts a wide character in two
    resize(10, 21);
    draw();
    // 10 of them
    CHECK(!strcmp(t_line(3), "\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5"
                             "\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5"));
    CHECK(!strcmp(t_line(1), "bell? esc?[2J tab?end"));
    keys("jjj");                                    // the bar over a row cut at a wide character
    draw();
    CHECK_EQ(bar(), 3);
    keys("/\xe6\x9c\xac\r");                        // a search for a wide character
    finish();
    CHECK_EQ(ls.cursor, 0);
    plain();
}

// Cells: a source lays out columns by the screen's measure, so they line up whatever the text.
static const char *names[] = {
    "Ana", "\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e\xe5\xad\xa6\xe6\xa0\xa1",
    "Jos\xc3\xa9 Mar\xc3\xad" "a", "tab\there", "e\xcc\x81" "e\xcc\x81" "e\xcc\x81",
};

TEST(cells_line_up_columns) {
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        char row[64];
        size_t n = list_cell(row, sizeof(row), 0, names[i], 7);
        n = list_cell(row, sizeof(row), n, "|", 1);
        n = list_cell(row, sizeof(row), n, "subject", 20);
        CHECK_EQ(strlen(row), n);
        size_t used;
        screen_put_text(NULL, 0, row, 100, &used);
        CHECK_EQ(used, 28);                         // 7 + 1 + 20 columns, every time
        // The bar after the name is in column 8.
        char head[64];
        size_t bar_at = (size_t)(strchr(row, '|') - row);
        memcpy(head, row, bar_at);
        head[bar_at] = '\0';
        screen_put_text(NULL, 0, head, 100, &used);
        CHECK_EQ(used, 7);
    }
    char row[64];
    list_cell(row, sizeof(row), 0, names[1], 7);    // five wide characters in 7 columns: three,
    CHECK(!strcmp(row, "\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e "));   // and a space, not half of one
    list_cell(row, sizeof(row), 0, names[3], 9);
    CHECK(!strcmp(row, "tab here "));               // a tab is one space
    list_cell(row, sizeof(row), 0, "a\x1b[2Jb", 6);
    CHECK(!strcmp(row, "a?[2Jb"));                  // what would show as ? is put as ?
    char tiny[8];                                   // the buffer is the limit, always a C string
    size_t n = list_cell(tiny, sizeof(tiny), 0, "abcdefghijklmnop", 12);
    CHECK_EQ(n, 7);
    CHECK(!strcmp(tiny, "abcdefg"));
    n = list_cell(tiny, sizeof(tiny), n, "more", 4);
    CHECK_EQ(n, 7);
    CHECK(!strcmp(tiny, "abcdefg"));
    CHECK_EQ(list_cell(tiny, 0, 0, "x", 1), 0);
}

static const char *runaway(size_t i) {
    (void)i;
    static char big[2 * LIST_TEXT_MAX];
    memset(big, 'x', sizeof(big) - 1);
    return big;
}

// A row longer than the list's buffer is cut to it, and a search still ends.
TEST(a_row_longer_than_the_buffer_is_cut) {
    plain();
    source.special = runaway;
    open_list(3, 10, 400, "");
    draw();
    CHECK_EQ(strlen(t_line(0)), 400);
    keys("/xxxxx\r");
    finish();
    CHECK_EQ(ls.cursor, 1);
    keys("/y\r");
    finish();
    draw();
    CHECK(!strcmp(status(), "not found"));
    plain();
}

TEST(the_status_row_has_the_programs_words_and_the_log_count) {
    plain();
    open_list(480, 10, 60, "");
    list_set_title(&ls, "another title");
    CHECK(!strcmp(ls.title, "another title"));
    draw();
    CHECK(strstr(t_line(9), "another title") != NULL);
    list_set_title(&ls, "test");
    list_set_status(&ls, "3 new");
    list_goto(&ls, 11);
    draw();
    char want[80];
    snprintf(want, sizeof(want), "%-45s%s", " test", "3 new | 12/480");    // 60 columns in all
    CHECK(!strcmp(status(), want));
    list_set_log_waiting(&ls, 2);
    draw();
    CHECK(strstr(status(), "2 log messages held (dmesg) | 3 new | 12/480") != NULL);
    list_set_log_waiting(&ls, 1);
    draw();
    CHECK(strstr(status(), " 1 log message held (dmesg) | 3 new | 12/480") != NULL);
    list_set_log_waiting(&ls, 0);
    list_set_status(&ls, "");
    draw();
    CHECK(!strcmp(status() + strlen(status()) - 7, " 12/480"));
    CHECK(strstr(status(), "|") == NULL);
    t_reset(10, 20);                                // narrow: the position is kept whole
    resize(10, 20);
    list_set_status(&ls, "synchronizing the folder now");
    list_set_log_waiting(&ls, 3);
    draw();
    CHECK(!strcmp(status(), "3 log messag 12/480"));    // the words are cut, with a space after
    CHECK_EQ(strlen(t_rev_line(9)), 20);
    list_set_status(&ls, "a\x1b[2Jb");              // the program's words are laid out as text
    list_set_log_waiting(&ls, 0);
    t_reset(10, 60);
    resize(10, 60);
    draw();
    CHECK(strstr(status(), "a?[2Jb | 12/480") != NULL);
}

// "Tag this row, then on to the next": what a row shows changes, then the cursor moves. The bar
// moves down the screen; list_changed() with the next index would scroll the list under a bar
// that stays (its `cursor` is where the item went, not a move).
TEST(a_redraw_then_goto_moves_the_bar) {
    plain();
    open_list(100, 11, 40, "t");
    keys("jjj");
    draw();
    CHECK_EQ(bar(), 3);
    long counted = source.counted;
    for (int i = 0; i < 4; i++) {
        size_t at = list_cursor(&ls);
        forget_asks();
        list_redraw(&ls);
        draw();
        CHECK_EQ(source.asked, 10);                 // every row on screen is asked for again
        list_goto(&ls, at + 1);
        draw();
    }
    CHECK_EQ(source.counted, counted);              // ... but not how many there are
    CHECK_EQ(ls.cursor, 7);
    CHECK_EQ(ls.top, 0);
    CHECK_EQ(bar(), 7);
    list_goto(&ls, 5000);                           // clamped at once, not at the next frame
    CHECK_EQ(list_cursor(&ls), 99);
    draw();
    CHECK_EQ(bar(), 9);
    key('g');                                       // a search goes on through a redraw
    keys("/nothing like it\r");
    CHECK(list_busy(&ls));
    list_redraw(&ls);
    CHECK(list_busy(&ls));
    finish();
    draw();
    CHECK(!strcmp(status(), "not found"));
}

// A program may set its words at every step: the same ones again start no frame, so the source
// is not asked for the screen's rows again.
TEST(setting_the_same_words_again_draws_nothing) {
    plain();
    open_list(50, 10, 40, "");
    list_set_status(&ls, "syncing");
    list_set_empty(&ls, "no rows");
    draw();
    forget_asks();
    static char again[] = "no rows";                // another string with the same words
    list_set_status(&ls, "syncing");
    list_set_empty(&ls, "no rows");
    list_set_empty(&ls, again);
    list_set_log_waiting(&ls, 0);
    list_message(&ls, "");
    CHECK(screen_drawn(&ls.scr));
    list_message(&ls, "3 new");
    CHECK(!screen_drawn(&ls.scr));
    draw();
    forget_asks();
    list_message(&ls, "3 new");
    CHECK(screen_drawn(&ls.scr));
    CHECK_EQ(source.asked, 0);
    list_set_status(&ls, "done");                   // other words do
    CHECK(!screen_drawn(&ls.scr));
    draw();
    list_set_empty(&ls, NULL);
    CHECK(!screen_drawn(&ls.scr));
    draw();
    list_set_empty(&ls, NULL);
    CHECK(screen_drawn(&ls.scr));
}

// A search tells the source which rows each step reads, as a frame does, and a step ends at
// the list's last row so that they are one run.
TEST(a_search_tells_the_source_its_rows_first) {
    plain();
    source.special = far_needle;                    // row 15000 of 20000
    open_list(20000, 10, 40, "");
    key('G');
    draw();
    forget_asks();
    keys("/far\r");                                 // from the last row: on from the first
    CHECK_EQ(source.windows, 1);
    CHECK_EQ(source.win_first, 0);
    CHECK_EQ(source.win_n, LIST_SCAN_ROWS);
    CHECK_EQ(source.asked, LIST_SCAN_ROWS);
    list_step(&ls, clock_us += 1000);
    CHECK_EQ(source.windows, 2);
    CHECK_EQ(source.win_first, LIST_SCAN_ROWS);
    finish();
    CHECK_EQ(ls.cursor, 15000);
    CHECK(!source.outside);
    list_goto(&ls, 19990);
    draw();
    forget_asks();
    keys("/far\r");                                 // nine rows to the end: a short step
    CHECK_EQ(source.win_first, 19991);
    CHECK_EQ(source.win_n, 9);
    CHECK_EQ(source.asked, 9);
    CHECK(list_busy(&ls));
    list_step(&ls, clock_us += 1000);
    CHECK_EQ(source.win_first, 0);
    CHECK_EQ(source.win_n, LIST_SCAN_ROWS);
    finish();
    CHECK(!source.outside);
    CHECK_EQ(ls.cursor, 15000);
    draw();
    CHECK(!strcmp(status(), "search wrapped around"));
    CHECK(!source.outside);
    plain();
}

// The channel takes part of a frame, and the host's next pass steps the search: the step
// waits, so the rest of the frame's rows are still inside the window the source was told.
TEST(a_search_step_waits_for_a_frame_part_out) {
    plain();
    source.special = far_needle;
    open_list(20000, 10, 40, "");
    key('g');
    keys("/far\r");                                 // the search is on, its first step done
    static char out[256];
    size_t n = screen_draw(&ls.scr, out, 60);       // part of the frame
    t_feed(out, n);
    CHECK(!screen_drawn(&ls.scr));
    size_t win = source.win_first;
    long asked = source.asked;
    list_step(&ls, clock_us += 1000);
    CHECK(list_busy(&ls));
    CHECK_EQ(source.win_first, win);
    CHECK_EQ(source.asked, asked);
    while (!screen_drawn(&ls.scr)) {
        n = screen_draw(&ls.scr, out, 60);
        CHECK(n > 0);
        t_feed(out, n);
    }
    CHECK(!source.outside);
    CHECK(!strcmp(t_line(8), item(8)));             // the frame's last rows are the list's
    asked = source.asked;
    list_step(&ls, clock_us += 1000);               // the frame is out: the search goes on
    CHECK_EQ(source.asked, asked + LIST_SCAN_ROWS);
    finish();
    CHECK_EQ(ls.cursor, 15000);
    CHECK(!source.outside);
    plain();
}

// A source that fills the buffer and leaves its text without an end: the list ends it.
TEST(a_row_without_its_end_is_ended) {
    plain();
    open_list(3, 10, 40, "");
    source.no_nul = true;
    draw();
    CHECK_EQ(strlen(t_line(0)), 40);
    keys("/y\r");
    finish();
    draw();
    CHECK(!strcmp(status(), "not found"));
    keys("/xxx\r");
    finish();
    CHECK_EQ(ls.cursor, 1);
    source.no_nul = false;
}

static const char *zed(size_t i) {
    return i == 3 ? "A to Z, PIZZA" : NULL;
}

TEST(case_is_ignored_from_a_to_z) {
    plain();
    source.special = zed;
    open_list(10, 10, 40, "");
    keys("/a to z, pizza\r");
    finish();
    CHECK_EQ(ls.cursor, 3);
    key('g');
    keys("/Pizza\r");                               // a capital: "PIZZA" is not "Pizza"
    finish();
    CHECK_EQ(ls.cursor, 0);
    draw();
    CHECK(!strcmp(status(), "not found"));
    plain();
}

// The title and the program's words are cut where a character ends, and words cut on a narrow
// screen where a wide character doesn't fit leave the row its full width.
#define WIDE "\xe6\x97\xa5"
TEST(the_status_rows_texts_are_cut_on_a_character) {
    plain();
    open_list(480, 10, 120, "");
    list_source_t src = ls.src;
    list_init(&ls, WIDE WIDE WIDE WIDE WIDE WIDE WIDE WIDE WIDE WIDE WIDE WIDE WIDE WIDE WIDE WIDE,
              src, "");                             // 48 bytes: one more than fits
    scratch_for(&ls.scr, 80);
    resize(10, 120);
    // 48 bytes: one more than fits, and the cut would land inside the last character
    list_set_status(&ls, "\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9"
                         "\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9"
                         "\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9");
    draw();
    CHECK(strchr(status(), '?') == NULL);
    CHECK(strstr(status(), WIDE WIDE WIDE WIDE WIDE WIDE WIDE WIDE WIDE WIDE WIDE WIDE WIDE WIDE
                           WIDE " ") != NULL);      // 15 of the 16
    CHECK(strstr(status(), "\xc3\xa9 | 1/480") != NULL);
    t_reset(10, 20);
    resize(10, 20);
    list_goto(&ls, 11);
    list_set_status(&ls, "a" WIDE WIDE WIDE WIDE WIDE WIDE WIDE WIDE);
    draw();
    // 13 columns before " 12/480": one is the space, "a" and five wide ones take 11, and the
    // sixth doesn't fit the last one.
    CHECK(!strcmp(status(), "a" WIDE WIDE WIDE WIDE WIDE "  12/480"));
    CHECK(t_rev[9][19]);                            // the row is whole to its last column
}

TEST(a_message_lasts_until_the_next_key) {
    plain();
    open_list(10, 10, 40, "");
    draw();
    list_message(&ls, "3 messages deleted");
    draw();
    CHECK(!strcmp(status(), "3 messages deleted"));
    CHECK_EQ(strlen(t_rev_line(9)), 0);             // a message is not in reverse video
    key('j');
    draw();
    CHECK(strstr(status(), " 2/10") != NULL);
}

TEST(frames_in_small_pieces_show_the_same) {
    plain();
    source.special = odd_rows;
    source.attrs = some_attrs;
    open_list(40, 12, 50, "");
    keys("jjjj jk");
    draw_in(17);
    static char want[12][T_COLS * CELL + 1];
    for (int r = 0; r < 12; r++)
        snprintf(want[r], sizeof(want[r]), "%s", t_line(r));
    int at = bar();
    t_reset(12, 50);
    screen_invalidate(&ls.scr);
    draw();
    for (int r = 0; r < 12; r++)
        CHECK(!strcmp(want[r], t_line(r)));
    CHECK_EQ(bar(), at);
    plain();
}

TEST(a_new_size_keeps_the_cursor_on_screen) {
    plain();
    open_list(100, 30, 80, "");
    list_goto(&ls, 25);
    check_screen();
    t_reset(8, 30);                                 // a much shorter window
    resize(8, 30);
    check_screen();
    CHECK_EQ(ls.cursor, 25);
    t_reset(40, 100);
    resize(40, 100);
    check_screen();
    key('G');
    check_screen();
    t_reset(60, 100);                               // taller at the end: no blank rows below
    resize(60, 100);
    check_screen();
    CHECK_EQ(ls.top, 100 - 59);
}

TEST(random_keys_keep_invariants) {
    plain();
    static const int ks[] = {'j', 'k', ' ', 'b', 'g', 'G', '/', 'n', '\r', ';', 'd', '1', '9', 'q',
                             CTRL_C, CTRL_L, CTRL_F, 0x7f, 'i', 't', 'e', 'm', '0', KEY_PGDN,
                             KEY_PGUP, KEY_HOME, KEY_END, KEY_UP, KEY_DOWN, KEY_RESIZED, 0x1b};
    unsigned seed = 777;
    uint64_t now = 0;
    for (int round = 0; round < 6; round++) {
        size_t n = round == 0 ? 0 : round == 1 ? 1 : (size_t)round * 300;
        open_list(n, 6 + round * 4, 20 + round * 15, "dt");
        for (int i = 0; i < 3000; i++) {
            seed = seed * 1103515245u + 12345u;
            size_t nk = sizeof(ks) / sizeof(ks[0]);
            unsigned pick = (unsigned)((seed >> 16) % (nk + 4));
            if (pick == nk) {
                source.n = (seed >> 8) % (n + 5);
                list_changed(&ls, (seed & 1) ? LIST_KEEP : (seed >> 4) % (source.n + 3));
            } else if (pick == nk + 1) {
                list_step(&ls, now += 300000);
            } else if (pick == nk + 2) {            // rows in or out at a place, told so
                size_t at = (seed >> 4) % (source.n + 1), r = (seed >> 9) % 3, a = (seed >> 11) % 3;
                if (r > source.n - at)
                    r = source.n - at;
                source.n = source.n - r + a;
                list_splice_t ch = {at, r, a};
                list_spliced(&ls, &ch, 1);
                CHECK(!ls.scan.on || (ls.scan.i < ls.count && ls.scan.left <= ls.count));
            } else if (pick == nk + 3) {            // a question of the program's
                if (seed & 0x100)
                    list_ask(&ls, 1, "Q: ", "x", 8);
                else
                    list_choose(&ls, 2, "y/n?", "yn");
            } else {
                list_key(&ls, ks[pick]);
            }
            CHECK(ls.cursor < (ls.count ? ls.count : 1));
            CHECK_EQ(ls.count, source.n);
            if (i % 7 == 0) {
                draw();
                CHECK(!source.outside);
                if (!list_busy(&ls) && !ls.finding && !ls.jumping && !ls.asking && ls.count)
                    CHECK(ls.cursor >= ls.top && ls.cursor < ls.top + (size_t)t_rows - 1);
            }
        }
    }
}

static const char *worst_rows(size_t i) {
    static char text[LIST_TEXT_MAX];
    size_t n = 0;
    (void)i;
    while (n + 12 < sizeof(text)) {
        memcpy(text + n, "\xf0\x9d\x90\x80\xf0\x9d\x85\xa7\xf0\x9d\x85\xa7", 12);
        n += 12;
    }
    text[n] = '\0';
    return text;
}
static unsigned every_attr(size_t i) {
    (void)i;
    return LIST_BOLD | LIST_DIM | LIST_UNDERLINE;
}

// The row scratch is as big as the width in use needs, no more (#1332; rowscratch.h gives the
// tests one of exactly that size): rows of the text that takes the most bytes a column
// (four-byte characters with two four-byte marks each), with every attribute and the bar, and a
// title, status and message of the same, fit at every width, on rows whose number takes three
// digits too.
TEST(worst_case_rows_fit_the_scratch_of_their_width) {
    static const int widths[] = {20, 21, 33, 80, 132, 399, 400};
    for (size_t w = 0; w < sizeof(widths) / sizeof(widths[0]); w++) {
        source.special = worst_rows;
        source.attrs = every_attr;
        open_list(500, 120, widths[w], "");
        list_source_t src = ls.src;
        list_init(&ls, worst_rows(0), src, "");
        scratch_for(&ls.scr, 80);
        resize(120, widths[w]);
        list_set_status(&ls, worst_rows(0));
        draw();
        keys("G");                                  // the bar on a row with three digits
        draw();
        list_message(&ls, worst_rows(0));
        draw();
    }
    plain();
    source.attrs = NULL;
}

// --- the program's questions, its key codes, rows spliced (#1364) ----------------------------------

TEST(the_programs_text_question_is_answered) {
    plain();
    open_list(100, 10, 40, "m");
    list_goto(&ls, 4);
    CHECK(!list_asking(&ls));
    CHECK(list_ask(&ls, 7, "Save to folder: ", "Arch", 20));
    CHECK(list_asking(&ls));
    draw();
    CHECK(!strcmp(status(), "Save to folder: Arch"));
    CHECK(t_cursor_on);
    keys("ive jkq/");                               // the list's keys are text now
    CHECK_EQ(ls.cursor, 4);
    CHECK(!list_busy(&ls));
    draw();
    CHECK(!strcmp(status(), "Save to folder: Archive jkq/"));
    CHECK_EQ(key(0x7f), LIST_NONE);
    CHECK_EQ(key('\r'), LIST_ANSWER);
    const list_answer_t *a = list_answer(&ls);
    CHECK_EQ(a->id, 7);
    CHECK(!a->cancelled);
    CHECK(a->text && !strcmp(a->text, "Archive jkq"));
    CHECK_EQ(a->choice, 0);
    CHECK(!list_asking(&ls));
    draw();
    CHECK(strstr(status(), " 5/100") != NULL);      // the status row is back
    CHECK(!t_cursor_on);
    CHECK_EQ(key('j'), LIST_NONE);                  // and the keys are the list's again
    CHECK_EQ(ls.cursor, 5);

    CHECK(list_ask(&ls, 8, "Limit: ", NULL, 64));   // an empty answer is an answer
    CHECK_EQ(key('\r'), LIST_ANSWER);
    CHECK(!list_answer(&ls)->cancelled && !strcmp(list_answer(&ls)->text, ""));
    for (int k = 0; k < 3; k++) {                   // the three cancel keys
        static const int cancel[] = {CTRL_C, CTRL_G, CTRL_Q};
        CHECK(list_ask(&ls, 9, "Limit: ", "x", 64));
        CHECK_EQ(key(cancel[k]), LIST_ANSWER);
        CHECK_EQ(list_answer(&ls)->id, 9);
        CHECK(list_answer(&ls)->cancelled);
        CHECK(list_answer(&ls)->text == NULL);
    }
    list_message(&ls, "cancelled");                 // the program's own words after it
    draw();
    CHECK(!strcmp(status(), "cancelled"));
}

TEST(the_programs_choice_is_answered) {
    plain();
    open_list(100, 10, 60, "d");
    CHECK(list_choose(&ls, 3, "purge 3 deleted messages? (y/n)", "yn"));
    draw();
    CHECK(!strcmp(status(), "purge 3 deleted messages? (y/n)"));
    CHECK_EQ(key('j'), LIST_NONE);                  // not an answer: ignored
    CHECK_EQ(key('d'), LIST_NONE);
    CHECK_EQ(ls.cursor, 0);
    CHECK_EQ(key('Y'), LIST_ANSWER);                // either case
    CHECK_EQ(list_answer(&ls)->id, 3);
    CHECK_EQ(list_answer(&ls)->choice, 'y');
    CHECK(list_answer(&ls)->text == NULL);
    draw();
    CHECK(strstr(status(), " 1/100") != NULL);      // the question left with the answer
    CHECK(list_choose(&ls, 4, "really? (y/n)", "yn"));
    CHECK_EQ(key(CTRL_C), LIST_ANSWER);
    CHECK(list_answer(&ls)->cancelled);
    CHECK_EQ(list_answer(&ls)->choice, 0);
}

TEST(a_question_waits_for_the_users_own_prompt) {
    plain();
    source.special = far_needle;
    open_list(20000, 10, 40, "d");
    keys("/far\r");                                 // a search running
    CHECK(list_busy(&ls));
    CHECK(!list_ask(&ls, 1, "Q: ", NULL, 10));
    CHECK(!list_choose(&ls, 1, "q?", "yn"));
    CHECK(!list_asking(&ls));
    key(CTRL_C);
    key('/');                                       // the search prompt open
    CHECK(!list_ask(&ls, 1, "Q: ", NULL, 10));
    key(CTRL_C);
    key('5');                                       // the row-number prompt open
    CHECK(!list_choose(&ls, 1, "q?", "yn"));
    key(CTRL_C);
    CHECK(list_choose(&ls, 1, "first? (y/n)", "yn"));
    CHECK(!list_ask(&ls, 2, "second: ", NULL, 10)); // one at a time
    CHECK_EQ(key('n'), LIST_ANSWER);
    CHECK_EQ(list_answer(&ls)->id, 1);
    key(';');                                       // a `;` waiting is dropped by a question
    CHECK(list_ask(&ls, 2, "second: ", NULL, 10));
    CHECK_EQ(key('\r'), LIST_ANSWER);
    CHECK_EQ(key('d'), LIST_KEY);
    CHECK(!list_for_tagged(&ls));
    plain();
}

TEST(rows_change_while_a_question_is_open) {
    plain();
    gone = 0;
    source.special = shifted;
    open_list(100, 10, 40, "");
    list_goto(&ls, 20);
    CHECK(list_ask(&ls, 1, "Folder: ", NULL, 30));
    keys("ab");
    gone = 3;                                       // three rows before it went
    source.n = 97;
    list_splice_t ch = {.at = 0, .removed = 3};
    list_spliced(&ls, &ch, 1);
    CHECK(list_asking(&ls));
    draw();
    CHECK(!strcmp(status(), "Folder: ab"));
    CHECK_EQ(ls.cursor, 17);
    CHECK(!strcmp(t_line(bar()), "item 00021"));
    CHECK_EQ(key('\r'), LIST_ANSWER);
    CHECK(!strcmp(list_answer(&ls)->text, "ab"));
    plain();
}

// A sync's message while a choice is open waits under it; a question asked again starts from
// the last answer.
TEST(a_message_waits_under_the_programs_choice) {
    plain();
    open_list(100, 10, 60, "");
    CHECK(list_choose(&ls, 1, "purge 3 messages? (y/n)", "yn"));
    list_message(&ls, "synced: 5 new");
    draw();
    CHECK(!strcmp(status(), "purge 3 messages? (y/n)"));
    list_message(&ls, "");
    draw();
    CHECK(!strcmp(status(), "purge 3 messages? (y/n)"));
    list_message(&ls, "synced: 6 new");
    CHECK_EQ(key('n'), LIST_ANSWER);
    draw();
    CHECK(!strcmp(status(), "synced: 6 new"));      // shown once the question is answered
    CHECK(list_ask(&ls, 2, "Limit: ", "~f", 30));
    list_message(&ls, "synced: 7 new");
    keys("oo");
    CHECK_EQ(key('\r'), LIST_ANSWER);
    draw();
    CHECK(!strcmp(status(), "synced: 7 new"));
    CHECK(list_ask(&ls, 2, "Limit: ", list_answer(&ls)->text, 30));    // asked again from it
    draw();
    CHECK(!strcmp(status(), "Limit: ~foo"));
    CHECK_EQ(key('\r'), LIST_ANSWER);
    CHECK(!strcmp(list_answer(&ls)->text, "~foo"));
}

TEST(the_programs_key_codes_are_handed_over) {
    plain();
    static const int codes[] = {'\t', KEY_LEFT, KEY_RIGHT, KEY_DELETE, CTRL_C, 0x7f, KEY_UP,
                                '\r', CTRL_L, 'j', 0};
    open_list(100, 10, 40, "d");
    list_bind(&ls, codes);
    list_goto(&ls, 3);
    static const int given[] = {'\t', KEY_LEFT, KEY_RIGHT, KEY_DELETE, CTRL_C, 0x7f};
    for (size_t k = 0; k < sizeof(given) / sizeof(given[0]); k++) {
        CHECK_EQ(key(given[k]), LIST_KEY);
        CHECK_EQ(list_last_key(&ls), given[k]);
        CHECK(!list_for_tagged(&ls));
    }
    CHECK_EQ(key(KEY_SHIFT_LEFT), LIST_KEY);        // Shift comes as the key without it
    CHECK_EQ(list_last_key(&ls), KEY_LEFT);
    CHECK_EQ(key(KEY_UP), LIST_NONE);               // the list's own stay the list's
    CHECK_EQ(ls.cursor, 2);
    CHECK_EQ(key('j'), LIST_NONE);
    CHECK_EQ(ls.cursor, 3);
    CHECK_EQ(key('\r'), LIST_OPEN);
    CHECK_EQ(key(CTRL_L), LIST_RESIZE);
    CHECK_EQ(key(';'), LIST_NONE);                  // `;` then a code: for the tagged rows
    CHECK_EQ(key(KEY_DELETE), LIST_KEY);
    CHECK(list_for_tagged(&ls));
    CHECK_EQ(key('d'), LIST_KEY);                   // the printable ones still come
    CHECK_EQ(key(KEY_PGUP), LIST_NONE);             // a code not bound: the list's or dropped
    CHECK_EQ(key(KEY_INSERT), LIST_NONE);

    source.special = far_needle;                    // while a search runs: Ctrl-C stops it
    open_list(20000, 10, 40, "");
    list_bind(&ls, codes);
    keys("/far\r");
    CHECK_EQ(key('\t'), LIST_NONE);
    CHECK_EQ(key(CTRL_C), LIST_NONE);
    CHECK(!list_busy(&ls));
    CHECK_EQ(key(CTRL_C), LIST_KEY);                // and after it, it is the program's
    CHECK_EQ(key(';'), LIST_NONE);                  // codes alone are enough for `;`
    CHECK_EQ(key('\t'), LIST_KEY);
    CHECK(list_for_tagged(&ls));
    list_bind(&ls, NULL);                           // dropped
    CHECK_EQ(key('\t'), LIST_NONE);
    CHECK_EQ(key(';'), LIST_NONE);
    draw();
    CHECK(strstr(status(), " 1/20000") != NULL);
    plain();
}

// --- splices ---

// A source of rows with ids of their own that notes which ids a search looked at.
#define IDS_MAX 6000
static int ids[IDS_MAX];
static int looked[2 * IDS_MAX + 100];
static size_t nids;
static int next_id;
static int needle_id = -1;
static long id_asks;

static size_t ids_count(void *ctx) {
    (void)ctx;
    return nids;
}

static void ids_row(void *ctx, size_t i, char *out, size_t cap, size_t cols) {
    (void)ctx; (void)cols;
    CHECK(i < nids);
    if (i >= nids)
        return;
    if (i < source.win_first || i >= source.win_first + source.win_n)
        source.outside = true;
    looked[ids[i]]++;
    id_asks++;
    snprintf(out, cap, ids[i] == needle_id ? "row %d needle" : "row %d", ids[i]);
}

static void open_ids(size_t n, int rows) {
    nids = n;
    next_id = 0;
    for (size_t i = 0; i < n; i++)
        ids[i] = next_id++;
    memset(looked, 0, sizeof(looked));
    needle_id = -1;
    source = (src_t){0};
    list_source_t src = {.count = ids_count, .row = ids_row, .window = src_window, .ctx = &source};
    list_init(&ls, "ids", src, "");
    scratch_for(&ls.scr, 80);
    t_reset(rows, 40);
    resize(rows, 40);
}

// Splice the ids array and tell the list (one splice).
static void splice(size_t at, size_t removed, size_t added) {
    memmove(&ids[at + added], &ids[at + removed], (nids - at - removed) * sizeof(ids[0]));
    for (size_t k = 0; k < added; k++)
        ids[at + k] = next_id++;
    nids = nids - removed + added;
    list_splice_t ch = {at, removed, added};
    list_spliced(&ls, &ch, 1);
}

TEST(the_cursor_follows_its_item_through_splices) {
    open_ids(100, 10);
    list_goto(&ls, 30);
    draw();
    int row = bar(), id = ids[30];
    splice(0, 0, 5);                                // five in at the top
    draw();
    CHECK_EQ(ids[ls.cursor], id);
    CHECK_EQ(bar(), row);                           // same item, same screen row
    splice(10, 3, 0);                               // three gone above it
    splice(ls.cursor + 1, 2, 1);                    // and below it
    draw();
    CHECK_EQ(ids[ls.cursor], id);
    CHECK_EQ(bar(), row);
    splice(ls.cursor, 0, 2);                        // two in right before it: it stays on its item
    CHECK_EQ(ids[ls.cursor], id);
    size_t at = ls.cursor;
    splice(at - 1, 3, 0);                           // its own row goes: the row now at its place
    CHECK_EQ(ls.cursor, at - 1);
    splice(0, nids, 0);                             // all of them
    CHECK_EQ(list_cursor(&ls), LIST_NO_ROW);
    splice(0, 0, 4);
    CHECK_EQ(ls.cursor, 0);
    draw();
    CHECK(strstr(status(), " 1/4") != NULL);
    CHECK(!source.outside);
}

TEST(several_splices_at_once_and_a_wrong_one) {
    open_ids(50, 10);
    list_goto(&ls, 25);
    int id = ids[25];
    // From the last up: 40-41 go, 30 in, 10-12 go.
    memmove(&ids[40], &ids[42], 8 * sizeof(ids[0]));
    nids = 48;
    memmove(&ids[31], &ids[30], 18 * sizeof(ids[0]));
    ids[30] = next_id++;
    nids = 49;
    memmove(&ids[10], &ids[13], 36 * sizeof(ids[0]));
    nids = 46;
    list_splice_t ch[] = {{40, 2, 0}, {30, 0, 1}, {10, 3, 0}};
    list_spliced(&ls, ch, 3);
    CHECK_EQ(ls.count, 46);
    CHECK_EQ(ids[ls.cursor], id);

    needle_id = 100000;                             // a search: a wrong splice stops it, as
    keys("/zzz\r");                                 // list_changed() does
    CHECK(list_busy(&ls));
    size_t cur = ls.cursor;
    list_splice_t bad = {.at = 47, .added = 1};     // past the end
    list_spliced(&ls, &bad, 1);
    CHECK(!list_busy(&ls));
    CHECK_EQ(ls.cursor, cur);
    draw();
    CHECK(!strcmp(status(), "search stopped: the list changed"));
    keys("/zzz\r");
    list_splice_t wrong = {.at = 0, .added = 2};    // the count says otherwise
    list_spliced(&ls, &wrong, 1);
    CHECK(!list_busy(&ls));
    CHECK_EQ(ls.count, 46);
    CHECK_EQ(ls.cursor, cur);
}

TEST(a_search_goes_on_over_rows_coming_in) {
    open_ids(1000, 10);
    list_goto(&ls, 500);
    keys("/needle\r");                              // from row 501 on, round to 500
    CHECK(list_busy(&ls));
    list_step(&ls, clock_us += 1000);
    // New rows where the search hasn't been: below it, and above the cursor (after the wrap).
    splice(900, 0, 3);
    needle_id = ids[901];
    finish();
    CHECK_EQ(ids[ls.cursor], needle_id);
    draw();
    CHECK(strstr(status(), " 902/1003") != NULL);   // found before the wrap: no message

    open_ids(1000, 10);                             // rows in where it has been: not looked at
    list_goto(&ls, 0);
    keys("/needle\r");
    for (int s = 0; s < 4; s++)
        list_step(&ls, clock_us += 1000);           // past row 300
    splice(100, 0, 1);
    needle_id = ids[100];
    finish();
    CHECK_EQ(looked[needle_id], 0);
    CHECK_EQ(ls.cursor, 0);
    draw();
    CHECK(!strcmp(status(), "not found"));

    open_ids(1000, 10);                             // new mail at the top while searching on
    list_goto(&ls, 10);                             // from the cursor: looked at after the wrap
    keys("/needle\r");
    splice(0, 0, 2);
    needle_id = ids[0];
    finish();
    CHECK_EQ(ids[ls.cursor], needle_id);
    draw();
    CHECK(!strcmp(status(), "search wrapped around"));

    open_ids(200, 10);                              // the next row goes from the end: on from
    list_goto(&ls, 50);                             // the first, and the match says it wrapped
    keys("/needle\r");
    for (int s = 0; s < 1; s++)
        list_step(&ls, clock_us += 1000);           // rows 51-178 seen, 179 next
    splice(170, 30, 0);
    needle_id = ids[3];
    finish();
    CHECK_EQ(ls.cursor, 3);
    draw();
    CHECK(!strcmp(status(), "search wrapped around"));

    open_ids(300, 10);                              // every row it had still to look at goes
    list_goto(&ls, 0);
    keys("/needle\r");
    CHECK(list_busy(&ls));
    splice(0, 300, 0);
    CHECK(!list_busy(&ls));
    draw();
    CHECK(!strcmp(status(), "not found"));
    CHECK_EQ(list_cursor(&ls), LIST_NO_ROW);
}

// Random splices under a search for what isn't there: every row there from the start to the
// end is looked at once, no row twice, and no row is asked for outside the window told.
TEST(random_splices_under_a_search_look_at_each_row_once) {
    unsigned seed = 4242;
    for (int round = 0; round < 300; round++) {
        size_t n = 1 + (size_t)(round * 7) % 900;
        open_ids(n, 8);
        int first = next_id;                        // ids below it were there at the start
        seed = seed * 1103515245u + 12345u;
        list_goto(&ls, (seed >> 8) % n);
        memset(looked, 0, sizeof(looked));
        keys("/needle\r");
        bool gone_ids[IDS_MAX] = {0};
        int steps = 0;
        while (list_busy(&ls) && steps++ < 2000) {
            seed = seed * 1103515245u + 12345u;
            if ((seed >> 12) % 3 == 0 && nids < IDS_MAX - 100) {
                size_t at = (seed >> 4) % (nids + 1);
                seed = seed * 1103515245u + 12345u;
                size_t r = (seed >> 9) % 4 == 0 ? (seed >> 3) % (nids - at + 1) % 40 : 0;
                size_t a = (seed >> 14) % 5;
                for (size_t k = at; k < at + r; k++)
                    if (ids[k] < IDS_MAX)
                        gone_ids[ids[k]] = true;
                splice(at, r, a);
                CHECK(ls.scan.left <= ls.count);
                CHECK(!ls.scan.on || ls.scan.i < ls.count);
            } else {
                list_step(&ls, clock_us += 1000);
            }
            CHECK(!source.outside);
        }
        CHECK(!list_busy(&ls));
        for (int id = 0; id < first; id++)
            CHECK_EQ(looked[id], gone_ids[id] ? looked[id] : 1);
        for (int id = 0; id < next_id; id++)
            CHECK(looked[id] <= 1);
    }
}

TEST_MAIN(
    RUN(worst_case_rows_fit_the_scratch_of_their_width);
    RUN(shows_rows_the_cursor_bar_and_the_status);
    RUN(the_cursor_moves_and_the_list_scrolls);
    RUN(scrolling_holds_at_every_size);
    RUN(an_empty_list);
    RUN(a_list_of_one_row);
    RUN(rows_removed_under_the_cursor);
    RUN(the_cursor_follows_its_item_when_the_program_says_where);
    RUN(search_goes_on_from_the_cursor_and_wraps_once);
    RUN(n_before_any_search_says_so);
    RUN(a_long_search_runs_in_steps_and_can_be_stopped);
    RUN(a_search_redraws_its_progress_sparingly);
    RUN(only_the_rows_on_screen_are_asked_for);
    RUN(the_status_row_alone_asks_for_no_rows);
    RUN(the_status_row_doesnt_hide_a_wanted_frame);
    RUN(the_status_row_changed_while_it_goes_out);
    RUN(only_changed_rows_go_out);
    RUN(enter_and_the_programs_keys_are_handed_over);
    RUN(g_and_capital_g_go_to_the_ends_unless_the_program_claims_them);
    RUN(a_number_then_enter_goes_to_that_row);
    RUN(rows_are_drawn_with_their_attributes);
    RUN(rows_with_wide_marked_and_unsafe_text);
    RUN(cells_line_up_columns);
    RUN(a_row_longer_than_the_buffer_is_cut);
    RUN(the_status_row_has_the_programs_words_and_the_log_count);
    RUN(a_redraw_then_goto_moves_the_bar);
    RUN(setting_the_same_words_again_draws_nothing);
    RUN(a_search_tells_the_source_its_rows_first);
    RUN(a_search_step_waits_for_a_frame_part_out);
    RUN(a_row_without_its_end_is_ended);
    RUN(case_is_ignored_from_a_to_z);
    RUN(the_status_rows_texts_are_cut_on_a_character);
    RUN(a_message_lasts_until_the_next_key);
    RUN(frames_in_small_pieces_show_the_same);
    RUN(a_new_size_keeps_the_cursor_on_screen);
    RUN(random_keys_keep_invariants);
    RUN(the_programs_text_question_is_answered);
    RUN(the_programs_choice_is_answered);
    RUN(a_question_waits_for_the_users_own_prompt);
    RUN(rows_change_while_a_question_is_open);
    RUN(a_message_waits_under_the_programs_choice);
    RUN(the_programs_key_codes_are_handed_over);
    RUN(the_cursor_follows_its_item_through_splices);
    RUN(several_splices_at_once_and_a_wrong_one);
    RUN(a_search_goes_on_over_rows_coming_in);
    RUN(random_splices_under_a_search_look_at_each_row_once);
)
