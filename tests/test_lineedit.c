// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/shell/lineedit.c: the shell's input line as an edit buffer (docs/design/line-editing.md
// §2, #355). States are written as strings with '|' for the cursor: "fetch ht|tps".

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "shell/lineedit.h"

#include "test.h"

// A buffer from "text with | at the cursor" (no '|' means the cursor at the end).
static lineedit_t at(const char *s) {
    lineedit_t le;
    memset(&le, 0, sizeof(le));
    const char *bar = strchr(s, '|');
    size_t n = strlen(s);
    if (bar) {
        size_t pre = (size_t)(bar - s);
        memcpy(le.text, s, pre);
        memcpy(le.text + pre, bar + 1, n - pre - 1);
        le.len = n - 1;
        le.cursor = pre;
    } else {
        memcpy(le.text, s, n);
        le.len = le.cursor = n;
    }
    return le;
}

// The state as "text with | at the cursor".
static const char *show(const lineedit_t *le) {
    static char out[LINEEDIT_MAX + 2];
    memcpy(out, le->text, le->cursor);
    out[le->cursor] = '|';
    memcpy(out + le->cursor + 1, le->text + le->cursor, le->len - le->cursor);
    out[le->len + 1] = '\0';
    return out;
}

static bool is(const lineedit_t *le, const char *want) {
    const char *got = show(le);
    if (strcmp(got, want) != 0) {
        fprintf(stderr, "  got \"%s\", want \"%s\"\n", got, want);
        return false;
    }
    return true;
}

static bool kill_is(const lineedit_t *le, const char *want) {
    return le->kill_len == strlen(want) && memcmp(le->kill, want, le->kill_len) == 0;
}

// Two-byte é, three-byte 漢 (wide), combining acute (U+0301, zero width).
#define E_ACUTE "\xc3\xa9"
#define KAN     "\xe6\xbc\xa2"
#define COMB    "\xcc\x81"

TEST(insert_at_cursor) {
    lineedit_t le = at("ac|");
    CHECK(lineedit_left(&le));
    CHECK(lineedit_insert(&le, "b", 1));
    CHECK(is(&le, "ab|c"));
    CHECK(lineedit_insert(&le, KAN, 3));
    CHECK(is(&le, "ab" KAN "|c"));
}

TEST(insert_refuses_what_does_not_fit) {
    lineedit_t le = at("");
    char big[LINEEDIT_MAX];
    memset(big, 'x', sizeof(big));
    CHECK(lineedit_insert(&le, big, LINEEDIT_MAX - 1));
    CHECK(!lineedit_insert(&le, KAN, 3));       // 2 bytes left: the whole character or nothing
    CHECK_EQ(le.len, LINEEDIT_MAX - 1);
    CHECK(lineedit_insert(&le, "y", 1));
    CHECK(!lineedit_insert(&le, "z", 1));
    CHECK_EQ(le.len, LINEEDIT_MAX);
}

// What didn't fit was typed and is gone: the line is marked lost (Enter refuses it, #1067), until
// it is cleared, replaced with a text that fits, or emptied by deleting. A yank that doesn't fit
// loses nothing (the kill buffer still has it), and neither does a zero-width character refused
// at the start.
TEST(lost_marks_a_line_that_lost_bytes) {
    lineedit_t le = at("");
    char big[LINEEDIT_MAX + 10];
    memset(big, 'x', sizeof(big));
    CHECK(lineedit_insert(&le, big, LINEEDIT_MAX - 1));
    CHECK(!le.lost);
    CHECK(!lineedit_insert(&le, KAN, 3));
    CHECK(le.lost);
    CHECK(lineedit_insert(&le, "y", 1));            // a smaller one still fits: still lost
    CHECK(le.lost);
    lineedit_clear(&le);
    CHECK(!le.lost);
    // Emptied by deleting.
    CHECK(lineedit_insert(&le, big, LINEEDIT_MAX));
    CHECK(!lineedit_insert(&le, "z", 1));
    CHECK(le.lost);
    CHECK(lineedit_kill_to_start(&le));
    CHECK(!le.lost);
    // Not emptied: still lost.
    CHECK(lineedit_insert(&le, big, LINEEDIT_MAX));
    CHECK(!lineedit_insert(&le, "z", 1));
    CHECK(lineedit_backspace(&le));
    CHECK(le.lost);
    // lineedit_set(): cut marks it, a text that fits doesn't.
    lineedit_set(&le, big, LINEEDIT_MAX + 1);
    CHECK_EQ(le.len, LINEEDIT_MAX);
    CHECK(le.lost);
    lineedit_set(&le, big, LINEEDIT_MAX);
    CHECK(!le.lost);
    // A yank that doesn't fit.
    lineedit_set(&le, "ab", 2);
    CHECK(lineedit_kill_word_back(&le));
    CHECK(lineedit_insert(&le, big, LINEEDIT_MAX - 1));
    CHECK(!lineedit_yank(&le));
    CHECK(!le.lost);
    // A zero-width character alone at the start.
    lineedit_clear(&le);
    CHECK(!lineedit_insert(&le, COMB, 2));
    CHECK(!le.lost);
}

TEST(moves_stop_at_the_ends) {
    lineedit_t le = at("|ab");
    CHECK(!lineedit_left(&le));
    CHECK(!lineedit_home(&le));
    CHECK(lineedit_end(&le));
    CHECK(is(&le, "ab|"));
    CHECK(!lineedit_right(&le));
    CHECK(!lineedit_end(&le));
    CHECK(lineedit_home(&le));
    CHECK(is(&le, "|ab"));
}

TEST(moves_by_whole_characters) {
    lineedit_t le = at("a" E_ACUTE KAN "b|");
    CHECK(lineedit_left(&le));
    CHECK(is(&le, "a" E_ACUTE KAN "|b"));
    CHECK(lineedit_left(&le));
    CHECK(is(&le, "a" E_ACUTE "|" KAN "b"));
    CHECK(lineedit_left(&le));
    CHECK(is(&le, "a|" E_ACUTE KAN "b"));
    CHECK(lineedit_right(&le));
    CHECK(lineedit_right(&le));
    CHECK(is(&le, "a" E_ACUTE KAN "|b"));
}

TEST(combining_marks_go_with_their_base) {
    lineedit_t le = at("xe" COMB "y|");
    CHECK(lineedit_left(&le));
    CHECK(lineedit_left(&le));                  // over "e" and its accent together
    CHECK(is(&le, "x|e" COMB "y"));
    CHECK(lineedit_right(&le));
    CHECK(is(&le, "xe" COMB "|y"));
    CHECK(lineedit_backspace(&le));             // the whole visible character
    CHECK(is(&le, "x|y"));
    le = at("x|e" COMB "y");
    CHECK(lineedit_delete(&le));
    CHECK(is(&le, "x|y"));
}

// The line never starts with a zero-width character: on a terminal it would join the prompt
// (test_lineedit_render; fuzz_lineedit first found the cursor left inside such a start).
TEST(no_zero_width_character_first) {
    lineedit_t le = at("|x");
    CHECK(!lineedit_insert(&le, COMB, 2));
    CHECK(is(&le, "|x"));
    CHECK(lineedit_insert(&le, COMB "a", 3));     // the leading mark alone is left out
    CHECK(is(&le, "a|x"));
    CHECK(lineedit_insert(&le, COMB, 2));         // after a base: fine
    CHECK(is(&le, "a" COMB "|x"));
    lineedit_set(&le, COMB COMB "ls", 6);
    CHECK(is(&le, "ls|"));
}

TEST(backspace_and_delete) {
    lineedit_t le = at("ab|cd");
    CHECK(lineedit_backspace(&le));
    CHECK(is(&le, "a|cd"));
    CHECK(lineedit_delete(&le));
    CHECK(is(&le, "a|d"));
    le = at("|ab");
    CHECK(!lineedit_backspace(&le));
    le = at("ab|");
    CHECK(!lineedit_delete(&le));
    le = at("a" KAN "|b");
    CHECK(lineedit_backspace(&le));
    CHECK(is(&le, "a|b"));
    CHECK_EQ(le.text[le.len], 0);               // the freed bytes are zeroed
}

TEST(words_alt_keys_stop_at_punctuation) {
    lineedit_t le = at("fetch https://a.b/c|");
    CHECK(lineedit_word_left(&le));
    CHECK(is(&le, "fetch https://a.b/|c"));
    CHECK(lineedit_word_left(&le));
    CHECK(is(&le, "fetch https://a.|b/c"));
    CHECK(lineedit_word_left(&le));
    CHECK(lineedit_word_left(&le));
    CHECK(is(&le, "fetch |https://a.b/c"));
    CHECK(lineedit_word_left(&le));
    CHECK(is(&le, "|fetch https://a.b/c"));
    CHECK(!lineedit_word_left(&le));
    CHECK(lineedit_word_right(&le));
    CHECK(is(&le, "fetch| https://a.b/c"));
    CHECK(lineedit_word_right(&le));
    CHECK(is(&le, "fetch https|://a.b/c"));
}

TEST(non_ascii_counts_as_word) {
    lineedit_t le = at("cd /Mj" E_ACUTE "lnir|");
    CHECK(lineedit_word_left(&le));
    CHECK(is(&le, "cd /|Mj" E_ACUTE "lnir"));
}

TEST(ctrl_w_takes_a_path_whole) {
    lineedit_t le = at("cp /var/log/sos.log /tmp/x  |");
    CHECK(lineedit_kill_word_back_ws(&le));
    CHECK(is(&le, "cp /var/log/sos.log |"));
    CHECK(kill_is(&le, "/tmp/x  "));
    CHECK(lineedit_kill_word_back_ws(&le));
    CHECK(is(&le, "cp |"));
    CHECK(kill_is(&le, "/var/log/sos.log "));   // replaces, doesn't append
}

TEST(alt_backspace_and_alt_d) {
    lineedit_t le = at("fetch https://a.b/c|");
    CHECK(lineedit_kill_word_back(&le));
    CHECK(is(&le, "fetch https://a.b/|"));
    CHECK(kill_is(&le, "c"));
    le = at("fetch |https://a.b/c");
    CHECK(lineedit_kill_word_forward(&le));
    CHECK(is(&le, "fetch |://a.b/c"));
    CHECK(kill_is(&le, "https"));
    le = at("ab|  ");
    CHECK(lineedit_kill_word_forward(&le));     // only non-word characters left: they go
    CHECK(is(&le, "ab|"));
}

TEST(ctrl_u_and_ctrl_k) {
    lineedit_t le = at("tar xf |a.tar");
    CHECK(lineedit_kill_to_start(&le));
    CHECK(is(&le, "|a.tar"));
    CHECK(kill_is(&le, "tar xf "));
    le = at("tar xf |a.tar");
    CHECK(lineedit_kill_to_end(&le));
    CHECK(is(&le, "tar xf |"));
    CHECK(kill_is(&le, "a.tar"));
}

TEST(empty_kill_keeps_the_buffer) {
    lineedit_t le = at("ab|");
    CHECK(lineedit_kill_word_back(&le));
    CHECK(kill_is(&le, "ab"));
    CHECK(!lineedit_kill_to_start(&le));        // nothing before the cursor
    CHECK(!lineedit_kill_to_end(&le));
    CHECK(kill_is(&le, "ab"));
}

TEST(yank_inserts_the_kill_buffer) {
    lineedit_t le = at("one two|");
    CHECK(lineedit_kill_word_back_ws(&le));
    CHECK(lineedit_home(&le));
    CHECK(lineedit_yank(&le));
    CHECK(is(&le, "two|one "));
    CHECK(lineedit_yank(&le));                  // again: the buffer is kept
    CHECK(is(&le, "twotwo|one "));
    le = at("x|");
    CHECK(!lineedit_yank(&le));                 // empty
}

TEST(a_limit_of_its_own) {
    lineedit_t le = at("");
    lineedit_limit(&le, 8);
    CHECK(lineedit_insert(&le, "1234567", 7));
    CHECK(!lineedit_insert(&le, KAN, 3));
    CHECK(le.lost);
    CHECK(lineedit_insert(&le, "8", 1));
    CHECK(!lineedit_insert(&le, "9", 1));
    lineedit_clear(&le);                            // it stays with the line
    lineedit_set(&le, "1234567" KAN, 10);
    CHECK(is(&le, "1234567|"));
    CHECK(le.lost);
    lineedit_wipe(&le);
    CHECK(!lineedit_insert(&le, "123456789", 9));
    CHECK(lineedit_insert(&le, "12345678", 8));
    // Lowered below what is there: that stays, and nothing more goes in.
    lineedit_limit(&le, 4);
    CHECK_EQ(le.len, 8);
    CHECK(!lineedit_insert(&le, "x", 1));
    CHECK(lineedit_kill_to_start(&le));
    CHECK(!lineedit_yank(&le));
    CHECK(lineedit_insert(&le, "1234", 4));
    // Never more than there is room for; 0 is all of it.
    static const size_t all[] = { LINEEDIT_MAX + 1, (size_t)-1, 0 };
    char big[LINEEDIT_MAX + 1];
    memset(big, 'x', sizeof(big));
    for (size_t i = 0; i < sizeof(all) / sizeof(*all); i++) {
        lineedit_limit(&le, all[i]);
        lineedit_clear(&le);
        CHECK(!lineedit_insert(&le, big, LINEEDIT_MAX + 1));
        CHECK(lineedit_insert(&le, big, LINEEDIT_MAX));
    }
}

TEST(yank_refuses_what_does_not_fit) {
    lineedit_t le = at("");
    char big[LINEEDIT_MAX];
    memset(big, 'x', sizeof(big));
    CHECK(lineedit_insert(&le, big, 10));
    CHECK(lineedit_kill_to_start(&le));
    CHECK(lineedit_insert(&le, big, LINEEDIT_MAX - 5));
    CHECK(!lineedit_yank(&le));
    CHECK_EQ(le.len, LINEEDIT_MAX - 5);
}

TEST(set_puts_the_cursor_at_the_end) {
    lineedit_t le = at("old|");
    lineedit_set(&le, "ls /man", 7);
    CHECK(is(&le, "ls /man|"));
    char big[LINEEDIT_MAX + 3];
    memset(big, 'x', sizeof(big));
    memcpy(big + LINEEDIT_MAX - 1, KAN, 3);     // a character across the limit is left out
    lineedit_set(&le, big, sizeof(big));
    CHECK_EQ(le.len, LINEEDIT_MAX - 1);
}

TEST(wipes) {
    lineedit_t le = at("secret pass|");
    CHECK(lineedit_kill_word_back(&le));
    lineedit_wipe_kill(&le);
    CHECK_EQ(le.kill_len, 0);
    for (size_t i = 0; i < sizeof(le.kill); i++)
        CHECK_EQ(le.kill[i], 0);
    lineedit_wipe(&le);
    CHECK_EQ(le.len, 0);
    CHECK_EQ(le.cursor, 0);
    for (size_t i = 0; i < sizeof(le.text); i++)
        CHECK_EQ(le.text[i], 0);
}

TEST(columns_count_wide_and_zero_width) {
    lineedit_t le = at("a" KAN "e" COMB "b|");
    CHECK_EQ(lineedit_columns(&le, 0, le.len), 5);  // 1 + 2 + 1 + 0 + 1
    CHECK_EQ(lineedit_columns(&le, 1, 4), 2);
}

// Ctrl-T (docs/design/line-editing-2.md §3), as bash's transpose-chars.
TEST(transpose_in_the_middle_and_at_the_end) {
    lineedit_t le = at("abc|d");
    CHECK(lineedit_transpose(&le));             // c and d swap, the cursor after both
    CHECK(is(&le, "abdc|"));
    CHECK(lineedit_transpose(&le));             // at the end: the two before the cursor
    CHECK(is(&le, "abcd|"));
    le = at("a|bcd");
    CHECK(lineedit_transpose(&le));
    CHECK(is(&le, "ba|cd"));
    le = at("ab|");
    CHECK(lineedit_transpose(&le));
    CHECK(is(&le, "ba|"));
}

// lineedit_set() says how many bytes it left out at the start (#495): a position in the text is
// that much less in the line.
TEST(set_returns_the_marks_it_left_out) {
    lineedit_t le;
    memset(&le, 0, sizeof(le));
    CHECK_EQ(lineedit_set(&le, "\xcc\x81" "ab", 4), 2);
    CHECK(!strcmp(show(&le), "ab|"));
    CHECK_EQ(lineedit_set(&le, "ab", 2), 0);
    CHECK_EQ(lineedit_set(&le, "\xcc\x81\xcc\x82", 4), 4);     // nothing but marks
    CHECK(!strcmp(show(&le), "|"));
    CHECK_EQ(lineedit_lead_skip("\xcc\x81x", 3), 2);
    CHECK_EQ(lineedit_lead_skip("x\xcc\x81", 3), 0);
}

// A cursor from outside is clamped to the end and to a character's start: every edit takes
// len - cursor as a size (#495).
TEST(set_cursor_clamps) {
    lineedit_t le = at("ab");
    lineedit_set_cursor(&le, 5);
    CHECK(!strcmp(show(&le), "ab|"));
    lineedit_set_cursor(&le, 1);
    CHECK(!strcmp(show(&le), "a|b"));
    le = at("a\xc3\xa9" "b");                      // "aéb": 1 is é's start, 2 its middle
    lineedit_set_cursor(&le, 2);
    CHECK_EQ(le.cursor, 1);
    lineedit_set_cursor(&le, 3);
    CHECK_EQ(le.cursor, 3);
    lineedit_set_cursor(&le, 0);
    CHECK_EQ(le.cursor, 0);
}

TEST(transpose_does_nothing_at_the_start_or_with_one_character) {
    lineedit_t le = at("|abc");
    CHECK(!lineedit_transpose(&le));
    CHECK(is(&le, "|abc"));
    le = at("a|");
    CHECK(!lineedit_transpose(&le));
    CHECK(is(&le, "a|"));
    le = at("|");
    CHECK(!lineedit_transpose(&le));
    le = at(KAN "|");
    CHECK(!lineedit_transpose(&le));            // one character of 3 bytes
}

TEST(transpose_moves_whole_characters) {
    lineedit_t le = at("x" E_ACUTE "|" KAN "y");
    CHECK(lineedit_transpose(&le));             // 2 and 3 bytes, the wide one included
    CHECK(is(&le, "x" KAN E_ACUTE "|y"));
    le = at("e" COMB "z|");
    CHECK(lineedit_transpose(&le));             // the accent goes with its e
    CHECK(is(&le, "ze" COMB "|"));
    le = at("\xf0\x9f\x98\x80" "a|");           // 4 bytes
    CHECK(lineedit_transpose(&le));
    CHECK(is(&le, "a" "\xf0\x9f\x98\x80" "|"));
}

TEST(transpose_keeps_the_kill_buffer) {
    lineedit_t le = at("one two|");
    CHECK(lineedit_kill_word_back_ws(&le));
    CHECK(lineedit_transpose(&le));
    CHECK(is(&le, "on e|"));
    CHECK(kill_is(&le, "two"));
}

int main(void) {
    RUN(insert_at_cursor);
    RUN(insert_refuses_what_does_not_fit);
    RUN(lost_marks_a_line_that_lost_bytes);
    RUN(a_limit_of_its_own);
    RUN(moves_stop_at_the_ends);
    RUN(moves_by_whole_characters);
    RUN(combining_marks_go_with_their_base);
    RUN(no_zero_width_character_first);
    RUN(backspace_and_delete);
    RUN(words_alt_keys_stop_at_punctuation);
    RUN(non_ascii_counts_as_word);
    RUN(ctrl_w_takes_a_path_whole);
    RUN(alt_backspace_and_alt_d);
    RUN(ctrl_u_and_ctrl_k);
    RUN(empty_kill_keeps_the_buffer);
    RUN(yank_inserts_the_kill_buffer);
    RUN(yank_refuses_what_does_not_fit);
    RUN(set_puts_the_cursor_at_the_end);
    RUN(wipes);
    RUN(columns_count_wide_and_zero_width);
    RUN(transpose_in_the_middle_and_at_the_end);
    RUN(transpose_does_nothing_at_the_start_or_with_one_character);
    RUN(transpose_moves_whole_characters);
    RUN(transpose_keeps_the_kill_buffer);
    RUN(set_returns_the_marks_it_left_out);
    RUN(set_cursor_clamps);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
