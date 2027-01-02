// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/edit/script_screen_view.c: the rows of a program's full screen and the keys that wait for it.

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "edit/script_screen_view.h"
#include "edit/taskscreen_abi.h"
#include "files/openfiles_abi.h"
#include "shell/keys.h"
#include "test.h"

static lsv_t view;
static int rows, cols;
static uint8_t draw[SOS_SCREEN_DATA];
static size_t len;

static void reset(void) {
    lsv_free(&view);
    memset(&view, 0, sizeof(view));
    rows = 24;
    cols = 80;
    draw[0] = SOS_SCREEN_DRAW_END;
    memset(draw + 1, 0, SOS_SCREEN_HEAD - 1);
    len = SOS_SCREEN_HEAD;
}

// Row r (from 0) of the draw under way: n bytes.
static void add(int r, const char *text, size_t n) {
    CHECK(len + SOS_SCREEN_ROW_HEAD + n <= sizeof(draw));
    draw[len++] = (uint8_t)r;
    draw[len++] = (uint8_t)(r >> 8);
    draw[len++] = (uint8_t)n;
    draw[len++] = (uint8_t)(n >> 8);
    memcpy(draw + len, text, n);
    len += n;
}
#define ROW(r, text) add(r, text, sizeof(text) - 1)     // (a switch has a NUL)

static void send(void) {
    bool end;
    CHECK_EQ(lsv_draw(&view, draw, len, rows, cols, &end), 0);
    CHECK(end);
}

// Row r (from 0) as the frame driver would send it, after its positioning and erase.
static char shown[SCREEN_ROW_BYTES + 1];
static const char *row(int r, int width) {
    size_t n = lsv_render(&view, r, width, shown);
    CHECK(n <= SCREEN_ROW_BYTES_FOR(width));
    char head[16];
    size_t start = screen_row_start(r, head);    // (its NUL would land in the row)
    shown[n] = '\0';
    return shown + start;
}

static void type(const char *bytes) {
    for (const char *p = bytes; *p; p++)
        lsv_key(&view, (unsigned char)*p);
}

static bool takes(const uint32_t *want, int n) {
    uint32_t k[LSV_KEYS];
    return lsv_take(&view, k, LSV_KEYS) == n && !memcmp(k, want, (size_t)n * sizeof(*k)) && !lsv_has_keys(&view);
}

// --- rows ----------------------------------------------------------------------------------------

TEST(rows_show_what_was_sent) {
    reset();
    ROW(0, "hello");
    ROW(2, "first");
    ROW(2, "second");                   // the last one counts
    send();
    CHECK(!strcmp(row(0, 80), "hello"));
    CHECK(!strcmp(row(1, 80), ""));
    CHECK(!strcmp(row(2, 80), "second"));
}

TEST(the_cursor) {
    reset();
    draw[0] |= SOS_SCREEN_DRAW_CURSOR;
    draw[1] = 2;
    draw[3] = 6;
    send();
    CHECK(view.cshown && view.crow == 2 && view.ccol == 6);
    draw[0] = SOS_SCREEN_DRAW_END;
    send();
    CHECK(!view.cshown);
}

TEST(switches_of_attributes) {
    reset();
    ROW(0, "Span \0\x08\0" "0.500\0\0\0 m");
    ROW(1, "\0\x21\x05x\0\0\0y");
    ROW(2, "\0\x06\0u");
    ROW(3, "\0\x01\0a\0\x01\0b\0\x20\0\0\0\0c");        // the same twice; one with nothing behind it
    ROW(4, "\0\xf0\xffz\0\x01");                        // colours there aren't; a switch cut short
    send();
    CHECK(!strcmp(row(0, 80), "Span \x1b[0;7m0.500\x1b[0m m"));
    CHECK(!strcmp(row(1, 80), "\x1b[0;1;31;44mx\x1b[0my"));
    CHECK(!strcmp(row(2, 80), "\x1b[0;2;4mu\x1b[m"));
    CHECK(!strcmp(row(3, 80), "\x1b[0;1mab\x1b[0mc"));
    CHECK(!strcmp(row(4, 80), "\x1b[0mz\x1b[m"));
}

TEST(a_row_cannot_move_the_cursor_or_change_the_terminal) {
    reset();
    // Each control shows as '?' in its column; the escape's other bytes are text.
    ROW(0, "a\x1b[2Jb\nc\x7f" "d\re");
    send();
    CHECK(!strcmp(row(0, 80), "a?[2Jb?c?d?e"));
}

TEST(a_row_is_cut_at_the_screens_width) {
    char many[101];
    reset();
    memset(many, 'x', 100);
    add(0, many, 100);
    memcpy(many, "\0\x08", 3);
    add(1, many, 33);
    ROW(2, "aaaaaaaaaaaaaaaaaaa\xe4\xb8\xad");          // a wide character that would cross the edge: a space
    send();
    CHECK_EQ(strlen(row(0, 20)), 20u);
    CHECK(!strcmp(row(1, 20), "\x1b[0;7mxxxxxxxxxxxxxxxxxxxx\x1b[m"));
    CHECK(!strcmp(row(2, 20), "aaaaaaaaaaaaaaaaaaa "));
}

// A switch before every column: it ends early, never past its scratch (row() checks).
TEST(switches_crowding_a_row_stop_it_short_of_the_scratch) {
    for (int width = SCREEN_COLS_MIN; width <= 300; width += 70) {
        reset();
        cols = width;
        char text[300 * 5];
        for (int i = 0; i < width; i++)
            memcpy(text + i * 5, i % 2 ? "\0\x2f\x07\xc3\xa9" : "\0\x02\0\xc3\xa9", 5);
        add(0, text, (size_t)width * 5);
        send();
        const char *r = row(0, width);
        CHECK(strlen(r) > (size_t)width);
        CHECK(!strcmp(r + strlen(r) - 3, "\x1b[m"));
    }
}

// Core 0 keeps only what the screen can show: rows past it, and bytes past what its columns hold.
TEST(rows_keep_only_what_the_screen_shows) {
    reset();
    rows = 5;
    cols = 20;
    static char many[3000];
    memset(many, 'w', sizeof(many));
    add(4, many, sizeof(many));
    ROW(9, "a");
    ROW(0xffff, "a");                   // past the most rows that a screen has
    send();
    CHECK_EQ((size_t)view.row[4].cap, LSV_ROW_MAX(20));
    CHECK_EQ(strlen(row(4, 20)), 20u);
    CHECK(view.row[9].text == NULL);
}

TEST(a_malformed_draw_is_refused) {
    reset();
    bool end;
    const uint8_t cut[] = {SOS_SCREEN_DRAW_END, 0, 0, 0, 0, 0, 0, 10, 0, 'a'};
    CHECK_EQ(lsv_draw(&view, cut, sizeof(cut), 24, 80, &end), SOS_EINVAL);
    CHECK(!end);
    CHECK_EQ(lsv_draw(&view, cut, 3, 24, 80, &end), SOS_EINVAL);
    CHECK_EQ(lsv_draw(&view, cut, SOS_SCREEN_HEAD + 2, 24, 80, &end), SOS_EINVAL);
    // A flag that isn't known, before any row.
    const uint8_t flag[] = {SOS_SCREEN_DRAW_END | 0x80, 0, 0, 0, 0, 2, 0, 1, 0, 'a'};
    CHECK_EQ(lsv_draw(&view, flag, sizeof(flag), 24, 80, &end), SOS_EINVAL);
    CHECK(!end && !view.row[2].text);
}

// --- keys ----------------------------------------------------------------------------------------

TEST(keys_as_a_program_gets_them) {
    reset();
    type("a\r\t\x7f\x01Z");
    lsv_key(&view, KEY_UP);
    lsv_key(&view, KEY_SHIFT_WORD_LEFT);
    lsv_key(&view, KEY_PGDN);
    type("\xc3\xa9\xe4\xb8\xad\xf0\x9f\x98\x80");
    lsv_resized(&view);
    const uint32_t want[] = {'a', '\r', '\t', 0x7f, 1, 'Z', SOS_KEY_UP, SOS_KEY_SHIFT_CTRL_LEFT, SOS_KEY_PGDN,
                             SOS_KEY_CHAR + 0xe9, SOS_KEY_CHAR + 0x4e2d, SOS_KEY_CHAR + 0x1f600, SOS_KEY_RESIZE};
    CHECK(takes(want, 13));
}

TEST(what_is_no_character_is_dropped) {
    reset();
    type("\x80");                       // a stray continuation byte
    type("\xc3");                       // a character cut short by another key
    type("b");
    type("\xe4\xb8");
    lsv_key(&view, KEY_UP);             // ... which leaves nothing of it
    type("\xad");
    type("\xed\xa0\x80\xc0\x80\xf5");   // a surrogate, an ASCII byte written long, past the last one
    lsv_key(&view, -1);
    const uint32_t want[] = {'b', SOS_KEY_UP};
    CHECK(takes(want, 2));
}

// A full queue drops what comes after, and says so; but Ctrl-C takes the last one's place.
TEST(a_full_queue) {
    reset();
    for (int i = 0; i < LSV_KEYS + 10; i++)
        lsv_key(&view, 'k');
    CHECK_EQ(view.lost, 10u);
    CHECK(lsv_full(&view) && lsv_waiting(&view) == LSV_KEYS && !lsv_has_key(&view, 0x03));
    lsv_key(&view, 0x03);
    CHECK(lsv_has_key(&view, 0x03) && lsv_waiting(&view) == LSV_KEYS);
    uint32_t k[LSV_KEYS + 10];
    CHECK_EQ(lsv_take(&view, k, 5), 5);
    CHECK_EQ(lsv_take(&view, k, LSV_KEYS + 10), LSV_KEYS - 5);
    CHECK_EQ(k[LSV_KEYS - 6], 0x03u);
    CHECK(!lsv_full(&view) && !lsv_has_keys(&view));
}

// Every key of keys.h has a number of its own that tasks get, or is the full-screen host's.
TEST(no_key_is_lost) {
    uint32_t seen[KEYS_PAST_LAST - KEY_UP];
    int n = 0;
    for (int key = KEY_UP; key < KEYS_PAST_LAST; key++) {
        uint32_t code = lsv_key_code(key);
        if (key == KEY_CURSOR_POS || key == KEY_ATTACHED || key == KEY_LOCKED || key == KEY_RESIZED) {
            CHECK_EQ(code, 0);
            continue;
        }
        CHECK(code >= 0x100 && code < SOS_KEY_CHAR);
        for (int i = 0; i < n; i++)
            CHECK(seen[i] != code);
        seen[n++] = code;
    }
    CHECK_EQ(n, 28);
}

TEST_MAIN(
    RUN(rows_show_what_was_sent);
    RUN(the_cursor);
    RUN(switches_of_attributes);
    RUN(a_row_cannot_move_the_cursor_or_change_the_terminal);
    RUN(a_row_is_cut_at_the_screens_width);
    RUN(switches_crowding_a_row_stop_it_short_of_the_scratch);
    RUN(rows_keep_only_what_the_screen_shows);
    RUN(a_malformed_draw_is_refused);
    RUN(keys_as_a_program_gets_them);
    RUN(what_is_no_character_is_dropped);
    RUN(a_full_queue);
    RUN(no_key_is_lost);
    lsv_free(&view);
)
