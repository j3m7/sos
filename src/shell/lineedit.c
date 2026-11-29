// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The shell's input line as an edit buffer (see lineedit.h).

#include "shell/lineedit.h"

#include <stdint.h>
#include <string.h>

#include "shell/charwidth.h"

// Zero memory the compiler mustn't skip: the line and the kill buffer can hold a passphrase.
static void wipe(void *p, size_t n) {
    volatile unsigned char *v = p;
    while (n--)
        *v++ = 0;
}

// --- characters ----------------------------------------------------------------------------------

static bool is_cont(unsigned char c) {
    return (c & 0xc0) == 0x80;
}

// The bytes of the character starting at i (1 for ASCII, 2-4 for UTF-8), at most what's left.
static size_t char_len(const lineedit_t *le, size_t i) {
    unsigned char c = (unsigned char)le->text[i];
    size_t n = c < 0x80 ? 1 : c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : 2;
    size_t j = 1;
    while (j < n && i + j < le->len && is_cont((unsigned char)le->text[i + j]))
        j++;
    return j;
}

// The code point of the character starting at i.
static uint32_t char_at(const lineedit_t *le, size_t i) {
    const unsigned char *p = (const unsigned char *)le->text + i;
    size_t n = char_len(le, i);
    if (n == 1)
        return p[0];
    uint32_t cp = p[0] & (0x7f >> n);
    for (size_t k = 1; k < n; k++)
        cp = cp << 6 | (p[k] & 0x3f);
    return cp;
}

static size_t next_char(const lineedit_t *le, size_t i) {
    return i < le->len ? i + char_len(le, i) : i;
}

static size_t prev_char(const lineedit_t *le, size_t i) {
    if (i == 0)
        return 0;
    i--;
    while (i > 0 && is_cont((unsigned char)le->text[i]))
        i--;
    return i;
}

static bool zero_width_at(const lineedit_t *le, size_t i) {
    return i < le->len && charwidth(char_at(le, i)) == 0;
}

// The next visible character's end: one character and the zero-width ones after it.
static size_t next_cluster(const lineedit_t *le, size_t i) {
    i = next_char(le, i);
    while (zero_width_at(le, i))
        i = next_char(le, i);
    return i;
}

// The previous visible character's start: back over zero-width characters to their base.
static size_t prev_cluster(const lineedit_t *le, size_t i) {
    i = prev_char(le, i);
    while (i > 0 && zero_width_at(le, i))
        i = prev_char(le, i);
    return i;
}

static bool word_char(uint32_t cp) {
    return cp >= 0x80 || (cp >= '0' && cp <= '9') || (cp >= 'A' && cp <= 'Z') ||
           (cp >= 'a' && cp <= 'z');
}

static bool space_char(uint32_t cp) {
    return cp == ' ' || cp == '\t';
}

// Where Alt-B goes from i: back over non-word characters, then over word characters.
static size_t word_start(const lineedit_t *le, size_t i) {
    while (i > 0 && !word_char(char_at(le, prev_cluster(le, i))))
        i = prev_cluster(le, i);
    while (i > 0 && word_char(char_at(le, prev_cluster(le, i))))
        i = prev_cluster(le, i);
    return i;
}

// Where Alt-F goes from i: forward over non-word characters, then over word characters.
static size_t word_end(const lineedit_t *le, size_t i) {
    while (i < le->len && !word_char(char_at(le, i)))
        i = next_cluster(le, i);
    while (i < le->len && word_char(char_at(le, i)))
        i = next_cluster(le, i);
    return i;
}

// Where Ctrl-W deletes back to from i: back over whitespace, then over everything else.
static size_t ws_word_start(const lineedit_t *le, size_t i) {
    while (i > 0 && space_char(char_at(le, prev_cluster(le, i))))
        i = prev_cluster(le, i);
    while (i > 0 && !space_char(char_at(le, prev_cluster(le, i))))
        i = prev_cluster(le, i);
    return i;
}

// --- edits ---------------------------------------------------------------------------------------

// Remove [from, to); the cursor goes to `from`. The freed tail is zeroed.
static void remove_range(lineedit_t *le, size_t from, size_t to) {
    memmove(le->text + from, le->text + to, le->len - to);
    le->len -= to - from;
    wipe(le->text + le->len, to - from);
    le->cursor = from;
}

static bool kill_range(lineedit_t *le, size_t from, size_t to) {
    if (from >= to)
        return false;
    wipe(le->kill, le->kill_len);
    memcpy(le->kill, le->text + from, to - from);
    le->kill_len = to - from;
    remove_range(le, from, to);
    return true;
}

void lineedit_clear(lineedit_t *le) {
    wipe(le->text, le->len);
    le->len = le->cursor = 0;
}

void lineedit_set(lineedit_t *le, const char *text, size_t n) {
    lineedit_clear(le);
    if (n > LINEEDIT_MAX) {
        n = LINEEDIT_MAX;
        while (n > 0 && is_cont((unsigned char)text[n]))
            n--;                            // don't cut a character
    }
    memcpy(le->text, text, n);
    le->len = le->cursor = n;
}

bool lineedit_insert(lineedit_t *le, const char *s, size_t n) {
    if (n == 0)
        return true;
    if (n > LINEEDIT_MAX - le->len)
        return false;
    memmove(le->text + le->cursor + n, le->text + le->cursor, le->len - le->cursor);
    memcpy(le->text + le->cursor, s, n);
    le->len += n;
    le->cursor += n;
    // Zero-width characters right after now belong to the last character inserted (a line that
    // started with a combining mark, the cursor at 0): the cursor goes past them, so it stays
    // between visible characters (found by fuzz_lineedit).
    while (zero_width_at(le, le->cursor))
        le->cursor = next_char(le, le->cursor);
    return true;
}

static bool move_to(lineedit_t *le, size_t to) {
    if (to == le->cursor)
        return false;
    le->cursor = to;
    return true;
}

bool lineedit_left(lineedit_t *le) {
    return move_to(le, prev_cluster(le, le->cursor));
}

bool lineedit_right(lineedit_t *le) {
    return move_to(le, next_cluster(le, le->cursor));
}

bool lineedit_word_left(lineedit_t *le) {
    return move_to(le, word_start(le, le->cursor));
}

bool lineedit_word_right(lineedit_t *le) {
    return move_to(le, word_end(le, le->cursor));
}

bool lineedit_home(lineedit_t *le) {
    return move_to(le, 0);
}

bool lineedit_end(lineedit_t *le) {
    return move_to(le, le->len);
}

bool lineedit_backspace(lineedit_t *le) {
    if (le->cursor == 0)
        return false;
    remove_range(le, prev_cluster(le, le->cursor), le->cursor);
    return true;
}

bool lineedit_delete(lineedit_t *le) {
    if (le->cursor >= le->len)
        return false;
    remove_range(le, le->cursor, next_cluster(le, le->cursor));
    return true;
}

bool lineedit_kill_word_back_ws(lineedit_t *le) {
    return kill_range(le, ws_word_start(le, le->cursor), le->cursor);
}

bool lineedit_kill_word_back(lineedit_t *le) {
    return kill_range(le, word_start(le, le->cursor), le->cursor);
}

bool lineedit_kill_word_forward(lineedit_t *le) {
    size_t at = le->cursor;
    bool changed = kill_range(le, at, word_end(le, at));
    le->cursor = at;
    return changed;
}

bool lineedit_kill_to_start(lineedit_t *le) {
    return kill_range(le, 0, le->cursor);
}

bool lineedit_kill_to_end(lineedit_t *le) {
    size_t at = le->cursor;
    bool changed = kill_range(le, at, le->len);
    le->cursor = at;
    return changed;
}

bool lineedit_yank(lineedit_t *le) {
    if (!le->kill_len)
        return false;
    return lineedit_insert(le, le->kill, le->kill_len);
}

void lineedit_wipe_kill(lineedit_t *le) {
    wipe(le->kill, sizeof(le->kill));
    le->kill_len = 0;
}

void lineedit_wipe(lineedit_t *le) {
    wipe(le, sizeof(*le));
}

size_t lineedit_columns(const lineedit_t *le, size_t from, size_t to) {
    size_t cols = 0;
    for (size_t i = from; i < to && i < le->len; i = next_char(le, i)) {
        int w = charwidth(char_at(le, i));
        cols += w > 0 ? (size_t)w : 0;
    }
    return cols;
}
