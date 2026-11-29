// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/shell/lineedit.c's renderer (docs/design/line-editing.md §2-§4): what it sends is applied
// to a terminal model (tests/vt_model.h, written from xterm's side), and after every edit the
// screen must show the prompt and the line, with the cursor where the next character would go.

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "shell/lineedit.h"

#include "test.h"
#include "vt_model.h"

#define E_ACUTE "\xc3\xa9"
#define KAN     "\xe6\xbc\xa2"          // wide
#define COMB    "\xcc\x81"              // zero width
#define SMILE   "\xf0\x9f\x98\x80"      // 4 bytes, wide

static vt_t vt, ref;
static size_t sent;                     // bytes the renderer sent since the last reset

static void to_vt(void *ctx, lineedit_kind_t kind, const char *s, size_t n) {
    (void)ctx;
    (void)kind;
    sent += n;
    vt_feed(&vt, s, n);
}

typedef struct {
    const char *prompt;
    unsigned pcols;                     // the prompt is ASCII: its length
    unsigned width;
    lineedit_t le;
    unsigned row;                       // the cursor's row, as the renderer last said
} session_t;

// The screen must look like a fresh terminal given the prompt and the line, with the cursor where
// that terminal's is after the prompt and the text before the cursor.
static bool screen_ok(const session_t *s) {
    static char got[8192], want[8192];
    if (vt.broken) {
        fprintf(stderr, "  terminal model broke\n");
        return false;
    }
    vt_init(&ref, s->width);
    vt_feed(&ref, s->prompt, strlen(s->prompt));
    vt_feed(&ref, s->le.text, s->le.cursor);
    unsigned r1, c1, r2, c2;
    vt_cursor(&ref, &r2, &c2);
    vt_feed(&ref, s->le.text + s->le.cursor, s->le.len - s->le.cursor);
    if (!vt_same_screen(&vt, &ref)) {
        vt_text(&vt, got, sizeof(got));
        vt_text(&ref, want, sizeof(want));
        fprintf(stderr, "  screen \"%s\", want \"%s\" (width %u)\n", got, want, s->width);
        return false;
    }
    vt_cursor(&vt, &r1, &c1);
    if (r1 != r2 || c1 != c2 || s->row != r1) {
        fprintf(stderr, "  cursor %u,%u (renderer says row %u), want %u,%u (width %u)\n", r1, c1,
                s->row, r2, c2, s->width);
        return false;
    }
    return true;
}

static void start(session_t *s, const char *prompt, unsigned width) {
    memset(s, 0, sizeof(*s));
    s->prompt = prompt;
    s->pcols = (unsigned)strlen(prompt);
    s->width = width;
    vt_init(&vt, width);
    vt_feed(&vt, prompt, strlen(prompt));
    s->row = lineedit_draw(lineedit_view(&s->le), s->pcols, width, to_vt, NULL);
}

// Apply an edit (already done on s->le, the old state in `before`) to the screen.
static void show(session_t *s, const lineedit_t *before) {
    s->row = lineedit_render(lineedit_view(before), lineedit_view(&s->le), s->pcols, s->width,
                             to_vt, NULL);
}

static bool type(session_t *s, const char *text) {
    lineedit_t before = s->le;
    if (!lineedit_insert(&s->le, text, strlen(text)))
        return false;
    show(s, &before);
    return screen_ok(s);
}

typedef bool (*edit_fn)(lineedit_t *le);

static bool edit(session_t *s, edit_fn fn) {
    lineedit_t before = s->le;
    fn(&s->le);
    show(s, &before);
    return screen_ok(s);
}

TEST(typing_wraps_across_rows) {
    session_t s;
    start(&s, "sos> ", 10);
    CHECK(screen_ok(&s));
    const char *word = "abcdefghijklmnopqrstu";
    for (size_t i = 0; word[i]; i++) {
        char c[2] = {word[i], 0};
        CHECK(type(&s, c));
    }
    CHECK_EQ(s.row, 2);                         // 5 + 21 = 26 columns: rows 0, 1, 2
}

TEST(insert_at_the_start_of_a_wrapped_line) {
    session_t s;
    start(&s, "sos> ", 10);
    CHECK(type(&s, "abcdefghijklmnop"));
    CHECK(edit(&s, lineedit_home));
    CHECK_EQ(s.row, 0);
    CHECK(type(&s, "X"));
    CHECK(edit(&s, lineedit_end));
    CHECK(edit(&s, lineedit_backspace));
    CHECK(edit(&s, lineedit_left));
    CHECK(edit(&s, lineedit_left));
    CHECK(edit(&s, lineedit_delete));
    CHECK(edit(&s, lineedit_kill_to_start));
    CHECK(edit(&s, lineedit_yank));
    CHECK(edit(&s, lineedit_kill_to_end));
}

TEST(line_ending_exactly_at_the_margin) {
    session_t s;
    start(&s, "> ", 8);
    CHECK(type(&s, "abcdef"));                 // 2 + 6 = 8: the cursor on the next row
    CHECK_EQ(s.row, 1);
    CHECK(type(&s, "g"));
    CHECK(edit(&s, lineedit_backspace));
    CHECK(edit(&s, lineedit_backspace));
    CHECK_EQ(s.row, 0);
}

TEST(wide_character_at_the_last_column) {
    session_t s;
    start(&s, "> ", 8);
    CHECK(type(&s, "abcde"));                  // column 7: a wide character won't fit
    CHECK(type(&s, KAN));
    CHECK_EQ(s.row, 1);
    CHECK(edit(&s, lineedit_left));
    CHECK(edit(&s, lineedit_left));
    CHECK(type(&s, SMILE));
    CHECK(edit(&s, lineedit_home));
    CHECK(type(&s, KAN KAN));
    CHECK(edit(&s, lineedit_word_right));
}

TEST(combining_marks_redraw_their_base) {
    session_t s;
    start(&s, "$ ", 12);
    CHECK(type(&s, "cafe"));
    CHECK(type(&s, COMB));
    CHECK(edit(&s, lineedit_left));
    CHECK(edit(&s, lineedit_delete));          // the e and its accent
    CHECK(type(&s, E_ACUTE));
}

TEST(prompt_as_wide_as_the_terminal) {
    session_t s;
    start(&s, "sos> ", 5);
    CHECK(screen_ok(&s));
    CHECK_EQ(s.row, 1);
    CHECK(type(&s, "ab"));
    CHECK(edit(&s, lineedit_home));
}

TEST(erase_and_draw_again) {
    session_t s;
    start(&s, "sos> ", 10);
    CHECK(type(&s, "abcdefghijklmnopqrstuvw"));
    CHECK(edit(&s, lineedit_word_left));
    lineedit_erase(s.row, to_vt, NULL);         // shell_hide_input()
    char empty[8];
    CHECK_EQ(vt_text(&vt, empty, sizeof(empty)), 0);
    unsigned r, c;
    vt_cursor(&vt, &r, &c);
    CHECK_EQ(r, 0);
    CHECK_EQ(c, 0);
    vt_feed(&vt, s.prompt, strlen(s.prompt));   // shell_show_input()
    s.row = lineedit_draw(lineedit_view(&s.le), s.pcols, s.width, to_vt, NULL);
    CHECK(screen_ok(&s));
}

TEST(nothing_sent_without_a_change) {
    session_t s;
    start(&s, "sos> ", 20);
    CHECK(type(&s, "abc"));
    sent = 0;
    CHECK(edit(&s, lineedit_end));              // already there
    CHECK_EQ(sent, 0);
    CHECK(edit(&s, lineedit_left));
    CHECK(sent > 0 && sent <= 4);               // one move, not the line
}

// The bytes the shell sent before it had a cursor: typing at the end sends the characters,
// Backspace at the end "\b \b" per column; scripts and tests rely on them.
TEST(end_of_line_bytes_as_before) {
    session_t s;
    start(&s, "sos> ", 80);
    lineedit_t before = s.le;
    CHECK(lineedit_insert(&s.le, "ls " KAN, 6));
    sent = 0;
    show(&s, &before);
    CHECK(screen_ok(&s));
    CHECK_EQ(sent, 6);                          // the characters only
    before = s.le;
    CHECK(lineedit_backspace(&s.le));           // the wide character: two columns
    sent = 0;
    show(&s, &before);
    CHECK(screen_ok(&s));
    CHECK_EQ(sent, 6);                          // "\b \b" twice
}

// A paste into the middle of a line, applied as one batch: one redraw of the tail.
TEST(paste_mid_line_is_one_redraw) {
    session_t s;
    start(&s, "sos> ", 80);
    char tail[41];
    memset(tail, 't', 40);
    tail[40] = '\0';
    CHECK(type(&s, tail));
    CHECK(edit(&s, lineedit_home));
    lineedit_t before = s.le;
    for (int i = 0; i < 200; i++)               // 200 keys, one batch
        CHECK(lineedit_insert(&s.le, "p", 1));
    sent = 0;
    show(&s, &before);
    CHECK(screen_ok(&s));
    CHECK(sent <= 240 + 32);                    // the 240 columns from the change, plus moves
}

// Random edits at many widths and prompt lengths; every step checked against the model.
static unsigned long rng = 12345;
static unsigned rnd(unsigned n) {
    rng = rng * 6364136223846793005ul + 1442695040888963407ul;
    return (unsigned)((rng >> 33) % n);
}

TEST(random_edits_match_the_terminal) {
    static const char *const chars[] = {"a", "b", " ", "/", ".", E_ACUTE, KAN, COMB, SMILE};
    static const unsigned widths[] = {4, 5, 7, 10, 13, 20, 80};
    static char prompt[200];
    for (int run = 0; run < 60; run++) {
        unsigned width = widths[rnd(sizeof(widths) / sizeof(widths[0]))];
        unsigned plen = rnd(width * 2);
        memset(prompt, '>', plen);
        prompt[plen] = '\0';
        session_t s;
        start(&s, prompt, width);
        for (int step = 0; step < 120; step++) {
            lineedit_t before = s.le;
            switch (rnd(12)) {
            case 0: case 1: case 2: case 3: {
                const char *c = chars[rnd(sizeof(chars) / sizeof(chars[0]))];
                lineedit_insert(&s.le, c, strlen(c));
                break;
            }
            case 4:  lineedit_left(&s.le); break;
            case 5:  lineedit_right(&s.le); break;
            case 6:  lineedit_backspace(&s.le); break;
            case 7:  lineedit_delete(&s.le); break;
            case 8:  rnd(2) ? lineedit_home(&s.le) : lineedit_end(&s.le); break;
            case 9:  rnd(2) ? lineedit_kill_word_back(&s.le) : lineedit_kill_to_end(&s.le); break;
            case 10: lineedit_yank(&s.le); break;
            default: rnd(2) ? lineedit_word_left(&s.le) : lineedit_word_right(&s.le); break;
            }
            show(&s, &before);
            if (!screen_ok(&s)) {
                CHECK(false);
                fprintf(stderr, "  run %d step %d, prompt %u, width %u\n", run, step, plen, width);
                return;
            }
        }
    }
}

int main(void) {
    RUN(typing_wraps_across_rows);
    RUN(insert_at_the_start_of_a_wrapped_line);
    RUN(line_ending_exactly_at_the_margin);
    RUN(wide_character_at_the_last_column);
    RUN(combining_marks_redraw_their_base);
    RUN(prompt_as_wide_as_the_terminal);
    RUN(erase_and_draw_again);
    RUN(nothing_sent_without_a_change);
    RUN(end_of_line_bytes_as_before);
    RUN(paste_mid_line_is_one_redraw);
    RUN(random_edits_match_the_terminal);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
