// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/edit/editor.c: the editor's text, keys and screen. The screen output goes
// through a tiny terminal emulator, so the tests check what a terminal would show.

#include <stdlib.h>

#include "edit/editor.h"
#include "rowscratch.h"
#include "shell/keys.h"
#include "termemu.h"
#include "test.h"

// --- helpers -------------------------------------------------------------------------------------

static editor_t ed;

// A size, with a row scratch of exactly that width (rowscratch.h).
static void resize(int rows, int cols) {
    scratch_for(&ed.scr, cols);
    editor_resize(&ed, rows, cols);
}

static void open_text(const char *text, int rows, int cols) {
    CHECK(editor_init(&ed, "test.txt", text, strlen(text)));
    scratch_for(&ed.scr, 80);
    t_reset(rows, cols);
    resize(rows, cols);
}

static void draw(void) {
    static char out[65536];
    size_t n = editor_draw(&ed, out, sizeof(out));
    t_feed(out, n);
    CHECK(editor_drawn(&ed));
}

// After every key: nothing in the gap is needed, but for a deleted selection's text at its end
// while Ctrl-Z can bring it back. All else there is overwritten, so what uses it shows.
static void spoil_gap(void) {
    bool kept = ed.undo_kind == EDITOR_UNDO_DELETE && !ed.undo_done;
    size_t end = ed.gap_end - (kept ? ed.undo_len : 0);
    CHECK(ed.gap <= end && end <= ed.gap_end && (!kept || ed.gap == ed.undo_pos));
    if (ed.gap < end)
        memset(ed.buf + ed.gap, '#', end - ed.gap);
}

static editor_action_t keys(const char *s) {
    editor_action_t a = EDITOR_NONE;
    for (; *s; s++) {
        a = editor_key(&ed, (unsigned char)*s);
        spoil_gap();
    }
    return a;
}

static void key(int k) {
    editor_key(&ed, k);
    spoil_gap();
}

// The text as it would be saved.
static const char *saved(void) {
    static char buf[EDITOR_MAX_TEXT * 2 + 1];
    size_t pos = 0, n = 0, got;
    while ((got = editor_export(&ed, &pos, buf + n, 7)) > 0)     // small pieces on purpose
        n += got;
    buf[n] = '\0';
    CHECK_EQ(n, editor_saved_len(&ed));
    return buf;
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

// --- tests ---------------------------------------------------------------------------------------

TEST(shows_text_status_and_help) {
    open_text("hello\nworld\n", 6, 40);
    draw();
    CHECK_LINE(0, "hello");
    CHECK_LINE(1, "world");
    CHECK_LINE(2, "");                      // the empty line after the last newline
    CHECK_LINE(3, "~");
    CHECK(strstr(t_line(4), "test.txt") != NULL);
    CHECK(strstr(t_line(4), "line 1/3 col 1") != NULL);
    CHECK(strstr(t_line(5), "Ctrl-S save") != NULL);
    CHECK_EQ(t_row, 0);
    CHECK_EQ(t_col, 0);
    CHECK(t_cursor_on);
    editor_free(&ed);
}

TEST(typing_inserts_and_marks_modified) {
    open_text("ac", 5, 50);
    key(KEY_RIGHT);
    keys("b");
    CHECK(ed.modified);
    CHECK(!strcmp(saved(), "abc"));
    draw();
    CHECK_LINE(0, "abc");
    CHECK(strstr(t_line(3), "[modified]") != NULL);
    CHECK_EQ(t_col, 2);
    keys("\rX");
    CHECK(!strcmp(saved(), "ab\nXc"));
    editor_free(&ed);
}

TEST(what_a_program_asks) {
    CHECK(editor_init(&ed, "f", "ab\xe6\xbc\xa2z", 6));
    CHECK(!editor_modified(&ed) && !editor_asking(&ed) && !editor_leaving(&ed) && !editor_crlf(&ed));
    editor_goto(&ed, 3);                            // inside the character: to its start
    editor_key(&ed, 'X');
    CHECK_EQ(editor_at(&ed, 2), 'X');
    editor_goto(&ed, SIZE_MAX);
    editor_key(&ed, 'Y');
    CHECK_EQ(editor_at(&ed, 7), 'Y');
    CHECK(editor_modified(&ed));
    editor_key(&ed, 17);
    CHECK(editor_leaving(&ed));
    editor_key(&ed, 6);
    CHECK(editor_asking(&ed));
    editor_saved_quietly(&ed);                      // the question stays
    CHECK(!editor_modified(&ed) && editor_asking(&ed));
    editor_free(&ed);
    CHECK(editor_init(&ed, "f", "a\r\nb\r\n", 6));
    CHECK(editor_crlf(&ed));
    editor_free(&ed);
    CHECK(editor_init(&ed, "f", "To: \nbody", 9));
    editor_goto(&ed, 4);
    editor_key(&ed, KEY_DOWN);
    editor_key(&ed, 'X');
    CHECK_EQ(editor_at(&ed, 5), 'X');               // the line's start
    editor_free(&ed);
}

TEST(backspace_and_delete) {
    open_text("abc\ndef", 5, 30);
    key(KEY_DOWN);                          // start of "def"
    keys("\x7f");                           // joins the lines
    CHECK(!strcmp(saved(), "abcdef"));
    key(KEY_DELETE);
    CHECK(!strcmp(saved(), "abcef"));
    keys("\x04");                           // Ctrl-D deletes forward too
    CHECK(!strcmp(saved(), "abcf"));
    key(KEY_HOME);
    keys("\x7f\b");                         // nothing before the start
    CHECK(!strcmp(saved(), "abcf"));
    key(KEY_END);
    key(KEY_DELETE);                        // nothing after the end
    CHECK(!strcmp(saved(), "abcf"));
    editor_free(&ed);
}

TEST(utf8_moves_and_deletes_whole_characters) {
    open_text("a\xc3\xa9" "b\xe2\x82\xac" "c", 5, 30);       // a é b € c
    key(KEY_RIGHT);
    key(KEY_RIGHT);                         // past é (2 bytes)
    CHECK_EQ(ed.cursor, 3);
    key(KEY_RIGHT);
    key(KEY_RIGHT);                         // past € (3 bytes)
    CHECK_EQ(ed.cursor, 7);
    key(KEY_LEFT);
    CHECK_EQ(ed.cursor, 4);
    keys("\x7f");                           // removes b
    key(KEY_LEFT);
    key(KEY_DELETE);                        // removes é
    CHECK(!strcmp(saved(), "a\xe2\x82\xac" "c"));
    draw();
    CHECK_LINE(0, "a\xe2\x82\xac" "c");
    keys("\xc3\xb1");                       // typed ñ arrives as two bytes
    CHECK(!strcmp(saved(), "a\xc3\xb1\xe2\x82\xac" "c"));
    editor_free(&ed);
}

TEST(dangerous_bytes_show_as_question_marks) {
    // ESC sequence, C1 as a raw byte and UTF-8-encoded, invalid UTF-8, bidi override, CR, DEL.
    open_text("a\x1b[2Jb\x9b" "c\xc2\x9b" "d\xff" "e\xe2\x80\xae" "f\rg\x7fh", 5, 60);
    draw();                                 // t_feed() CHECKs that no control reaches it
    CHECK_LINE(0, "a?[2Jb?c?d?e?f?g?h");
    editor_free(&ed);
}

TEST(tabs_expand_to_tab_stops) {
    open_text("\tx\nab\ty", 5, 30);
    draw();
    CHECK_LINE(0, "        x");
    CHECK_LINE(1, "ab      y");
    key(KEY_RIGHT);
    draw();
    CHECK_EQ(t_col, 8);
    key(KEY_DOWN);                          // column 8 on "ab\ty": just after the tab
    CHECK_EQ(ed.cursor, 2 + 1 + 3);
    editor_free(&ed);
}

TEST(up_and_down_keep_the_column) {
    open_text("long line here\nab\nanother long line", 6, 40);
    for (int i = 0; i < 10; i++)
        key(KEY_RIGHT);
    key(KEY_DOWN);                          // short line: end of "ab"
    CHECK_EQ(ed.cursor, 15 + 2);
    key(KEY_DOWN);                          // back to column 10
    CHECK_EQ(ed.cursor, 18 + 10);
    key(KEY_UP);
    key(KEY_UP);
    CHECK_EQ(ed.cursor, 10);
    key(KEY_UP);                            // first line: stays
    CHECK_EQ(ed.cursor, 10);
    editor_free(&ed);
}

TEST(scrolls_down_and_up) {
    char text[2000] = "";
    for (int i = 1; i <= 50; i++)
        sprintf(text + strlen(text), "line %d\n", i);
    open_text(text, 7, 30);                 // 5 text rows
    draw();
    CHECK_LINE(0, "line 1");
    CHECK_LINE(4, "line 5");
    for (int i = 0; i < 5; i++)
        key(KEY_DOWN);
    draw();
    CHECK_LINE(0, "line 2");
    CHECK_LINE(4, "line 6");
    CHECK_EQ(t_row, 4);
    key(KEY_PGDN);
    draw();
    CHECK_LINE(4, "line 10");
    CHECK(strstr(t_line(5), "line 10/51") != NULL);
    key(KEY_PGUP);
    key(KEY_PGUP);
    key(KEY_PGUP);
    draw();
    CHECK_LINE(0, "line 1");
    CHECK_EQ(t_row, 0);
    editor_free(&ed);
}

TEST(full_width_row_keeps_its_last_character) {
    open_text("abcdefghijklmnopqrst\nxyz", 5, 20);      // exactly 20 columns
    draw();
    CHECK_LINE(0, "abcdefghijklmnopqrst");
    CHECK_LINE(1, "xyz");
    editor_free(&ed);
}

TEST(long_file_name_shows_its_end) {
    char name[200];
    memset(name, 'd', sizeof(name));
    strcpy(name + 150, "/the-file.txt");
    CHECK(editor_init(&ed, name, "", 0));
    scratch_for(&ed.scr, 80);
    CHECK(strlen(ed.name) == sizeof(ed.name) - 1);
    CHECK(!strncmp(ed.name, "...", 3));
    CHECK(strstr(ed.name, "/the-file.txt") != NULL);
    editor_free(&ed);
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

// The end shown starts on a character, not inside one (#886): 100 three-byte characters and
// "x", 301 bytes, whose last 60 would start inside one.
TEST(long_file_name_end_starts_on_a_character) {
    char name[400] = "";
    for (int i = 0; i < 100; i++)
        strcat(name, "\xe4\xb8\xad");
    strcat(name, "x");
    CHECK(editor_init(&ed, name, "", 0));
    scratch_for(&ed.scr, 80);
    CHECK(!strncmp(ed.name, "...", 3) && whole_utf8(ed.name));
    CHECK_EQ(strlen(ed.name), 3 + 19 * 3 + 1);      // 19 whole characters and "x"
    editor_message(&ed, name);                      // a message too long for its line
    // 42 characters of 127 bytes' room (the shared prompt line's, prompt.h; 95 before #964)
    CHECK(whole_utf8(ed.prompt.msg) && strlen(ed.prompt.msg) == 126);
    editor_free(&ed);
}

TEST(long_lines_scroll_sideways) {
    char text[300];
    for (int i = 0; i < 100; i++)
        text[i] = (char)('0' + i % 10);
    text[100] = '\0';
    open_text(text, 5, 20);
    key(KEY_END);
    draw();
    CHECK_EQ(t_col, 19);
    CHECK_LINE(0, "1234567890123456789");          // columns 81-99, cursor past the end
    key(KEY_HOME);
    draw();
    CHECK_LINE(0, "01234567890123456789");
    CHECK_EQ(t_col, 0);
    editor_free(&ed);
}

TEST(only_changed_rows_are_redrawn) {
    char text[2000] = "";
    for (int i = 1; i <= 20; i++)
        sprintf(text + strlen(text), "line %d\n", i);
    open_text(text, 24, 80);
    draw();
    size_t full = t_bytes;
    t_bytes = 0;
    keys("x");                              // one text row and the status row change
    draw();
    CHECK(t_bytes < 200);                   // vs. the whole screen
    CHECK(full > 400);
    CHECK_LINE(0, "xline 1");
    t_bytes = 0;
    key(KEY_RIGHT);                         // the status row (column) and cursor only
    draw();
    CHECK(t_bytes < 120);
    editor_free(&ed);
}

TEST(drawing_fits_the_space_given) {
    char text[4000] = "";
    for (int i = 1; i <= 40; i++)
        sprintf(text + strlen(text), "this is line number %d of the test text\n", i);
    open_text(text, 30, 80);
    static char out[120];                   // a status row (~100 bytes) or two text rows
    int calls = 0;
    while (!editor_drawn(&ed)) {
        size_t n = editor_draw(&ed, out, sizeof(out));
        CHECK(n <= sizeof(out));
        t_feed(out, n);
        CHECK(++calls < 100);
    }
    CHECK(calls > 3);
    CHECK_LINE(27, "this is line number 28 of the test text");
    CHECK(t_cursor_on);
    CHECK_EQ(editor_draw(&ed, out, sizeof(out)), 0);     // nothing more to do
    editor_free(&ed);
}

TEST(change_during_a_frame_restarts_it) {
    open_text("one\ntwo\nthree\n", 10, 40);
    static char out[64];                    // a row or two per call
    t_feed(out, editor_draw(&ed, out, sizeof(out)));
    CHECK(!editor_drawn(&ed));
    keys("X");
    while (!editor_drawn(&ed))
        t_feed(out, editor_draw(&ed, out, sizeof(out)));
    CHECK_LINE(0, "Xone");
    CHECK_LINE(2, "three");
    CHECK_EQ(t_col, 1);
    editor_free(&ed);
}

TEST(save_and_quit) {
    open_text("abc", 5, 30);
    CHECK_EQ(keys("\x11"), EDITOR_QUIT);    // unmodified: Ctrl-Q quits
    keys("x");
    CHECK_EQ(keys("\x11"), EDITOR_NONE);    // modified: asks first
    draw();
    CHECK(strstr(t_line(4), "unsaved changes") != NULL);
    CHECK_EQ(keys("\x11"), EDITOR_QUIT);
    keys("y");
    CHECK_EQ(keys("\x11"), EDITOR_NONE);
    keys("z");                              // another key disarms it
    CHECK_EQ(keys("\x11"), EDITOR_NONE);
    CHECK_EQ(keys("\x13"), EDITOR_SAVE);    // Ctrl-S
    CHECK_EQ(keys("\x0f"), EDITOR_SAVE);    // Ctrl-O
    editor_saved(&ed, false, "write failed");
    CHECK(ed.modified);
    editor_saved(&ed, true, "saved");
    CHECK(!ed.modified);
    CHECK_EQ(keys("\x18"), EDITOR_QUIT);    // Ctrl-X quits too
    editor_free(&ed);
}

TEST(ctrl_l_redraws_and_asks_for_size) {
    open_text("abc", 5, 30);
    draw();
    CHECK_EQ(keys("\x0c"), EDITOR_RESIZE);
    CHECK(!editor_drawn(&ed));
    resize(8, 50);
    t_reset(8, 50);
    draw();
    CHECK_LINE(0, "abc");
    CHECK(strstr(t_line(6), "test.txt") != NULL);
    resize(1, 1000);            // clamped
    CHECK_EQ(ed.scr.rows, EDITOR_ROWS_MIN);
    CHECK_EQ(ed.scr.cols, EDITOR_COLS_MAX);
    editor_free(&ed);
}

TEST(crlf_files_keep_their_line_ends) {
    open_text("a\r\nb\r\n", 5, 30);
    CHECK(ed.crlf);
    CHECK_EQ(editor_len(&ed), 4);           // shown without the CRs
    draw();
    CHECK_LINE(0, "a");
    key(KEY_END);
    keys("\rc");
    CHECK(!strcmp(saved(), "a\r\nc\r\nb\r\n"));
    editor_free(&ed);

    open_text("a\r\nb\n", 5, 30);           // mixed: kept as they are
    CHECK(!ed.crlf);
    CHECK(!strcmp(saved(), "a\r\nb\n"));
    editor_free(&ed);
}

TEST(word_skip_and_text_start_and_end) {
    open_text("foo  bar-baz\n  qux", 5, 40);
    key(KEY_WORD_RIGHT);
    CHECK_EQ(ed.cursor, 3u);                // to the end of the word
    key(KEY_WORD_RIGHT);
    CHECK_EQ(ed.cursor, 8u);                // past the spaces, to the end of "bar"
    key(KEY_WORD_RIGHT);
    CHECK_EQ(ed.cursor, 12u);               // "baz": '-' separates
    key(KEY_WORD_RIGHT);
    CHECK_EQ(ed.cursor, 18u);               // across the newline and the indentation
    key(KEY_WORD_RIGHT);
    CHECK_EQ(ed.cursor, 18u);               // the end: stays
    key(KEY_WORD_LEFT);
    CHECK_EQ(ed.cursor, 15u);               // to the start of "qux"
    key(KEY_WORD_LEFT);
    CHECK_EQ(ed.cursor, 9u);                // "baz"
    key(KEY_WORD_LEFT);
    key(KEY_WORD_LEFT);
    CHECK_EQ(ed.cursor, 0u);
    key(KEY_WORD_LEFT);
    CHECK_EQ(ed.cursor, 0u);
    key(KEY_CTRL_END);
    CHECK_EQ(ed.cursor, 18u);
    draw();
    CHECK_EQ(t_row, 1);
    CHECK_EQ(t_col, 5);
    key(KEY_CTRL_HOME);
    CHECK_EQ(ed.cursor, 0u);
    CHECK(!ed.modified);
    editor_free(&ed);

    open_text("\xc3\xa9t\xc3\xa9 x", 5, 40);     // été x: a word is whole characters
    key(KEY_WORD_RIGHT);
    CHECK_EQ(ed.cursor, 5u);
    draw();
    CHECK_EQ(t_col, 3);
    key(KEY_WORD_RIGHT);
    key(KEY_WORD_LEFT);
    CHECK_EQ(ed.cursor, 6u);
    key(KEY_WORD_LEFT);
    CHECK_EQ(ed.cursor, 0u);
    editor_free(&ed);
}

TEST(find_moves_to_the_next_match) {
    open_text("cat dog\nbird dog\ncat", 6, 40);
    keys("\x06" "dog\r");                   // Ctrl-F dog
    CHECK_EQ(ed.cursor, 4);
    keys("\x06\r");                         // empty: the last search again
    CHECK_EQ(ed.cursor, 13);
    keys("\x06\r");                         // wraps around
    CHECK_EQ(ed.cursor, 4);
    draw();
    CHECK(strstr(t_line(5), "wrapped") != NULL);
    keys("\x06" "zebra\r");
    CHECK_EQ(ed.cursor, 4);
    draw();
    CHECK(strstr(t_line(5), "not found") != NULL);
    keys("\x06" "ca");
    draw();
    CHECK_LINE(5, "Search: ca");
    CHECK_EQ(t_row, 5);
    CHECK_EQ(t_col, 10);
    keys("x\x7f\x03");                      // edit the query, then cancel with Ctrl-C
    CHECK(!ed.finding);
    CHECK_EQ(ed.cursor, 4);
    CHECK(!ed.modified);                    // search keys never touched the text
    editor_free(&ed);
}

TEST(size_limit) {
    char *big = malloc(EDITOR_MAX_TEXT + 1);
    memset(big, 'a', EDITOR_MAX_TEXT + 1);
    CHECK(!editor_init(&ed, "big", big, EDITOR_MAX_TEXT + 1));
    scratch_for(&ed.scr, 80);
    editor_free(&ed);
    CHECK(editor_init(&ed, "full", big, EDITOR_MAX_TEXT));
    scratch_for(&ed.scr, 80);
    keys("b");                              // can't grow
    CHECK_EQ(editor_len(&ed), EDITOR_MAX_TEXT);
    CHECK(!ed.modified);
    CHECK(strstr(ed.prompt.msg, "128 KB") != NULL);
    editor_free(&ed);
    free(big);
}

TEST(open_in_two_steps_with_a_lower_limit) {
    char *fill = editor_open(&ed, "two.txt", 6, 2000, false);
    scratch_for(&ed.scr, 80);
    CHECK(fill != NULL);
    memcpy(fill, "ab\r\ncd", 6);
    editor_opened(&ed);
    CHECK(ed.crlf);                         // looked at once filled, and stripped in place
    CHECK_EQ(editor_len(&ed), 5);
    CHECK(!strcmp(saved(), "ab\r\ncd"));
    CHECK_EQ(ed.limit, 2000);
    CHECK_EQ(ed.cap, 2000);                 // allocated whole: no growth while typing
    for (int i = 0; i < 2100; i++)
        keys("x");
    CHECK_EQ(editor_saved_len(&ed), 2000);  // the limit holds where EDITOR_MAX_TEXT would not,
    CHECK_EQ(editor_len(&ed), 1999);        // counting the CR that saving puts back
    CHECK(strstr(ed.prompt.msg, "2000 bytes") != NULL);
    editor_free(&ed);

    CHECK(editor_open(&ed, "big.txt", 2001, 2000, false) == NULL);    // over the limit
    scratch_for(&ed.scr, 80);
    editor_free(&ed);                       // safe after a refusal
    CHECK(editor_open(&ed, "max.txt", 10, EDITOR_MAX_TEXT * 2, false) != NULL);
    scratch_for(&ed.scr, 80);
    CHECK_EQ(ed.limit, EDITOR_MAX_TEXT);    // never more than the compile-time most
    editor_free(&ed);
}

TEST(grows_while_typing) {
    open_text("", 5, 30);
    for (int i = 0; i < 5000; i++)
        keys(i % 50 == 49 ? "\r" : "q");
    CHECK_EQ(editor_len(&ed), 5000);
    CHECK_EQ(ed.cap, (size_t)EDITOR_MAX_TEXT);
    CHECK_EQ(saved()[49], '\n');
    draw();
    CHECK(strstr(t_line(3), "line 101/101") != NULL);
    editor_free(&ed);
}

TEST(log_messages_waiting_show_in_status) {
    open_text("abc", 5, 60);
    draw();
    editor_set_log_waiting(&ed, 3);
    CHECK(!editor_drawn(&ed));
    draw();
    CHECK(strstr(t_line(3), "3 log messages held (dmesg)") != NULL);
    editor_set_log_waiting(&ed, 3);         // unchanged: nothing to draw
    CHECK(editor_drawn(&ed));
    editor_free(&ed);
}

// --- wide characters and combining marks ---------------------------------------------------------

#define HAN "\xe6\xbc\xa2"                    // U+6F22, two columns
#define JI  "\xe5\xad\x97"                    // U+5B57, two columns
#define ACUTE "\xcc\x81"                    // U+0301 combining acute accent, no column

TEST(wide_characters_take_two_columns) {
    open_text(HAN JI "ab\n", 5, 30);
    draw();
    CHECK_LINE(0, HAN JI "ab");
    key(KEY_RIGHT);
    draw();
    CHECK_EQ(t_col, 2);
    key(KEY_END);
    draw();
    CHECK_EQ(t_col, 6);
    CHECK(strstr(t_line(3), "col 7") != NULL);
    editor_free(&ed);
}

TEST(up_and_down_across_wide_characters) {
    open_text(HAN JI HAN JI "\nabcdefgh", 5, 30);
    key(KEY_RIGHT);
    key(KEY_RIGHT);                         // column 4
    key(KEY_DOWN);
    CHECK_EQ(ed.cursor, 12 + 1 + 4);        // 'e'
    key(KEY_LEFT);                          // column 3 ('d')
    key(KEY_UP);                            // inside the second wide character: before it
    CHECK_EQ(ed.cursor, 3);
    editor_free(&ed);
}

TEST(wide_character_cut_by_the_right_edge) {
    open_text("abcdefghijklmnopqrs" HAN "z\nnext", 5, 20);    // the wide one at column 19
    draw();                                 // (the test terminal CHECKs it isn't sent there)
    CHECK_LINE(0, "abcdefghijklmnopqrs");
    CHECK_LINE(1, "next");
    editor_free(&ed);
}

TEST(cursor_on_a_wide_character_at_the_edge_scrolls_it_in) {
    open_text("abcdefghijklmnopqrs" HAN "z", 5, 20);
    for (int i = 0; i < 19; i++)
        key(KEY_RIGHT);                     // onto the wide character at columns 19-20
    draw();
    CHECK_LINE(0, "bcdefghijklmnopqrs" HAN);
    CHECK_EQ(t_col, 18);
    editor_free(&ed);
}

TEST(wide_character_cut_by_the_left_edge) {
    char text[200] = "";
    for (int i = 0; i < 30; i++)
        strcat(text, HAN);                  // 60 columns
    open_text(text, 5, 20);
    key(KEY_END);                           // column 60: col_off 41 cuts the one at 40-41
    draw();
    const char *row = t_line(0);
    CHECK(row[0] == ' ');
    CHECK(!strncmp(row + 1, HAN, 3));
    CHECK_EQ(t_col, 19);
    editor_free(&ed);
}

TEST(scrolling_back_left_shows_the_line_start) {
    open_text("0123456789012345678901234567890123456789\nabcdefgh", 5, 20);
    key(KEY_END);                           // column 40: scrolled right
    draw();
    key(KEY_DOWN);                          // end of "abcdefgh", column 8: fits on screen
    draw();
    CHECK_LINE(1, "abcdefgh");              // from the start, not from column 8
    CHECK_EQ(t_col, 8);
    editor_free(&ed);
}

TEST(combining_marks_go_with_their_letter) {
    open_text("e" ACUTE "x", 5, 30);
    draw();
    CHECK_LINE(0, "e" ACUTE "x");
    key(KEY_RIGHT);                         // over e and its accent
    CHECK_EQ(ed.cursor, 3);
    draw();
    CHECK_EQ(t_col, 1);
    key(KEY_LEFT);
    CHECK_EQ(ed.cursor, 0);
    key(KEY_DELETE);                        // both go
    CHECK(!strcmp(saved(), "x"));
    editor_free(&ed);

    open_text("ab" "e" ACUTE ACUTE, 5, 30);
    key(KEY_END);
    keys("\x7f");                           // backspace takes the letter and both marks
    CHECK(!strcmp(saved(), "ab"));
    editor_free(&ed);
}

TEST(combining_mark_with_nothing_to_join_shows_as_question_mark) {
    open_text("x\n" ACUTE "ab\n\t" ACUTE "\n\x01" ACUTE, 6, 30);
    draw();
    CHECK_LINE(1, "?ab");                   // at the start of a line
    CHECK_LINE(2, "        ?");             // after a tab
    CHECK_LINE(3, "??");                    // after a character shown as '?'
    key(KEY_DOWN);                          // onto the lone mark, a column of its own
    CHECK_EQ(ed.cursor, 2);
    key(KEY_RIGHT);
    CHECK_EQ(ed.cursor, 2 + 2);
    key(KEY_LEFT);
    CHECK_EQ(ed.cursor, 2);
    key(KEY_LEFT);                          // back over the newline into the line above
    CHECK_EQ(ed.cursor, 1);
    editor_free(&ed);
}

TEST(marks_beyond_the_limit_show_as_question_marks) {
    open_text("e" ACUTE ACUTE ACUTE "z", 5, 30);
    draw();
    CHECK_LINE(0, "e" ACUTE ACUTE "?z");    // two go with the e, the third stands alone
    key(KEY_RIGHT);
    CHECK_EQ(ed.cursor, 5);
    key(KEY_RIGHT);
    CHECK_EQ(ed.cursor, 7);
    draw();
    CHECK_EQ(t_col, 2);
    editor_free(&ed);
}

TEST(a_long_run_of_marks_stays_in_bounds) {
    // Reported in review: 2000 marks on one letter overflowed the row buffer.
    static char text[1 + 2000 * 2 + 1];
    text[0] = 'a';
    for (int i = 0; i < 2000; i++)
        memcpy(text + 1 + 2 * i, ACUTE, 2);
    text[sizeof(text) - 1] = '\0';
    open_text(text, 24, 80);
    draw();                                 // (ASan checks the row buffer)
    const char *row = t_line(0);
    CHECK(!strncmp(row, "a" ACUTE ACUTE "???", 8));
    CHECK_EQ(strlen(row), 1 + 4 + 79);      // one column per unit, cut at 80
    key(KEY_END);
    draw();
    CHECK_EQ(t_col, 79);
    editor_free(&ed);
}

// The row scratch is as big as the width in use needs, no more (#1332; rowscratch.h gives the
// tests one of exactly that size): rows of the text that takes the most bytes a column
// (four-byte characters with two four-byte marks each), all of it selected, under a message and a
// name of the same, fit at every width, on rows whose number takes three digits too.
TEST(worst_case_rows_fit_the_scratch_of_their_width) {
    static const int widths[] = {20, 21, 33, 80, 132, 399, 400};
    static char text[110 * (402 * 12 + 1) + 1];
    static char out[65536];
    for (size_t w = 0; w < sizeof(widths) / sizeof(widths[0]); w++) {
        int cols = widths[w], rows = cols > 80 ? 24 : 110;
        size_t n = 0;
        for (int r = 0; r < rows; r++) {
            for (int c = 0; c < cols + 2; c++) {
                memcpy(text + n, "\xf0\x9d\x90\x80\xf0\x9d\x85\xa7\xf0\x9d\x85\xa7", 12);
                n += 12;
            }
            text[n++] = '\n';
        }
        CHECK(n <= EDITOR_MAX_TEXT);
        char name[61];
        for (int i = 0; i < 5; i++)
            memcpy(name + 12 * i, "\xf0\x9d\x90\x80\xf0\x9d\x85\xa7\xf0\x9d\x85\xa7", 12);
        name[60] = '\0';
        CHECK(editor_init(&ed, name, text, n));
        scratch_for(&ed.scr, 80);
        t_reset(rows + 2, cols);
        resize(rows + 2, cols);
        for (int pass = 0; pass < 3; pass++) {
            if (pass == 1)
                for (int r = 0; r < rows; r++)
                    key(KEY_SHIFT_DOWN);            // every line selected, its newline too
            if (pass == 2) {
                key(KEY_END);                       // scrolled sideways: units cut by the edges
                editor_message(&ed, name);
            }
            int calls = 0;
            while (!editor_drawn(&ed) && calls++ < 100000)
                t_feed(out, editor_draw(&ed, out, sizeof(out)));
            CHECK(editor_drawn(&ed));
        }
        editor_free(&ed);
    }
}

TEST(worst_case_rows_go_out_in_pieces) {
    // Four-byte characters with two four-byte marks each (U+1D400 MATHEMATICAL BOLD CAPITAL A,
    // U+1D167 combining tremolo), a full screen of them at the widest size: a row is far more
    // than edit.c can send at once.
    static char text[EDITOR_ROWS_MAX * ((EDITOR_COLS_MAX + 5) * 12 + 1) + 1];
    size_t n = 0;
    for (int r = 0; r < EDITOR_ROWS_MAX; r++) {
        for (int c = 0; c < EDITOR_COLS_MAX + 5; c++) {
            memcpy(text + n, "\xf0\x9d\x90\x80\xf0\x9d\x85\xa7\xf0\x9d\x85\xa7", 12);
            n += 12;
        }
        text[n++] = '\n';
    }
    text[n] = '\0';
    if (n > EDITOR_MAX_TEXT)
        n = EDITOR_MAX_TEXT;                // the editor's limit: as much as it takes
    CHECK(editor_init(&ed, "worst", text, n));
    scratch_for(&ed.scr, 80);
    t_reset(EDITOR_ROWS_MAX, EDITOR_COLS_MAX);
    resize(EDITOR_ROWS_MAX, EDITOR_COLS_MAX);
    static char out[2048];                  // what edit.c sends at most
    int calls = 0;
    while (!editor_drawn(&ed) && calls < 100000) {
        size_t got = editor_draw(&ed, out, sizeof(out));
        CHECK(got > 0);                     // progress on every call
        CHECK(got <= sizeof(out));
        t_feed(out, got);
        calls++;
    }
    CHECK(editor_drawn(&ed));
    size_t lines = 0;                       // text rows (the rest show '~'): each took 3 calls
    for (size_t i = 0; i < n; i++)
        lines += text[i] == '\n';
    CHECK(calls > (int)(2 * lines));
    CHECK(!strncmp(t_line(0), "\xf0\x9d\x90\x80", 4));     // (the test terminal doesn't know
                                                            // U+1D167 is a mark: no more checks)
    editor_free(&ed);
}

TEST(a_row_cut_short_by_a_restart_is_sent_again) {
    open_text("0123456789abcdefghijklmnopqrstuvwxyz\nsecond\n", 5, 40);
    static char out[24];                    // less than the first row
    t_feed(out, editor_draw(&ed, out, sizeof(out)));
    CHECK(!editor_drawn(&ed));
    CHECK(strlen(t_line(0)) < 36);          // only part of it has arrived
    key(KEY_DOWN);                          // a change: the frame restarts
    while (!editor_drawn(&ed))
        t_feed(out, editor_draw(&ed, out, sizeof(out)));
    CHECK_LINE(0, "0123456789abcdefghijklmnopqrstuvwxyz");
    CHECK_LINE(1, "second");
    CHECK_EQ(t_row, 1);
    CHECK(t_cursor_on);
    editor_free(&ed);
}

TEST(a_big_terminal_is_used_whole) {
    char text[8000] = "";
    for (int i = 1; i <= 150; i++)
        sprintf(text + strlen(text), "line %d%s\n", i, i == 3 ? " is long: 0123456789"
                "0123456789" "0123456789" "0123456789" "0123456789" "0123456789" "0123456789"
                "0123456789" "0123456789" "0123456789" "0123456789" "0123456789" "0123456789"
                "0123456789" "0123456789" "0123456789" "0123456789" "0123456789" "0123456789"
                "0123456789" "0123456789" "0123456789" "0123456789" "0123456789" "0123456789"
                "0123456789" "0123456789" "0123456789" "0123456789" "0123456789" : "");
    open_text(text, 120, 320);
    draw();
    CHECK_LINE(0, "line 1");
    CHECK_LINE(117, "line 118");
    CHECK_EQ(strlen(t_line(2)), 316u);     // longer than 160 columns, shown whole
    CHECK(strstr(t_line(118), "line 1/151") != NULL);
    CHECK(strstr(t_line(119), "Ctrl-S save") != NULL);
    for (int i = 0; i < 300; i++)
        key(KEY_DOWN);
    draw();
    CHECK_LINE(117, "");                    // the line after the last newline
    CHECK_EQ(t_row, 117);
    resize(1000, 1000);         // a terminal beyond the limits: clamped
    CHECK_EQ(ed.scr.rows, EDITOR_ROWS_MAX);
    CHECK_EQ(ed.scr.cols, EDITOR_COLS_MAX);
    editor_free(&ed);
}

TEST(wide_characters_in_the_status_and_search) {
    CHECK(editor_init(&ed, HAN JI ".txt", "", 0));
    scratch_for(&ed.scr, 80);
    t_reset(5, 40);
    resize(5, 40);
    draw();
    CHECK(strstr(t_line(3), HAN JI ".txt") != NULL);
    keys("\x06" HAN);
    draw();
    CHECK_LINE(4, "Search: " HAN);
    CHECK_EQ(t_col, 10);
    editor_free(&ed);

    char name[64] = "";
    for (int i = 0; i < 12; i++)
        strcat(name, HAN);                  // 24 columns: cut to fit, never half a character
    CHECK(editor_init(&ed, name, "", 0));
    scratch_for(&ed.scr, 80);
    t_reset(5, 20);
    resize(5, 20);
    draw();
    editor_free(&ed);
}

// On a very long line, typing doesn't walk the line, and a key that does is counted: the editor
// says when a pass has had its share.
TEST(a_pass_has_a_share_of_walking_on_a_long_line) {
    static char text[100001];
    memset(text, 'a', 100000);
    open_text(text, 8, 40);
    key(KEY_END);                           // a scan to the line's end
    CHECK(!editor_pass_full(&ed));
    ed.walked = 0;
    for (int i = 0; i < 4096; i++)
        key('b');
    CHECK_EQ(ed.walked, 0);
    key(0x7f);
    CHECK_EQ(ed.walked, 2 * 104096);        // to the line's start, and along it
    CHECK(!editor_pass_full(&ed));
    key(0x7f);
    CHECK(editor_pass_full(&ed));
    CHECK_EQ(ed.walked, 0);
    CHECK_EQ(editor_len(&ed), 104094);
    editor_free(&ed);

    text[200] = '\0';
    open_text(text, 8, 40);
    key(KEY_END);
    for (int i = 0; i < 256; i++) {          // a pass of the keys that walk most
        key(0x7f);
        key('b');
        key(KEY_LEFT);
        key(KEY_RIGHT);
    }
    CHECK(!editor_pass_full(&ed));
    editor_free(&ed);
}

// Every way a key can go through much text counts: scans for a line's ends, words and matches,
// and a save.
TEST(scans_and_saves_count_too) {
    static char text[120001];
    memset(text, 'a', 120000);
    open_text(text, 8, 40);
    static const int keys_that_scan[] = {KEY_END, KEY_HOME, KEY_WORD_RIGHT, KEY_WORD_LEFT,
                                         KEY_PGDN, KEY_PGUP, KEY_DOWN};
    for (size_t k = 0; k < sizeof(keys_that_scan) / sizeof(*keys_that_scan); k++) {
        key(keys_that_scan[k] == KEY_HOME || keys_that_scan[k] == KEY_WORD_LEFT ||
                    keys_that_scan[k] == KEY_PGUP ? KEY_CTRL_END : KEY_CTRL_HOME);
        ed.walked = 0;
        key(keys_that_scan[k]);
        CHECK(ed.walked >= 120000 && ed.walked <= 3 * 120000);   // not once a row
    }
    ed.walked = 0;
    key(0x06);
    keys("zz\r");
    CHECK(ed.walked >= 120000);
    ed.walked = 0;
    key(0x12);
    keys("zz\rq\r");
    CHECK(ed.walked >= 119000);             // every place the search can start
    editor_free(&ed);

    open_text("a", 8, 40);
    CHECK(!editor_pass_full(&ed));
    CHECK_EQ(editor_key(&ed, 0x13), EDITOR_SAVE);
    CHECK(editor_pass_full(&ed));
    editor_free(&ed);
}

// The column Up and Down aim for is where the last other key left the cursor, typing included.
TEST(up_and_down_aim_for_the_column_after_typing) {
    open_text("abcdefgh\nab\nabcdefgh", 8, 40);
    key(KEY_DOWN);
    keys("cdefg");                          // "cdefg|ab", column 5
    key(KEY_UP);
    keys("1");                              // at 5 of the first line, so aiming for 6 now
    key(KEY_DOWN);
    key(KEY_DOWN);
    keys("2");
    CHECK(!strcmp(saved(), "abcde1fgh\ncdefgab\nabcdef2gh"));
    editor_free(&ed);
}

// Replace-all shortens a line far above the screen, and one on it: row 0 stays the start of a line.
TEST(the_screen_starts_at_a_line_after_the_text_above_changes) {
    static char t[4096];
    size_t o = 0;
    for (int i = 0; i < 60; i++)
        o += (size_t)snprintf(t + o, sizeof(t) - o, "x line %02d %.*s\n", i, i % 7, "abcdefg");
    memcpy(strstr(t, "line 03"), "WORD 03", 7);
    memcpy(strstr(t, "line 29"), "WORD 29", 7);
    open_text(t, 7, 40);                    // 5 text rows
    for (int i = 0; i < 30; i++)
        key(KEY_DOWN);
    draw();
    keys("\x12WORD\rw\r");                  // Ctrl-R: WORD -> w
    keys("ay");
    draw();
    CHECK(ed.top == 0 || editor_at(&ed, ed.top - 1) == '\n');
    CHECK(strncmp(t_line(0), "x line ", 7) == 0);
    editor_free(&ed);
}

// The limit is on the file as saved: a CRLF file's line ends count two bytes each, however they
// got there (typed, pasted, a cut undone), and the CRs that are there when it opens.
TEST(a_crlf_text_grows_no_further_than_it_saves) {
    CHECK(editor_open(&ed, "t", 8, 16, false) != NULL);
    memcpy(ed.buf, "ab\r\ncd\r\n", 8);
    editor_opened(&ed);
    scratch_for(&ed.scr, 80);
    resize(8, 40);
    keys("1234\r\r\r");                    // 4 and two line ends fit; the third doesn't
    CHECK_EQ(editor_saved_len(&ed), 16);
    CHECK(strstr(ed.prompt.msg, "can't grow") != NULL);
    key(0x0b);                              // Ctrl-K: the line, and its room back
    size_t cut_to = editor_saved_len(&ed);
    CHECK(cut_to < 16);
    key(0x15);                              // pasted where it was
    CHECK_EQ(editor_saved_len(&ed), 16);
    key(0x15);                              // and once more: refused
    CHECK_EQ(editor_saved_len(&ed), 16);
    key(0x7f);                              // a line end less, two bytes more
    keys("xy");
    CHECK_EQ(editor_saved_len(&ed), 16);
    editor_free(&ed);
}

// The same under random edits, at the limit: the count of line ends stays right and the saved
// size within the limit.
TEST(random_edits_of_a_crlf_text_stay_within_the_limit) {
    srand(77);
    CHECK(editor_open(&ed, "t", 6, 64, false) != NULL);
    memcpy(ed.buf, "a\r\nb\r\n", 6);
    editor_opened(&ed);
    scratch_for(&ed.scr, 80);
    resize(8, 30);
    static const int pool[] = {
        'a', 'b', '\r', '\r', 0x7f, 0x04, 0x0b, 0x15, 0x1a, 0x03, 0x1e, 0x12, 'y', 'n',
        KEY_LEFT, KEY_RIGHT, KEY_UP, KEY_DOWN, KEY_CTRL_HOME, KEY_CTRL_END,
    };
    for (int i = 0; i < 200000; i++) {
        key(pool[rand() % (int)(sizeof(pool) / sizeof(pool[0]))]);
        size_t lines = 0;
        for (size_t p = 0; p < editor_len(&ed); p++)
            lines += editor_at(&ed, p) == '\n';
        CHECK_EQ(ed.newlines, lines);
        CHECK(editor_saved_len(&ed) <= 64);
    }
    editor_free(&ed);
}

// No way is known to hold more than the limit; were there one, nothing more goes in.
TEST(a_text_past_the_limit_takes_no_more) {
    open_text("a\r\nb\r\n", 7, 40);
    ed.limit = 3;                           // saved as it is: 6 bytes
    keys("x\r");
    CHECK_EQ(editor_len(&ed), 4);
    keys("\x12" "a\rlonger\r");
    keys("ay");
    CHECK_EQ(editor_len(&ed), 4);
    editor_free(&ed);
}

TEST(random_keys_keep_invariants) {
    srand(1234);
    open_text("start\n\tof\xc3\xa9 text\n", 8, 30);
    static const int pool[] = {
        'a', 'z', ' ', '\r', '\t', 0x7f, 0x04, 0xc3, 0xa9, 0xe2, 0x80, 0xae, 0x1b,
        0xe6, 0xbc, 0xa2, 0xcc, 0x81,       // pieces of a wide character and a combining mark
        KEY_LEFT, KEY_RIGHT, KEY_UP, KEY_DOWN, KEY_HOME, KEY_END, KEY_PGUP, KEY_PGDN, KEY_DELETE,
        KEY_WORD_LEFT, KEY_WORD_RIGHT, KEY_CTRL_HOME, KEY_CTRL_END,
    };
    static char out[600];
    for (int i = 0; i < 20000; i++) {
        key(pool[rand() % (int)(sizeof(pool) / sizeof(pool[0]))]);
        CHECK(ed.cursor <= editor_len(&ed));
        if (i % 7 == 0)
            while (!editor_drawn(&ed))
                t_feed(out, editor_draw(&ed, out, sizeof(out)));
    }
    editor_free(&ed);
}

#define CTRL_KEY(c) ((c) & 0x1f)

// --- select, copy, cut, paste (#748); undo (#749) --------------------------------------------

// Row r's reverse-video cells as 'x', the rest as '.', over its first n columns.
static const char *rev_row(int r, int n) {
    static char out[T_COLS + 1];
    for (int c = 0; c < n; c++)
        out[c] = t_rev[r][c] ? 'x' : '.';
    out[n] = '\0';
    return out;
}

static void text_is(const char *want) {
    const char *got = saved();
    CHECK(!strcmp(got, want));
    if (strcmp(got, want))
        fprintf(stderr, "  text \"%s\"\n  want \"%s\"\n", got, want);
}

// The bottom line's words: an open choice's question, else the message.
#define LINE_WORDS (ed.prompt.mode == PROMPT_CHOICE ? ed.prompt.question : ed.prompt.msg)
#define CHECK_MSG(sub) CHECK(strstr(LINE_WORDS, (sub)) != NULL)

TEST(shift_selects_both_ways_and_copies) {
    open_text("hello world\nsecond\n", 6, 40);
    for (int i = 0; i < 5; i++)
        key(KEY_SHIFT_RIGHT);
    draw();
    CHECK(!strcmp(rev_row(0, 12), "xxxxx......."));
    CHECK(strstr(t_line(4), "5 selected") != NULL);
    key(CTRL_KEY('C'));
    CHECK_MSG("copied 5 bytes");
    CHECK(!ed.selecting && ed.clip_len == 5 && !memcmp(ed.clip, "hello", 5));
    draw();
    CHECK(!strcmp(rev_row(0, 12), "............"));
    key(KEY_END);
    key(CTRL_KEY('U'));                     // paste at the end of the line
    text_is("hello worldhello\nsecond\n");
    // Backwards: Shift+Left from the end of "world", then Shift+Ctrl+Left.
    key(KEY_HOME);
    for (int i = 0; i < 11; i++)
        key(KEY_RIGHT);
    key(KEY_SHIFT_WORD_LEFT);
    key(CTRL_KEY('C'));
    CHECK(ed.clip_len == 5 && !memcmp(ed.clip, "world", 5));
    // A movement without Shift ends a Shift selection.
    key(KEY_SHIFT_RIGHT);
    CHECK(ed.selecting);
    key(KEY_RIGHT);
    CHECK(!ed.selecting);
    editor_free(&ed);
}

TEST(mark_selects_with_plain_movement) {
    open_text("one\ntwo\nthree\n", 8, 40);
    key(0x1e);                              // Ctrl-^ sets the mark
    CHECK_MSG("mark set");
    key(KEY_DOWN);
    key(KEY_RIGHT);
    CHECK(ed.selecting && ed.mark == 0 && ed.cursor == 5);
    draw();
    CHECK(!strcmp(rev_row(0, 5), "xxxx."));   // "one" and its newline (a reversed space)
    CHECK(!strcmp(rev_row(1, 5), "x...."));
    key(CTRL_KEY('G'));                     // cancelled
    CHECK(!ed.selecting);
    key(0x00);                              // Ctrl-Space does the same as Ctrl-^
    CHECK(ed.selecting);
    key(0x00);
    CHECK(!ed.selecting);
    CHECK_MSG("mark unset");
    editor_free(&ed);
}

TEST(cut_a_line_or_a_selection_and_paste) {
    open_text("one\ntwo\nthree", 8, 40);
    key(KEY_DOWN);
    key(CTRL_KEY('K'));                     // nothing selected: the line, newline included
    text_is("one\nthree");
    CHECK(ed.clip_len == 4 && !memcmp(ed.clip, "two\n", 4));
    CHECK_MSG("cut 4 bytes");
    key(KEY_CTRL_END);
    key(CTRL_KEY('K'));                     // the last line, without a newline after it
    text_is("one\n");
    key(KEY_CTRL_HOME);
    key(CTRL_KEY('U'));
    text_is("threeone\n");
    // A selection across lines.
    key(KEY_CTRL_HOME);
    key(KEY_RIGHT);
    key(KEY_SHIFT_DOWN);
    key(CTRL_KEY('K'));
    text_is("t");
    CHECK(ed.clip_len == 8 && !memcmp(ed.clip, "hreeone\n", 8));
    key(CTRL_KEY('K'));                     // an empty line at the end: nothing
    editor_free(&ed);
    open_text("", 6, 40);
    key(CTRL_KEY('K'));
    CHECK_MSG("nothing to cut");
    key(CTRL_KEY('U'));
    CHECK_MSG("nothing to paste");
    editor_free(&ed);
}

TEST(typing_ends_the_selection_and_edits_as_usual) {
    open_text("abc", 6, 40);
    key(KEY_SHIFT_RIGHT);
    keys("X");
    CHECK(!ed.selecting);
    text_is("aXbc");                        // typed at the cursor, nothing replaced
    editor_free(&ed);
}

TEST(paste_over_the_limit_is_refused_whole) {
    char *fill = editor_open(&ed, "t", 6, 10, false);
    scratch_for(&ed.scr, 80);
    memcpy(fill, "abcdef", 6);
    editor_opened(&ed);
    t_reset(6, 40);
    resize(6, 40);
    for (int i = 0; i < 4; i++)
        key(KEY_SHIFT_RIGHT);
    key(CTRL_KEY('C'));                     // 4 bytes copied, 4 bytes of room: fits
    key(CTRL_KEY('U'));
    text_is("abcdabcdef");
    key(CTRL_KEY('U'));                     // no room left: refused whole
    text_is("abcdabcdef");
    CHECK_MSG("can't grow past");
    editor_free(&ed);
}

TEST(copy_over_the_clipboard_cap_is_refused) {
    static char big[EDITOR_CLIP_MAX + 2];
    memset(big, 'a', EDITOR_CLIP_MAX + 1);
    big[EDITOR_CLIP_MAX + 1] = '\0';
    open_text(big, 6, 40);
    key(0x1e);
    key(KEY_CTRL_END);
    key(CTRL_KEY('C'));
    CHECK_MSG("selection too large to copy");
    CHECK(ed.clip == NULL && ed.selecting);     // nothing taken; the selection stays
    key(KEY_LEFT);                              // one byte less: exactly the cap
    key(CTRL_KEY('C'));
    CHECK(ed.clip_len == EDITOR_CLIP_MAX);
    CHECK_MSG("copied 32.0 KB");
    key(CTRL_KEY('K'));                         // nothing selected: the line, over the cap
    CHECK_MSG("selection too large to copy");
    CHECK(editor_len(&ed) == EDITOR_CLIP_MAX + 1);
    editor_free(&ed);
}

TEST(selections_keep_whole_characters) {
    // a, e + combining acute (one unit), a wide CJK character, x.
    open_text("ae\xcc\x81\xe6\xbc\xa2x\n", 6, 40);
    key(KEY_RIGHT);
    key(KEY_SHIFT_RIGHT);                   // the e with its mark
    key(KEY_SHIFT_RIGHT);                   // the wide character
    draw();
    CHECK(!strcmp(rev_row(0, 6), ".xxx.."));  // e: one cell; the wide one: two
    key(CTRL_KEY('K'));
    text_is("ax\n");
    CHECK(ed.clip_len == 6 && !memcmp(ed.clip, "e\xcc\x81\xe6\xbc\xa2", 6));
    key(CTRL_KEY('Z'));                     // undo: back, selection as it was
    text_is("ae\xcc\x81\xe6\xbc\xa2x\n");
    CHECK(ed.selecting && ed.mark == 1 && ed.cursor == 7);
    editor_free(&ed);
}

TEST(highlight_follows_horizontal_scrolling) {
    open_text("0123456789abcdefghijklmnopqrstuvwxyz\n", 6, 20);
    key(0x1e);                              // mark at column 0
    for (int i = 0; i < 30; i++)
        key(KEY_RIGHT);                     // the view scrolls to keep the cursor
    draw();
    CHECK(ed.col_off > 0);
    // Every visible column left of the cursor is selected; the cursor's column isn't.
    int cur = (int)(30 - ed.col_off);
    for (int c = 0; c < cur; c++)
        CHECK(t_rev[0][c]);
    CHECK(!t_rev[0][cur]);
    editor_free(&ed);
}

TEST(crlf_file_cut_and_paste_keep_crlf) {
    open_text("a\r\nb\r\nc\r\n", 6, 40);
    key(KEY_DOWN);
    key(CTRL_KEY('K'));
    text_is("a\r\nc\r\n");
    key(KEY_CTRL_END);
    key(CTRL_KEY('U'));
    text_is("a\r\nc\r\nb\r\n");
    editor_free(&ed);
}

TEST(undo_and_redo_a_cut_and_a_paste) {
    open_text("one two three", 6, 40);
    key(KEY_WORD_RIGHT);
    key(KEY_SHIFT_WORD_RIGHT);              // " two"
    key(CTRL_KEY('K'));
    text_is("one three");
    key(CTRL_KEY('Z'));
    text_is("one two three");
    CHECK_MSG("undid the cut");
    CHECK(ed.selecting && ed.mark == 3 && ed.cursor == 7);
    key(CTRL_KEY('Z'));                     // redo
    text_is("one three");
    CHECK_MSG("cut again");
    key(KEY_CTRL_END);
    key(CTRL_KEY('U'));
    text_is("one three two");
    key(CTRL_KEY('Z'));
    text_is("one three");
    CHECK_MSG("undid the paste");
    CHECK(ed.cursor == 9);
    key(CTRL_KEY('Z'));
    text_is("one three two");
    CHECK_MSG("pasted again");
    CHECK(ed.modified);
    editor_free(&ed);
}

TEST(undo_is_lost_by_an_edit_or_a_copy) {
    open_text("abc def", 6, 40);
    key(KEY_SHIFT_WORD_RIGHT);
    key(CTRL_KEY('K'));
    keys("x");                              // an edit after the cut
    key(CTRL_KEY('Z'));
    CHECK_MSG("nothing to undo");
    text_is("x def");
    key(KEY_HOME);
    key(KEY_SHIFT_RIGHT);
    key(CTRL_KEY('K'));                     // cut "x"
    key(KEY_SHIFT_RIGHT);
    key(CTRL_KEY('C'));                     // a copy replaces the clipboard: the cut's text
    key(CTRL_KEY('Z'));                     // is gone, so the record went with it
    CHECK_MSG("nothing to undo");
    text_is(" def");
    // Movement doesn't lose it.
    key(KEY_CTRL_END);
    key(CTRL_KEY('U'));
    key(KEY_HOME);
    key(CTRL_KEY('Z'));
    CHECK_MSG("undid the paste");
    text_is(" def");
    editor_free(&ed);
}

// Through keys this can't happen: any edit clears the record, and undoing a cut (or redoing a
// paste) only puts back room the cut (or the undo) freed. The guard is checked by hand: a record
// whose text no longer fits is refused whole, the text and the record left as they were.
TEST(undo_that_no_longer_fits_is_refused_whole) {
    char *fill = editor_open(&ed, "t", 6, 8, false);
    scratch_for(&ed.scr, 80);
    memcpy(fill, "abcdef", 6);
    editor_opened(&ed);
    t_reset(6, 40);
    resize(6, 40);
    for (int i = 0; i < 3; i++)
        key(KEY_SHIFT_RIGHT);
    key(CTRL_KEY('K'));                     // "abc" cut: "def", room for 5
    text_is("def");
    ed.undo_len = 6;                        // as if more had to go back than there is room for
    key(CTRL_KEY('Z'));
    CHECK_MSG("can't undo the cut");
    text_is("def");
    CHECK(ed.undo_kind == EDITOR_UNDO_CUT && !ed.undo_done);
    ed.undo_len = 3;
    key(CTRL_KEY('Z'));
    text_is("abcdef");
    editor_free(&ed);
}

// The clipboard may hold a secret (a /var/conf file): a shorter copy reuses its block wiped, so
// nothing of the old text stays past the new one.
TEST(clipboard_is_wiped_when_replaced) {
    open_text("password123 x", 6, 40);
    key(KEY_SHIFT_WORD_RIGHT);
    key(CTRL_KEY('C'));
    CHECK(ed.clip_len == 11 && ed.clip_cap == 11);
    key(KEY_CTRL_END);
    key(KEY_SHIFT_LEFT);
    key(CTRL_KEY('C'));                     // "x": the same block, the rest wiped
    CHECK(ed.clip_len == 1 && ed.clip_cap == 11 && ed.clip[0] == 'x');
    for (size_t i = 1; i < ed.clip_cap; i++)
        CHECK(ed.clip[i] == 0);
    key(KEY_CTRL_HOME);
    key(0x1e);
    key(KEY_CTRL_END);
    key(CTRL_KEY('C'));                     // bigger: a new block
    CHECK(ed.clip_len == 13 && ed.clip_cap == 13);
    editor_free(&ed);
    CHECK(ed.clip == NULL && ed.clip_cap == 0);
}

// --- Backspace, Delete and Ctrl-D on a selection (#2100) ------------------------------------------

TEST(deleting_removes_the_selection_and_undo_brings_it_back) {
    static const int del[] = {0x7f, '\b', KEY_DELETE, 0x04};
    for (int i = 0; i < 16; i++) {              // each key, both directions, by Shift and by a mark
        bool back = i & 4, mark = i & 8;
        open_text("one two three", 6, 40);
        key(KEY_SHIFT_RIGHT);
        key(CTRL_KEY('C'));                     // the clipboard: "o"
        for (int n = back ? 7 : 3; ed.cursor < (size_t)n;)
            key(KEY_RIGHT);
        if (mark)
            key(0x1e);
        key(back ? (mark ? KEY_WORD_LEFT : KEY_SHIFT_WORD_LEFT) : (mark ? KEY_WORD_RIGHT : KEY_SHIFT_WORD_RIGHT));
        size_t from = ed.mark, to = ed.cursor;
        const char *want = back ? "one  three" : "one three";
        key(del[i % 4]);
        text_is(want);
        CHECK_MSG(back ? "deleted 3 bytes (Ctrl-Z undoes)" : "deleted 4 bytes (Ctrl-Z undoes)");
        CHECK(!ed.selecting && ed.cursor == (back ? to : from) && ed.modified);
        CHECK(ed.clip_len == 1 && ed.clip[0] == 'o');
        key(CTRL_KEY('Z'));
        text_is("one two three");
        CHECK_MSG("undid the deletion");
        CHECK(ed.selecting && ed.mark == from && ed.cursor == to);
        key(CTRL_KEY('Z'));
        text_is(want);
        CHECK_MSG("deleted again");
        CHECK(!ed.selecting && ed.cursor == (back ? to : from));
        key(CTRL_KEY('Z'));                     // the selection back, and deleted by the key again
        key(del[i % 4]);
        text_is(want);
        key(KEY_CTRL_HOME);
        key(CTRL_KEY('U'));                     // the clipboard is as it was
        CHECK(saved()[0] == 'o' && saved()[1] == 'o');
        editor_free(&ed);
    }
}

TEST(deleting_without_a_selection_takes_one_character) {
    open_text("abcd", 6, 40);
    key(KEY_RIGHT);
    key(0x1e);                                  // a mark and no move: nothing is selected
    key(0x7f);
    text_is("bcd");
    CHECK(!ed.selecting);
    key(KEY_DELETE);
    text_is("cd");
    key(CTRL_KEY('Z'));
    CHECK_MSG("nothing to undo");
    // The next Backspace after a selection's is an edit: it ends the undo.
    key(KEY_CTRL_END);
    key(KEY_SHIFT_LEFT);
    key(0x7f);
    key(0x7f);
    text_is("");
    key(CTRL_KEY('Z'));
    CHECK_MSG("nothing to undo");
    editor_free(&ed);
}

// What doesn't change the text leaves the undo alone: moving, selecting, copying, searching, a
// replace that is given up, a refused cut, paste or character, drawing and saving.
TEST(undo_of_a_deletion_outlives_all_but_an_edit) {
    static char text[EDITOR_MAX_TEXT + 1];
    for (size_t i = 0; i < EDITOR_MAX_TEXT; i++)
        text[i] = i % 64 == 63 ? '\n' : (char)('a' + i / 64 % 26);
    text[EDITOR_MAX_TEXT] = '\0';
    open_text(text, 8, 80);                     // as large as a text may be, far over the clipboard
    key(KEY_DOWN);
    key(0x1e);
    key(KEY_CTRL_END);
    key(KEY_UP);
    size_t n = ed.cursor - ed.mark;
    CHECK(n > 3 * EDITOR_CLIP_MAX);
    key(KEY_DELETE);
    CHECK_EQ(editor_len(&ed), EDITOR_MAX_TEXT - n);
    CHECK_MSG("deleted 127.8 KB");
    key(CTRL_KEY('U'));
    CHECK_MSG("nothing to paste");
    key(KEY_SHIFT_UP);
    key(CTRL_KEY('C'));
    CHECK_MSG("copied 64 bytes");
    keys("\x06" "a\r");                         // Ctrl-F
    keys("\x12" "a\rb\r\x03");                  // Ctrl-R, stopped at the first match
    draw();
    key(CTRL_KEY('G'));
    CHECK_EQ(strlen(saved()), EDITOR_MAX_TEXT - n);
    editor_saved(&ed, true, "saved");
    key(KEY_CTRL_END);
    key(CTRL_KEY('Z'));
    CHECK_MSG("undid the deletion");
    CHECK(!strcmp(saved(), text) && ed.modified);
    keys("x");                                  // full again: refused, and the redo stays
    CHECK_MSG("can't grow past");
    key(CTRL_KEY('Z'));
    CHECK_MSG("deleted again");
    key(CTRL_KEY('Z'));
    CHECK(!strcmp(saved(), text));
    key(CTRL_KEY('U'));                         // no room for the 64 bytes copied
    CHECK_MSG("can't grow past");
    key(CTRL_KEY('Z'));
    CHECK_MSG("deleted again");
    CHECK_EQ(editor_len(&ed), EDITOR_MAX_TEXT - n);
    editor_free(&ed);
    text[EDITOR_CLIP_MAX + 100] = '\0';         // a cut that is refused: over the clipboard's size
    open_text(text, 8, 80);
    key(KEY_SHIFT_DOWN);
    key(KEY_DELETE);
    key(0x1e);
    key(KEY_CTRL_END);
    key(CTRL_KEY('K'));
    CHECK_MSG("selection too large");
    key(CTRL_KEY('Z'));
    CHECK(!strcmp(saved(), text));
    editor_free(&ed);
    open_text("secret\n", 6, 40);               // nothing left to delete
    key(0x1e);
    key(KEY_CTRL_END);
    key(KEY_DELETE);
    key(0x7f);
    key(KEY_DELETE);
    text_is("");
    key(CTRL_KEY('Z'));
    text_is("secret\n");
    editor_free(&ed);
}

TEST(a_deletion_in_a_crlf_text_at_its_limit_is_undone) {
    CHECK(editor_open(&ed, "t", 9, 9, false) != NULL);
    memcpy(ed.buf, "a\r\nb\r\nc\r\n", 9);
    editor_opened(&ed);
    scratch_for(&ed.scr, 80);
    resize(8, 30);
    key(KEY_RIGHT);
    key(KEY_SHIFT_DOWN);
    key(KEY_SHIFT_DOWN);
    key(0x7f);
    text_is("a\r\n");
    key(CTRL_KEY('Z'));
    text_is("a\r\nb\r\nc\r\n");
    CHECK_EQ(ed.newlines, 3);
    editor_free(&ed);
}

// Random keys on the editor and on a simple model of it, whose undo is two whole copies: the state before the
// last cut, paste or deletion, and the one after it.
typedef struct {
    char text[100];
    size_t cursor, mark;
    bool selecting, shift;
} model_t;

static void m_unselect(model_t *m) {
    m->selecting = m->shift = false;
}

static void m_put(model_t *m, size_t from, size_t to, const char *put) {
    char rest[sizeof(m->text)];
    strcpy(rest, m->text + to);
    strcpy(m->text + from, put);
    strcat(m->text, rest);
    m->cursor = from + strlen(put);
    m_unselect(m);
}

static size_t m_saved_len(const char *s, bool crlf) {
    size_t n = strlen(s);
    for (; crlf && *s; s++)
        n += *s == '\n';
    return n;
}

static void run_model(bool crlf, unsigned seed) {
    enum { LIMIT = 40 };
    static const int moves[2][4] = {{KEY_LEFT, KEY_RIGHT, KEY_CTRL_HOME, KEY_CTRL_END},
                                    {KEY_SHIFT_LEFT, KEY_SHIFT_RIGHT, KEY_SHIFT_CTRL_HOME, KEY_SHIFT_CTRL_END}};
    static const int del[] = {0x7f, KEY_DELETE, 0x04};
    const char *start = crlf ? "a\r\nb\r\n" : "a\nb\n";
    model_t m = {.text = "a\nb\n"}, before = m, after = m;
    char clip[100] = "";
    bool can_undo = false, undone = false, by_clip = false;
    int deletions = 0, back = 0;
    srand(seed);
    CHECK(editor_open(&ed, "t", strlen(start), LIMIT, false) != NULL);
    memcpy(ed.buf, start, strlen(start));
    editor_opened(&ed);
    scratch_for(&ed.scr, 80);
    resize(8, 30);
    for (int i = 0; i < 100000 && !test_failures; i++) {
        size_t len = strlen(m.text), a = m.mark < m.cursor ? m.mark : m.cursor;
        size_t b = m.mark < m.cursor ? m.cursor : m.mark;
        bool sel = m.selecting && a != b, changed = false;
        int what = rand() % 16, k;
        model_t old = m;
        if (what < 7) {                         // a move, with Shift or without
            int d = rand() % 4;
            bool shift = what < 4;
            k = moves[shift][d];
            if (shift && !m.selecting) {
                m.selecting = m.shift = true;
                m.mark = m.cursor;
            } else if (!shift && m.shift) {
                m_unselect(&m);
            }
            m.cursor = d == 0 ? m.cursor - (m.cursor > 0) : d == 1 ? m.cursor + (m.cursor < len) : d == 2 ? 0 : len;
        } else if (what == 7) {                 // set or unset the mark
            k = 0x1e;
            m.selecting = !m.selecting;
            m.shift = false;
            m.mark = m.cursor;
        } else if (what == 8) {                 // a character
            k = "xyz\r"[rand() % 4];
            char put[2] = {k == '\r' ? '\n' : (char)k, '\0'};
            m_unselect(&m);
            if (m_saved_len(m.text, crlf) + m_saved_len(put, crlf) <= LIMIT)
                m_put(&m, m.cursor, m.cursor, put);
            can_undo = can_undo && strlen(m.text) == len;
        } else if (what < 12) {
            k = del[what - 9];
            if (sel) {
                m_put(&m, a, b, "");
                changed = true;
                by_clip = false;
                deletions++;
            } else {
                m_unselect(&m);
                if (what == 9 ? m.cursor > 0 : m.cursor < len)
                    m_put(&m, m.cursor - (what == 9), m.cursor + (what != 9), "");
                can_undo = can_undo && strlen(m.text) == len;
            }
        } else if (what == 12) {                // copy
            k = CTRL_KEY('C');
            if (sel) {
                snprintf(clip, sizeof(clip), "%.*s", (int)(b - a), m.text + a);
                m_unselect(&m);
                can_undo = can_undo && !by_clip;
            }
        } else if (what == 13) {                // cut the selection, or the line
            k = CTRL_KEY('K');
            if (!sel) {
                for (a = m.cursor; a > 0 && m.text[a - 1] != '\n'; a--)
                    ;
                b = m.cursor + strcspn(m.text + m.cursor, "\n");
                b += b < len;
                old.mark = a;
                old.cursor = b;
            }
            if (a != b) {
                snprintf(clip, sizeof(clip), "%.*s", (int)(b - a), m.text + a);
                m_put(&m, a, b, "");
                old.selecting = changed = by_clip = true;
            }
        } else if (what == 14) {                // paste
            k = CTRL_KEY('U');
            if (clip[0]) {
                m_unselect(&m);
                old = m;
                if (m_saved_len(m.text, crlf) + m_saved_len(clip, crlf) <= LIMIT) {
                    m_put(&m, m.cursor, m.cursor, clip);
                    changed = by_clip = true;
                }
            }
        } else {
            k = CTRL_KEY('Z');
            if (can_undo) {
                m = undone ? after : before;
                undone = !undone;
                back += undone && !by_clip;
            }
        }
        if (changed) {
            before = old;
            before.shift = false;
            after = m;
            can_undo = true;
            undone = false;
        }
        key(k);
        CHECK_EQ(editor_len(&ed), strlen(m.text));
        for (size_t p = 0; m.text[p]; p++)
            CHECK_EQ(editor_at(&ed, p), m.text[p]);
        CHECK_EQ(editor_saved_len(&ed), m_saved_len(m.text, crlf));
        CHECK_EQ(ed.newlines, m_saved_len(m.text, true) - strlen(m.text));
        CHECK_EQ(ed.cursor, m.cursor);
        CHECK(ed.selecting == m.selecting && ed.shift_sel == m.shift && (!m.selecting || ed.mark == m.mark));
        CHECK(ed.clip_len == strlen(clip) && (!ed.clip_len || !memcmp(ed.clip, clip, ed.clip_len)));
        if (test_failures)
            fprintf(stderr, "  seed %u, key %d: 0x%x, text \"%s\"\n", seed, i, k, m.text);
    }
    CHECK(deletions > 1000 && back > 100);
    editor_free(&ed);
}

TEST(random_keys_do_what_a_simple_model_does) {
    run_model(false, 2100);
    run_model(true, 2101);
}

// --- find and replace (#959) ---------------------------------------------------------------------

// Ctrl-R, the search text, Enter, the replacement, Enter: the first question asked.
static void replace(const char *what, const char *with) {
    key(CTRL_KEY('R'));
    while (ed.prompt.len)                   // drop the last search offered
        key(0x7f);
    keys(what);
    keys("\r");
    keys(with);
    keys("\r");
}

#define CHECK_ASKING(from, to) CHECK(ed.replacing == EDITOR_REP_EACH && ed.selecting &&      \
                                     ed.mark == (from) && ed.cursor == (to) &&             \
                                     strstr(LINE_WORDS, "replace? Y yes") != NULL)

TEST(replace_asks_for_each_match) {
    open_text("cat dog cat", 6, 40);
    key(CTRL_KEY('R'));
    keys("cat");
    draw();
    CHECK_LINE(5, "Replace: cat");
    CHECK_EQ(t_col, 12);
    keys("\rco");
    draw();
    CHECK_LINE(5, "With: co");
    CHECK_EQ(t_col, 8);
    keys("w\r");
    CHECK_ASKING(0, 3);                     // the match highlighted, the cursor at its end
    CHECK(!ed.modified);
    keys("x");                              // any other key asks again, the text left alone
    CHECK_ASKING(0, 3);
    text_is("cat dog cat");
    keys("y");
    text_is("cow dog cat");
    CHECK_ASKING(8, 11);
    keys("Y");
    text_is("cow dog cow");
    CHECK(ed.replacing == EDITOR_REP_NONE && !ed.selecting);
    CHECK_MSG("replaced 2");
    CHECK_EQ(ed.cursor, 11);                // after the last replacement
    CHECK(ed.modified);
    editor_free(&ed);
}

TEST(replace_no_skips_and_ctrl_c_stops) {
    open_text("a1 a2 a3 a4", 6, 40);
    replace("a", "b");
    keys("n");
    CHECK_ASKING(3, 4);
    keys("y");
    CHECK_ASKING(6, 7);
    keys("N");
    key(CTRL_KEY('C'));
    text_is("a1 b2 a3 a4");
    CHECK(ed.replacing == EDITOR_REP_NONE && !ed.selecting);
    CHECK_MSG("replaced 1, skipped 2");
    CHECK_EQ(ed.cursor, 4);
    // Stopped before any replacement: the cursor goes back where it was.
    key(KEY_CTRL_END);
    replace("a", "b");
    CHECK_ASKING(0, 1);                     // from the end it wraps to the start
    key(CTRL_KEY('G'));
    CHECK_EQ(ed.cursor, 11);
    CHECK_MSG("nothing replaced");
    replace("a", "b");
    key(CTRL_KEY('Q'));
    CHECK(ed.replacing == EDITOR_REP_NONE);
    text_is("a1 b2 a3 a4");
    editor_free(&ed);
}

TEST(replace_prompts_cancel) {
    open_text("abc", 6, 40);
    int cancels[] = {CTRL_KEY('C'), CTRL_KEY('G'), CTRL_KEY('Q'), CTRL_KEY('R')};
    for (int i = 0; i < 4; i++) {
        key(CTRL_KEY('R'));                 // at "Replace:"
        keys("b");
        key(cancels[i]);
        CHECK(ed.replacing == EDITOR_REP_NONE);
        key(CTRL_KEY('R'));                 // at "With:"
        while (ed.prompt.len)
            key(0x7f);
        keys("b\rx");
        key(cancels[i]);
        CHECK(ed.replacing == EDITOR_REP_NONE);
    }
    key(CTRL_KEY('R'));                     // Enter on an empty search cancels too
    while (ed.prompt.len)
        key(0x7f);
    keys("\r");
    CHECK(ed.replacing == EDITOR_REP_NONE);
    keys("z");                              // and the keys after it edit as usual
    text_is("zabc");
    CHECK_EQ(ed.cursor, 1);
    editor_free(&ed);
}

TEST(replace_offers_the_last_search) {
    open_text("cat dog\nbird dog", 6, 40);
    keys("\x06" "dog\r");                   // Ctrl-F dog
    key(CTRL_KEY('R'));
    draw();
    CHECK_LINE(5, "Replace: dog");
    keys("\rcow\r");
    CHECK_ASKING(4, 7);                     // from the cursor, at the match Ctrl-F found
    keys("ay");
    text_is("cat cow\nbird cow");
    CHECK_MSG("replaced 2");
    keys("\x06\r");                         // and the replace's search is the last search now
    CHECK(strcmp(ed.last_find, "dog") == 0);
    editor_free(&ed);
}

TEST(replace_with_empty_longer_and_shorter_text) {
    open_text("one, two, three", 6, 40);
    replace(", ", "");                      // an empty replacement deletes the matches
    keys("yy");
    text_is("onetwothree");
    CHECK_MSG("replaced 2");
    key(KEY_CTRL_HOME);
    replace("two", "TWO-AND-A-HALF");
    keys("y");
    text_is("oneTWO-AND-A-HALFthree");
    CHECK_EQ(ed.cursor, 17);
    key(KEY_CTRL_HOME);
    replace("TWO-AND-A-HALF", "2");
    keys("y");
    text_is("one2three");
    CHECK_EQ(ed.cursor, 4);
    key(KEY_CTRL_HOME);
    replace("zebra", "x");
    CHECK(ed.replacing == EDITOR_REP_NONE);
    CHECK_MSG("not found");
    CHECK_EQ(ed.cursor, 0);
    editor_free(&ed);
}

TEST(replace_wraps_around_once) {
    open_text("ab ab ab", 6, 40);
    key(KEY_RIGHT);
    key(KEY_RIGHT);
    key(KEY_RIGHT);                         // at the second "ab"
    replace("ab", "XYZ");
    CHECK_ASKING(3, 5);
    keys("y");
    CHECK_ASKING(7, 9);
    keys("y");
    CHECK_ASKING(0, 2);                     // around to the start
    keys("y");
    text_is("XYZ XYZ XYZ");                 // and it stops where it began, which moved by one
    CHECK_MSG("replaced 3");
    CHECK_EQ(ed.cursor, 3);
    // A match the starting point is inside of is left: the replace begins after it and stops
    // before it.
    key(KEY_CTRL_HOME);
    key(KEY_RIGHT);
    replace("XYZ", "q");
    keys("yy");
    text_is("XYZ q q");
    CHECK_MSG("replaced 2");
    editor_free(&ed);
}

TEST(replace_adjacent_and_overlapping_matches) {
    open_text("aaa", 6, 40);
    replace("aa", "b");
    keys("y");
    text_is("ba");                          // the second "aa" overlapped the first: gone with it
    CHECK_MSG("replaced 1");
    editor_free(&ed);
    open_text("aaaa", 6, 40);
    replace("aa", "b");
    keys("n");
    CHECK_ASKING(2, 4);                     // after a skip, the search goes on past the match
    keys("y");
    text_is("aab");
    editor_free(&ed);
    open_text("abab", 6, 40);
    replace("ab", "");
    keys("yy");
    text_is("");
    CHECK_MSG("replaced 2");
    editor_free(&ed);
}

TEST(replacement_containing_the_search_is_not_searched_again) {
    open_text("a a", 6, 40);
    key(KEY_END);
    key(KEY_LEFT);                          // between the two
    replace("a", "aa");
    keys("y");
    text_is("a aa");
    CHECK_ASKING(0, 1);
    keys("y");
    text_is("aa aa");
    CHECK(ed.replacing == EDITOR_REP_NONE);
    CHECK_MSG("replaced 2");
    editor_free(&ed);
    open_text("x x x", 6, 40);
    replace("x", "xx");
    keys("a");
    CHECK_MSG("replace all 3?");
    keys("y");
    text_is("xx xx xx");
    CHECK_MSG("replaced 3");
    editor_free(&ed);
}

TEST(replace_utf8_and_crlf) {
    open_text("caf\xc3\xa9 na\xc3\xafve caf\xc3\xa9", 6, 40);
    replace("\xc3\xa9", "e");
    keys("yy");
    text_is("cafe na\xc3\xafve cafe");
    key(KEY_CTRL_HOME);
    replace("cafe", "\xe2\x98\x95");        // a 3-byte character in place of 4 bytes
    keys("a");
    keys("y");
    text_is("\xe2\x98\x95 na\xc3\xafve \xe2\x98\x95");
    CHECK_EQ(ed.cursor, strlen("\xe2\x98\x95 na\xc3\xafve \xe2\x98\x95"));
    editor_free(&ed);

    open_text("a\r\nb\r\na\r\n", 6, 40);
    CHECK(ed.crlf);
    replace("a", "line");
    keys("yy");
    CHECK(!strcmp(saved(), "line\r\nb\r\nline\r\n"));
    editor_free(&ed);
}

static void open_limited(const char *text, size_t limit) {
    char *fill = editor_open(&ed, "t", strlen(text), limit, false);
    scratch_for(&ed.scr, 80);
    memcpy(fill, text, strlen(text));
    editor_opened(&ed);
    t_reset(6, 60);
    resize(6, 60);
}

TEST(replace_all_asks_once_more_and_counts_whats_left) {
    open_text("x1 x2 x3 x4 x5", 6, 60);
    replace("x", "y");
    keys("yn");                             // one replaced, one skipped: three left
    keys("a");
    CHECK(ed.replacing == EDITOR_REP_ALL);
    CHECK_MSG("replace all 3? It can't be undone. Y/N");
    text_is("y1 x2 x3 x4 x5");
    keys("n");                              // back to this match's question
    CHECK_ASKING(6, 7);
    keys("a");
    key(CTRL_KEY('C'));                     // Ctrl-C too
    CHECK_ASKING(6, 7);
    keys("A");
    keys("z");                              // other keys are ignored
    CHECK(ed.replacing == EDITOR_REP_ALL);
    keys("Y");
    text_is("y1 x2 y3 y4 y5");
    CHECK(ed.replacing == EDITOR_REP_NONE && !ed.selecting);
    CHECK_MSG("replaced 4, skipped 1");
    CHECK_EQ(ed.cursor, 13);
    key(CTRL_KEY('Z'));                     // replace-all left nothing to undo
    CHECK_MSG("nothing to undo");
    text_is("y1 x2 y3 y4 y5");
    editor_free(&ed);
}

// The prompts take whole characters only: at 63 bytes a 2-byte character is refused, lead byte
// and all, so neither the search nor the replacement ends in a cut character.
TEST(replace_prompts_keep_whole_characters) {
    char text[128];
    memset(text, 'a', 63);
    strcpy(text + 63, "\xc3\xa9 end");
    open_text(text, 6, 100);
    key(CTRL_KEY('R'));
    keys(text);                             // 63 a's, then é's two bytes refused, then " end"
    CHECK_EQ(ed.prompt.len, 64);            // ... of which one space fits
    CHECK(!memcmp(ed.prompt.text, text, 63) && ed.prompt.text[63] == ' ');
    keys("\r");
    char with[128];
    memset(with, 'b', 63);
    strcpy(with + 63, "\xc3\xa9");
    keys(with);
    CHECK_EQ(ed.prompt.len, 63);            // é doesn't fit after 63 b's
    keys("\r");
    CHECK_MSG("not found");                 // "aaa... " isn't in the text: nothing changed
    text_is(text);
    // At 62 it fits, and the replacement is whole.
    key(KEY_CTRL_HOME);
    key(CTRL_KEY('R'));
    while (ed.prompt.len)
        key(0x7f);
    keys("a\xc3\xa9");
    keys("\r");
    keys(with + 1);                         // 62 b's and é: 64 bytes
    CHECK_EQ(ed.prompt.len, 64);
    keys("\ry");
    char want[256];
    memset(want, 'a', 62);
    memcpy(want + 62, with + 1, 64);
    strcpy(want + 126, " end");
    text_is(want);
    // A byte of a character with no start before it isn't taken either.
    key(CTRL_KEY('R'));
    while (ed.prompt.len)
        key(0x7f);
    keys("\xa9x");
    CHECK(!strcmp(ed.prompt.text, "x"));
    key(CTRL_KEY('C'));
    editor_free(&ed);
}

// Replace-all across the wrap with a length change: the place it stops at moves with the
// replacements before it, so every match comes once. From the start and from the end of the text.
TEST(replace_all_across_the_wrap_and_from_either_end) {
    open_text("ab ab ab ab", 6, 40);
    key(KEY_RIGHT);
    key(KEY_RIGHT);
    key(KEY_RIGHT);
    key(KEY_RIGHT);                         // inside the second "ab": it is left
    replace("ab", "XYZW");
    keys("a");
    CHECK_MSG("replace all 3?");            // the third and the fourth, then the first
    keys("y");
    text_is("XYZW ab XYZW XYZW");
    CHECK_MSG("replaced 3");
    editor_free(&ed);
    open_text("ab ab ab", 6, 40);
    replace("ab", "");                      // from 0: no wrap needed
    keys("ay");
    text_is("  ");
    CHECK_MSG("replaced 3");
    CHECK_EQ(ed.cursor, 2);
    editor_free(&ed);
    open_text("ab ab ab", 6, 40);
    key(KEY_CTRL_END);
    replace("ab", "abab");                  // from the end: all of them after the wrap
    keys("a");
    CHECK_MSG("replace all 3?");
    keys("y");
    text_is("abab abab abab");
    CHECK_MSG("replaced 3");
    CHECK_EQ(ed.cursor, 14);
    editor_free(&ed);
}

TEST(replace_all_over_the_limit_is_refused_whole) {
    open_limited("aaaa", 8);                // a -> bb: 4 more, room for exactly 4
    replace("a", "bb");
    keys("ay");
    text_is("bbbbbbbb");
    CHECK_MSG("replaced 4");
    editor_free(&ed);

    open_limited("aaaa", 7);                // one byte short: nothing replaced
    replace("a", "bb");
    keys("y");                              // the first fits
    keys("a");
    CHECK(ed.replacing == EDITOR_REP_NONE);
    CHECK(!strcmp(ed.prompt.msg, "can't replace all 3: no room past 7 bytes (replaced 1)"));
    text_is("bbaaa");
    editor_free(&ed);

    open_limited("aaaa", 6);                // one at a time, until one doesn't fit
    replace("a", "bb");
    keys("yy");
    text_is("bbbbaa");
    keys("y");
    CHECK(ed.replacing == EDITOR_REP_NONE && !ed.selecting);
    CHECK(!strcmp(ed.prompt.msg, "can't replace: no room past 6 bytes (replaced 2)"));
    text_is("bbbbaa");
    CHECK_EQ(ed.cursor, 4);
    key(CTRL_KEY('Z'));                     // the last one that was made is still undoable
    text_is("bbaaa");
    editor_free(&ed);
}

TEST(undo_and_redo_a_replacement) {
    open_text("red, red, red", 6, 40);
    replace("red", "green");
    keys("yy");
    key(CTRL_KEY('C'));
    text_is("green, green, red");
    key(CTRL_KEY('Z'));                     // only the last replacement
    text_is("green, red, red");
    CHECK_MSG("undid the replacement");
    CHECK_EQ(ed.cursor, 10);
    key(CTRL_KEY('Z'));
    text_is("green, green, red");
    CHECK_MSG("replaced again");
    CHECK_EQ(ed.cursor, 12);
    keys("!");                              // an edit loses it, as for a cut
    key(CTRL_KEY('Z'));
    CHECK_MSG("nothing to undo");
    editor_free(&ed);
    // An empty replacement undone puts the match back.
    open_text("x-y", 6, 40);
    replace("-", "");
    keys("y");
    text_is("xy");
    key(CTRL_KEY('Z'));
    text_is("x-y");
    editor_free(&ed);
}

// Like undo_that_no_longer_fits_is_refused_whole: through keys the room is always there, so the
// guard is checked by hand.
TEST(undo_of_a_replacement_that_no_longer_fits_is_refused_whole) {
    open_limited("abcd", 4);
    replace("abc", "x");
    keys("y");
    text_is("xd");
    strcpy(ed.undo_old, "abcdef");          // as if more had to go back than there is room for
    key(CTRL_KEY('Z'));
    CHECK_MSG("can't undo the replacement: 5 bytes more doesn't fit the editor's 4 bytes");
    text_is("xd");
    CHECK(ed.undo_kind == EDITOR_UNDO_REPLACE && !ed.undo_done);
    editor_free(&ed);
}

TEST_MAIN(
    RUN(clipboard_is_wiped_when_replaced);
    RUN(replace_asks_for_each_match);
    RUN(replace_no_skips_and_ctrl_c_stops);
    RUN(replace_prompts_cancel);
    RUN(replace_offers_the_last_search);
    RUN(replace_with_empty_longer_and_shorter_text);
    RUN(replace_wraps_around_once);
    RUN(replace_adjacent_and_overlapping_matches);
    RUN(replacement_containing_the_search_is_not_searched_again);
    RUN(replace_utf8_and_crlf);
    RUN(replace_all_asks_once_more_and_counts_whats_left);
    RUN(replace_prompts_keep_whole_characters);
    RUN(replace_all_across_the_wrap_and_from_either_end);
    RUN(replace_all_over_the_limit_is_refused_whole);
    RUN(undo_and_redo_a_replacement);
    RUN(undo_of_a_replacement_that_no_longer_fits_is_refused_whole);
    RUN(shift_selects_both_ways_and_copies);
    RUN(mark_selects_with_plain_movement);
    RUN(cut_a_line_or_a_selection_and_paste);
    RUN(typing_ends_the_selection_and_edits_as_usual);
    RUN(paste_over_the_limit_is_refused_whole);
    RUN(copy_over_the_clipboard_cap_is_refused);
    RUN(selections_keep_whole_characters);
    RUN(highlight_follows_horizontal_scrolling);
    RUN(crlf_file_cut_and_paste_keep_crlf);
    RUN(undo_and_redo_a_cut_and_a_paste);
    RUN(undo_is_lost_by_an_edit_or_a_copy);
    RUN(undo_that_no_longer_fits_is_refused_whole);
    RUN(deleting_removes_the_selection_and_undo_brings_it_back);
    RUN(deleting_without_a_selection_takes_one_character);
    RUN(undo_of_a_deletion_outlives_all_but_an_edit);
    RUN(a_deletion_in_a_crlf_text_at_its_limit_is_undone);
    RUN(random_keys_do_what_a_simple_model_does);
    RUN(shows_text_status_and_help);
    RUN(typing_inserts_and_marks_modified);
    RUN(what_a_program_asks);
    RUN(backspace_and_delete);
    RUN(utf8_moves_and_deletes_whole_characters);
    RUN(dangerous_bytes_show_as_question_marks);
    RUN(tabs_expand_to_tab_stops);
    RUN(up_and_down_keep_the_column);
    RUN(scrolls_down_and_up);
    RUN(full_width_row_keeps_its_last_character);
    RUN(long_file_name_shows_its_end);
    RUN(long_file_name_end_starts_on_a_character);
    RUN(long_lines_scroll_sideways);
    RUN(only_changed_rows_are_redrawn);
    RUN(drawing_fits_the_space_given);
    RUN(change_during_a_frame_restarts_it);
    RUN(save_and_quit);
    RUN(ctrl_l_redraws_and_asks_for_size);
    RUN(crlf_files_keep_their_line_ends);
    RUN(word_skip_and_text_start_and_end);
    RUN(find_moves_to_the_next_match);
    RUN(size_limit);
    RUN(open_in_two_steps_with_a_lower_limit);
    RUN(grows_while_typing);
    RUN(log_messages_waiting_show_in_status);
    RUN(wide_characters_take_two_columns);
    RUN(up_and_down_across_wide_characters);
    RUN(wide_character_cut_by_the_right_edge);
    RUN(cursor_on_a_wide_character_at_the_edge_scrolls_it_in);
    RUN(wide_character_cut_by_the_left_edge);
    RUN(scrolling_back_left_shows_the_line_start);
    RUN(combining_marks_go_with_their_letter);
    RUN(combining_mark_with_nothing_to_join_shows_as_question_mark);
    RUN(marks_beyond_the_limit_show_as_question_marks);
    RUN(a_long_run_of_marks_stays_in_bounds);
    RUN(worst_case_rows_fit_the_scratch_of_their_width);
    RUN(worst_case_rows_go_out_in_pieces);
    RUN(a_row_cut_short_by_a_restart_is_sent_again);
    RUN(a_big_terminal_is_used_whole);
    RUN(wide_characters_in_the_status_and_search);
    RUN(a_pass_has_a_share_of_walking_on_a_long_line);
    RUN(scans_and_saves_count_too);
    RUN(up_and_down_aim_for_the_column_after_typing);
    RUN(the_screen_starts_at_a_line_after_the_text_above_changes);
    RUN(a_crlf_text_grows_no_further_than_it_saves);
    RUN(random_edits_of_a_crlf_text_stay_within_the_limit);
    RUN(a_text_past_the_limit_takes_no_more);
    RUN(random_keys_keep_invariants);
)
