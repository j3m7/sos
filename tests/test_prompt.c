// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/edit/prompt.c, the bottom line of a full-screen view (#964): a text prompt,
// a choice, a message. Keys in, the row and the cursor's column out (through screen.c's layout).

#include <stdio.h>
#include <string.h>

#include "edit/prompt.h"
#include "edit/screen.h"
#include "rowscratch.h"
#include "shell/keys.h"
#include "test.h"

#define CTRL(c) ((c) & 0x1f)
#define E_ACUTE "\xc3\xa9"              // 2 bytes, 1 column
#define HAN     "\xe6\xbc\xa2"          // 3 bytes, 2 columns
#define GRIN    "\xf0\x9f\x98\x80"      // 4 bytes, 2 columns

static prompt_t p;

// Type the bytes of `s`; every key must be taken as typing.
static void type(const char *s) {
    for (; *s; s++)
        CHECK_EQ(prompt_key(&p, (unsigned char)*s), PROMPT_TYPING);
}

// The row, rendered into a block of exactly the bytes a screen that wide may use (rowscratch.h).
static const char *row(size_t cols) {
    static char out[SCREEN_ROW_BYTES + 1];
    TIGHT_ROW(out, cols, prompt_row(&p, tight, 0, cols));
    return out;
}

// --- text prompts --------------------------------------------------------------------------------

TEST(typing_then_enter_gives_the_text) {
    prompt_init(&p);
    CHECK(!prompt_open(&p));
    prompt_ask(&p, "Search: ", NULL, PROMPT_TEXT_MAX, CTRL('F'));
    CHECK(prompt_open(&p));
    type("abc");
    CHECK(!strcmp(prompt_text(&p), "abc"));
    CHECK_EQ(prompt_key(&p, '\r'), PROMPT_ENTER);
    CHECK(!prompt_open(&p));
    CHECK(!strcmp(prompt_text(&p), "abc"));     // the answer stays
    CHECK_EQ(p.len, 3u);
}

TEST(an_empty_enter_is_an_answer_too) {
    prompt_init(&p);
    prompt_ask(&p, "With: ", "", PROMPT_TEXT_MAX, 0);
    CHECK_EQ(prompt_key(&p, '\r'), PROMPT_ENTER);
    CHECK_EQ(p.len, 0u);
}

TEST(backspace_takes_a_whole_character) {
    prompt_init(&p);
    prompt_ask(&p, "Search: ", NULL, PROMPT_TEXT_MAX, 0);
    type("a" E_ACUTE HAN GRIN);
    CHECK_EQ(p.len, 10u);
    CHECK_EQ(prompt_key(&p, 0x7f), PROMPT_TYPING);
    CHECK(!strcmp(p.text, "a" E_ACUTE HAN));
    CHECK_EQ(prompt_key(&p, '\b'), PROMPT_TYPING);
    CHECK(!strcmp(p.text, "a" E_ACUTE));
    prompt_key(&p, 0x7f);
    CHECK(!strcmp(p.text, "a"));
    prompt_key(&p, 0x7f);
    prompt_key(&p, 0x7f);                       // on an empty prompt: nothing, still open
    CHECK_EQ(p.len, 0u);
    CHECK(prompt_open(&p));
}

// A character that doesn't fit whole is refused, its later bytes too: a full prompt never ends in
// half a character.
TEST(only_whole_characters_at_the_cap) {
    prompt_init(&p);
    prompt_ask(&p, "Search: ", NULL, 4, 0);
    type("ab" E_ACUTE);                         // 4 bytes: full
    CHECK_EQ(p.len, 4u);
    type("c");                                  // refused
    type(E_ACUTE);
    CHECK(!strcmp(p.text, "ab" E_ACUTE));
    prompt_key(&p, 0x7f);
    type(GRIN);                                 // 4 bytes into the 2 left: none of it
    CHECK(!strcmp(p.text, "ab"));
    type(E_ACUTE);                              // 2 bytes: fits
    CHECK(!strcmp(p.text, "ab" E_ACUTE));
}

TEST(the_cap_is_at_most_the_buffer) {
    prompt_init(&p);
    prompt_ask(&p, "Search: ", NULL, 1000, 0);
    for (int i = 0; i < 200; i++)
        prompt_key(&p, 'x');
    CHECK_EQ(p.len, (size_t)PROMPT_TEXT_MAX);
    CHECK_EQ(strlen(p.text), (size_t)PROMPT_TEXT_MAX);
}

// A byte of a character goes in only after its start.
TEST(a_stray_continuation_byte_is_refused) {
    prompt_init(&p);
    prompt_ask(&p, "Search: ", NULL, PROMPT_TEXT_MAX, 0);
    prompt_key(&p, 0xa9);
    CHECK_EQ(p.len, 0u);
    type("a");
    prompt_key(&p, 0xa9);
    CHECK_EQ(p.len, 1u);
    type(E_ACUTE);
    prompt_key(&p, 0xa9);                       // one too many for this character
    CHECK(!strcmp(p.text, "a" E_ACUTE));
}

TEST(controls_and_key_codes_are_not_text) {
    prompt_init(&p);
    prompt_ask(&p, "Search: ", NULL, PROMPT_TEXT_MAX, 0);
    CHECK_EQ(prompt_key(&p, CTRL('A')), PROMPT_TYPING);
    CHECK_EQ(prompt_key(&p, '\t'), PROMPT_TYPING);
    CHECK_EQ(prompt_key(&p, KEY_UP), PROMPT_TYPING);
    CHECK_EQ(prompt_key(&p, KEY_RESIZED), PROMPT_TYPING);
    CHECK_EQ(p.len, 0u);
    CHECK(prompt_open(&p));
}

TEST(a_prefill_is_the_text_to_start_from) {
    prompt_init(&p);
    prompt_ask(&p, "Replace: ", "old", PROMPT_TEXT_MAX, CTRL('R'));
    CHECK(!strcmp(p.text, "old"));
    CHECK_EQ(p.len, 3u);
    type("er");
    CHECK_EQ(prompt_key(&p, '\r'), PROMPT_ENTER);
    CHECK(!strcmp(prompt_text(&p), "older"));
    // Longer than the cap: cut on a character's boundary.
    prompt_ask(&p, "Replace: ", "ab" HAN, 4, 0);
    CHECK(!strcmp(p.text, "ab"));
    // A new prompt starts empty.
    prompt_ask(&p, "With: ", NULL, PROMPT_TEXT_MAX, 0);
    CHECK_EQ(p.len, 0u);
    CHECK_EQ(p.text[0], '\0');
}

TEST(each_cancel_key_closes_a_text_prompt) {
    const int keys[] = {CTRL('C'), CTRL('G'), CTRL('Q'), CTRL('F')};
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        prompt_init(&p);
        prompt_ask(&p, "Search: ", NULL, PROMPT_TEXT_MAX, CTRL('F'));
        type("x");
        CHECK_EQ(prompt_key(&p, keys[i]), PROMPT_CANCEL);
        CHECK(!prompt_open(&p));
    }
    // The opening key cancels only its own prompt.
    prompt_init(&p);
    prompt_ask(&p, "Replace: ", NULL, PROMPT_TEXT_MAX, CTRL('R'));
    CHECK_EQ(prompt_key(&p, CTRL('F')), PROMPT_TYPING);
    CHECK_EQ(prompt_key(&p, CTRL('R')), PROMPT_CANCEL);
    // With no key of its own, key 0 isn't one.
    prompt_ask(&p, "Search: ", NULL, PROMPT_TEXT_MAX, 0);
    CHECK_EQ(prompt_key(&p, 0), PROMPT_TYPING);
    CHECK(prompt_open(&p));
}

// --- choices -------------------------------------------------------------------------------------

TEST(a_choice_takes_its_letters_in_either_case) {
    prompt_init(&p);
    prompt_choose(&p, "replace? Y yes, N no, A all, Ctrl-C stop", "yna");
    CHECK(prompt_open(&p));
    CHECK(!strcmp(row(80), "replace? Y yes, N no, A all, Ctrl-C stop"));
    CHECK_EQ(prompt_key(&p, 'N'), PROMPT_CHOSE);
    CHECK_EQ(prompt_choice(&p), 'n');
    CHECK(!prompt_open(&p));
    prompt_choose(&p, "again?", "yna");
    CHECK_EQ(prompt_key(&p, 'a'), PROMPT_CHOSE);
    CHECK_EQ(prompt_choice(&p), 'a');
}

TEST(other_keys_leave_a_choice_open) {
    prompt_init(&p);
    prompt_choose(&p, "delete 3 messages? Y/N", "yn");
    const int keys[] = {'x', 'a', ' ', '\r', 0x7f, KEY_DOWN, 0xc3, CTRL('L'), 0};
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
        CHECK_EQ(prompt_key(&p, keys[i]), PROMPT_TYPING);
    CHECK(prompt_open(&p));
    CHECK(!strcmp(row(80), "delete 3 messages? Y/N"));  // the question stays
    CHECK_EQ(prompt_key(&p, 'y'), PROMPT_CHOSE);
}

TEST(each_cancel_key_closes_a_choice) {
    const int keys[] = {CTRL('C'), CTRL('G'), CTRL('Q')};
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        prompt_init(&p);
        prompt_choose(&p, "sure? Y/N", "yn");
        CHECK_EQ(prompt_key(&p, keys[i]), PROMPT_CANCEL);
        CHECK(!prompt_open(&p));
        CHECK_EQ(prompt_choice(&p), 0);
    }
}

// --- messages ------------------------------------------------------------------------------------

TEST(a_message_lasts_until_the_next_key) {
    prompt_init(&p);
    CHECK(!prompt_shown(&p));
    prompt_message(&p, "not found");
    CHECK(prompt_shown(&p));
    CHECK(!strcmp(row(80), "not found"));
    CHECK_EQ(prompt_key(&p, 'j'), PROMPT_NOT_MINE);     // the view's key
    CHECK(!prompt_shown(&p));
    CHECK(!strcmp(row(80), ""));
    prompt_message(&p, "saved");
    prompt_message(&p, "");                             // cleared by hand
    CHECK(!prompt_shown(&p));
}

TEST(progress_stays_over_keys) {
    prompt_init(&p);
    prompt_progress(&p, "syncing: 12 of 480");
    CHECK_EQ(prompt_key(&p, 'j'), PROMPT_NOT_MINE);
    CHECK(!strcmp(row(80), "syncing: 12 of 480"));
    prompt_progress(&p, "syncing: 13 of 480");
    CHECK(!strcmp(row(80), "syncing: 13 of 480"));
    prompt_message(&p, "synced");                       // a message takes its place, and goes
    prompt_key(&p, 'j');
    CHECK(!prompt_shown(&p));
    prompt_progress(&p, "again");
    prompt_progress(&p, "");                            // or it is cleared
    CHECK(!prompt_shown(&p));
    prompt_key(&p, 'j');
    CHECK(!p.keep);
}

TEST(a_long_message_is_cut_on_a_character) {
    char long_msg[400];
    size_t n = 0;
    for (int i = 0; i < 100; i++)
        n += (size_t)snprintf(long_msg + n, sizeof(long_msg) - n, "%s", HAN);
    prompt_init(&p);
    prompt_message(&p, long_msg);
    CHECK_EQ(strlen(p.msg), 126u);                      // 42 characters of 127 bytes' room
    CHECK_EQ(strlen(p.msg) % 3, 0u);
}

// A message that arrives while a text prompt is open shows once the prompt closes.
TEST(a_message_waits_under_a_text_prompt) {
    prompt_init(&p);
    prompt_ask(&p, "Search: ", NULL, PROMPT_TEXT_MAX, 0);
    prompt_message(&p, "can't open another view: too many open");
    CHECK(!strcmp(row(80), "Search: "));
    type("x");
    CHECK_EQ(prompt_key(&p, CTRL('C')), PROMPT_CANCEL);
    CHECK(!strcmp(row(80), "can't open another view: too many open"));
}

TEST(close_leaves_the_question_without_an_answer) {
    prompt_init(&p);
    prompt_ask(&p, "Search: ", NULL, PROMPT_TEXT_MAX, 0);
    prompt_close(&p);
    CHECK(!prompt_open(&p));
    CHECK_EQ(prompt_key(&p, 'x'), PROMPT_NOT_MINE);
}

// --- drawing -------------------------------------------------------------------------------------

TEST(a_text_prompt_draws_its_label_and_text) {
    int col = 0;
    prompt_init(&p);
    CHECK(!prompt_cursor(&p, 80, &col));                // nothing open: the view's cursor
    prompt_ask(&p, "Search: ", NULL, PROMPT_TEXT_MAX, 0);
    CHECK(prompt_shown(&p));
    CHECK(!strcmp(row(80), "Search: "));
    CHECK(prompt_cursor(&p, 80, &col));
    CHECK_EQ(col, 9);
    type("ab");
    CHECK(!strcmp(row(80), "Search: ab"));
    prompt_cursor(&p, 80, &col);
    CHECK_EQ(col, 11);
    // Appended after what the row already holds.
    char out[SCREEN_ROW_BYTES] = "XY";
    size_t n = prompt_row(&p, out, 2, 80);
    out[n] = '\0';
    CHECK(!strcmp(out, "XYSearch: ab"));
}

TEST(wide_characters_count_their_columns) {
    int col = 0;
    prompt_init(&p);
    prompt_ask(&p, "Search: ", NULL, PROMPT_TEXT_MAX, 0);
    type("a" E_ACUTE HAN GRIN);                         // 1 + 1 + 2 + 2 columns
    CHECK(!strcmp(row(80), "Search: a" E_ACUTE HAN GRIN));
    prompt_cursor(&p, 80, &col);
    CHECK_EQ(col, 8 + 6 + 1);
}

TEST(a_narrow_screen_cuts_the_text_and_keeps_the_cursor_on_it) {
    int col = 0;
    prompt_init(&p);
    prompt_ask(&p, "Search: ", NULL, PROMPT_TEXT_MAX, 0);
    type("abcdefghijklmnopqrstuvwxyz");
    CHECK(!strcmp(row(20), "Search: abcdefghijkl"));    // 20 columns in all
    CHECK(prompt_cursor(&p, 20, &col));
    CHECK_EQ(col, 20);
    // A wide character that would cross the edge isn't drawn in part.
    prompt_ask(&p, "Search: ", NULL, PROMPT_TEXT_MAX, 0);
    type("abc" HAN);
    const char *r = row(12);                            // 4 columns for the text: "abc" + 1
    CHECK(!strncmp(r, "Search: abc", 11));
    CHECK(strstr(r, HAN) == NULL);
    // A label wider than the screen: cut, nothing past the edge, the cursor on the last column.
    prompt_ask(&p, "A very long label: ", NULL, PROMPT_TEXT_MAX, 0);
    type("xyz");
    CHECK(!strcmp(row(6), "A very"));
    CHECK(prompt_cursor(&p, 6, &col));
    CHECK_EQ(col, 6);
}

// A message while a choice is open waits under it (a sync's words don't hide the question),
// and a text prompt may start from its own last answer.
TEST(a_message_waits_under_a_choice) {
    prompt_init(&p);
    prompt_message(&p, "old words");
    prompt_choose(&p, "purge? (y/n)", "yn");
    CHECK(prompt_shown(&p));
    CHECK(!strcmp(row(40), "purge? (y/n)"));
    prompt_message(&p, "3 new");
    CHECK(!strcmp(row(40), "purge? (y/n)"));
    prompt_message(&p, "");
    CHECK(prompt_shown(&p));
    CHECK(!strcmp(row(40), "purge? (y/n)"));
    prompt_message(&p, "5 new");
    CHECK_EQ(prompt_key(&p, 'y'), PROMPT_CHOSE);
    CHECK(!strcmp(row(40), "5 new"));
    prompt_choose(&p, "again? (y/n)", "yn");        // the message before it is gone
    CHECK_EQ(prompt_key(&p, 'n'), PROMPT_CHOSE);
    CHECK(!prompt_shown(&p));

    prompt_ask(&p, "Limit: ", "abc", 64, 0);
    CHECK_EQ(prompt_key(&p, 'd'), PROMPT_TYPING);
    CHECK_EQ(prompt_key(&p, '\r'), PROMPT_ENTER);
    prompt_ask(&p, "Limit: ", prompt_text(&p), 64, 0);
    CHECK(!strcmp(prompt_text(&p), "abcd"));
    prompt_ask(&p, "Limit: ", prompt_text(&p), 2, 0);
    CHECK(!strcmp(prompt_text(&p), "ab"));
}

TEST(a_message_or_a_choice_has_no_cursor) {
    int col = 0;
    prompt_init(&p);
    prompt_message(&p, "saved, 11 bytes");
    CHECK(!prompt_cursor(&p, 80, &col));
    CHECK(!strcmp(row(5), "saved"));                    // cut to the width
    prompt_choose(&p, "replace? Y/N", "yn");
    CHECK(!prompt_cursor(&p, 80, &col));
}

// The row scratch is as big as the width in use needs, no more (#1332; rowscratch.h gives the
// tests one of exactly that size): the bottom line with a label, text or message of the
// characters that take the most bytes a column (four bytes with two four-byte marks each) fits at
// every width.
TEST(worst_case_rows_fit_the_scratch_of_their_width) {
    static const int widths[] = {1, 19, 20, 21, 33, 80, 132, 399, 400};
    char worst[PROMPT_MSG_MAX + 16];
    size_t n = 0;
    while (n + 12 < sizeof(worst)) {
        memcpy(worst + n, "\xf0\x9d\x90\x80\xf0\x9d\x85\xa7\xf0\x9d\x85\xa7", 12);
        n += 12;
    }
    worst[n] = '\0';
    for (size_t w = 0; w < sizeof(widths) / sizeof(widths[0]); w++) {
        size_t cols = (size_t)widths[w];
        prompt_init(&p);
        prompt_message(&p, worst);
        row(cols);
        prompt_ask(&p, "Search: ", worst, PROMPT_TEXT_MAX, 0);
        row(cols);
        prompt_key(&p, KEY_HOME);
        row(cols);
        prompt_close(&p);
        prompt_choose(&p, worst, "yn");     // a choice's question
        row(cols);
        prompt_close(&p);
    }
}

TEST_MAIN(
    RUN(worst_case_rows_fit_the_scratch_of_their_width);
    RUN(typing_then_enter_gives_the_text);
    RUN(an_empty_enter_is_an_answer_too);
    RUN(backspace_takes_a_whole_character);
    RUN(only_whole_characters_at_the_cap);
    RUN(the_cap_is_at_most_the_buffer);
    RUN(a_stray_continuation_byte_is_refused);
    RUN(controls_and_key_codes_are_not_text);
    RUN(a_prefill_is_the_text_to_start_from);
    RUN(each_cancel_key_closes_a_text_prompt);
    RUN(a_choice_takes_its_letters_in_either_case);
    RUN(other_keys_leave_a_choice_open);
    RUN(each_cancel_key_closes_a_choice);
    RUN(a_message_lasts_until_the_next_key);
    RUN(progress_stays_over_keys);
    RUN(a_long_message_is_cut_on_a_character);
    RUN(a_message_waits_under_a_text_prompt);
    RUN(close_leaves_the_question_without_an_answer);
    RUN(a_text_prompt_draws_its_label_and_text);
    RUN(wide_characters_count_their_columns);
    RUN(a_narrow_screen_cuts_the_text_and_keeps_the_cursor_on_it);
    RUN(a_message_waits_under_a_choice);
    RUN(a_message_or_a_choice_has_no_cursor);
)
