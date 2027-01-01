// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The shell's input line as an edit buffer (see lineedit.h).

#include "shell/lineedit.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "shell/charwidth.h"

// Zero memory the compiler mustn't skip: the line and the kill buffer can hold a passphrase.
static void wipe(void *p, size_t n) {
    volatile unsigned char *v = p;
    while (n--)
        *v++ = 0;
}

// --- characters ----------------------------------------------------------------------------------
// The helpers work on any text (t, n): the edit buffer's, or a view the renderer was given.

static bool is_cont(unsigned char c) {
    return (c & 0xc0) == 0x80;
}

// The bytes of the character starting at i (1 for ASCII, 2-4 for UTF-8), at most what's left.
static size_t char_len(const char *t, size_t n, size_t i) {
    unsigned char c = (unsigned char)t[i];
    size_t want = c < 0x80 ? 1 : c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : 2;
    size_t j = 1;
    while (j < want && i + j < n && is_cont((unsigned char)t[i + j]))
        j++;
    return j;
}

// The code point of the character starting at i.
static uint32_t char_at(const char *t, size_t n, size_t i) {
    const unsigned char *p = (const unsigned char *)t + i;
    size_t len = char_len(t, n, i);
    if (len == 1)
        return p[0];
    uint32_t cp = p[0] & (0x7f >> len);
    for (size_t k = 1; k < len; k++)
        cp = cp << 6 | (p[k] & 0x3f);
    return cp;
}

static size_t next_char(const char *t, size_t n, size_t i) {
    return i < n ? i + char_len(t, n, i) : i;
}

static size_t prev_char(const char *t, size_t i) {
    if (i == 0)
        return 0;
    i--;
    while (i > 0 && is_cont((unsigned char)t[i]))
        i--;
    return i;
}

static int width_at(const char *t, size_t n, size_t i) {
    int w = charwidth(char_at(t, n, i));
    return w > 0 ? w : 0;
}

static bool zero_width(const char *t, size_t n, size_t i) {
    return i < n && width_at(t, n, i) == 0;
}

// The next visible character's end: one character and the zero-width ones after it.
static size_t next_cluster(const char *t, size_t n, size_t i) {
    i = next_char(t, n, i);
    while (zero_width(t, n, i))
        i = next_char(t, n, i);
    return i;
}

// The previous visible character's start: back over zero-width characters to their base.
static size_t prev_cluster(const char *t, size_t n, size_t i) {
    i = prev_char(t, i);
    while (i > 0 && zero_width(t, n, i))
        i = prev_char(t, i);
    return i;
}

// The same on the edit buffer.
#define LE_CHAR_AT(le, i)     char_at((le)->text, (le)->len, (i))
#define LE_NEXT(le, i)        next_cluster((le)->text, (le)->len, (i))
#define LE_PREV(le, i)        prev_cluster((le)->text, (le)->len, (i))

static bool word_char(uint32_t cp) {
    return cp >= 0x80 || (cp >= '0' && cp <= '9') || (cp >= 'A' && cp <= 'Z') ||
           (cp >= 'a' && cp <= 'z');
}

static bool space_char(uint32_t cp) {
    return cp == ' ' || cp == '\t';
}

// Where Alt-B goes from i: back over non-word characters, then over word characters.
static size_t word_start(const lineedit_t *le, size_t i) {
    while (i > 0 && !word_char(LE_CHAR_AT(le, LE_PREV(le, i))))
        i = LE_PREV(le, i);
    while (i > 0 && word_char(LE_CHAR_AT(le, LE_PREV(le, i))))
        i = LE_PREV(le, i);
    return i;
}

// Where Alt-F goes from i: forward over non-word characters, then over word characters.
static size_t word_end(const lineedit_t *le, size_t i) {
    while (i < le->len && !word_char(LE_CHAR_AT(le, i)))
        i = LE_NEXT(le, i);
    while (i < le->len && word_char(LE_CHAR_AT(le, i)))
        i = LE_NEXT(le, i);
    return i;
}

// Where Ctrl-W deletes back to from i: back over whitespace, then over everything else.
static size_t ws_word_start(const lineedit_t *le, size_t i) {
    while (i > 0 && space_char(LE_CHAR_AT(le, LE_PREV(le, i))))
        i = LE_PREV(le, i);
    while (i > 0 && !space_char(LE_CHAR_AT(le, LE_PREV(le, i))))
        i = LE_PREV(le, i);
    return i;
}

// --- edits ---------------------------------------------------------------------------------------

// Remove [from, to); the cursor goes to `from`. The freed tail is zeroed.
static void remove_range(lineedit_t *le, size_t from, size_t to) {
    memmove(le->text + from, le->text + to, le->len - to);
    le->len -= to - from;
    wipe(le->text + le->len, to - from);
    le->cursor = from;
    if (!le->len)
        le->lost = false;               // all of it deleted: what's typed next is whole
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
    le->lost = false;
}

size_t lineedit_lead_skip(const char *text, size_t n) {
    size_t skip = 0;
    while (zero_width(text, n, skip))
        skip = next_char(text, n, skip);
    return skip;
}

void lineedit_limit(lineedit_t *le, size_t max) {
    le->limit = max < LINEEDIT_MAX ? max : LINEEDIT_MAX;
}

static size_t limit(const lineedit_t *le) {
    return le->limit ? le->limit : LINEEDIT_MAX;
}

size_t lineedit_set(lineedit_t *le, const char *text, size_t n) {
    lineedit_clear(le);
    if (n > limit(le)) {
        n = limit(le);
        while (n > 0 && is_cont((unsigned char)text[n]))
            n--;                            // don't cut a character
        le->lost = true;
    }
    size_t skip = lineedit_lead_skip(text, n);  // never a zero-width character first (insert)
    memcpy(le->text, text + skip, n - skip);
    le->len = le->cursor = n - skip;
    return skip;
}

void lineedit_set_cursor(lineedit_t *le, size_t at) {
    // Every edit takes len - cursor as a size: a cursor past the end is a memmove of SIZE_MAX
    // (#495). And never inside a character.
    if (at > le->len)
        at = le->len;
    while (at > 0 && at < le->len && is_cont((unsigned char)le->text[at]))
        at--;
    le->cursor = at;
}

static bool insert(lineedit_t *le, const char *s, size_t n, bool typed);

bool lineedit_insert(lineedit_t *le, const char *s, size_t n) {
    return insert(le, s, n, true);
}

// `typed`: bytes that are gone if they don't fit, so the line is marked lost. A yank that doesn't
// fit loses nothing: the kill buffer still holds it.
static bool insert(lineedit_t *le, const char *s, size_t n, bool typed) {
    // A zero-width character first in the line would join the prompt's last cell on the terminal,
    // where nothing redrawing the line can erase it (found by test_lineedit_render): at the start
    // of the line, leading ones are left out (a paste of "\xcc\x81abc" inserts "abc").
    if (le->cursor == 0) {
        size_t skip = 0;
        while (zero_width(s, n, skip))
            skip = next_char(s, n, skip);
        if (skip == n && n)
            return false;                       // nothing but such characters
        s += skip;
        n -= skip;
    }
    if (n == 0)
        return true;
    if (le->len > limit(le) || n > limit(le) - le->len) {
        if (typed)
            le->lost = true;
        return false;
    }
    memmove(le->text + le->cursor + n, le->text + le->cursor, le->len - le->cursor);
    memcpy(le->text + le->cursor, s, n);
    le->len += n;
    le->cursor += n;
    return true;
}

static bool move_to(lineedit_t *le, size_t to) {
    if (to == le->cursor)
        return false;
    le->cursor = to;
    return true;
}

bool lineedit_left(lineedit_t *le) {
    return move_to(le, LE_PREV(le, le->cursor));
}

bool lineedit_right(lineedit_t *le) {
    return move_to(le, LE_NEXT(le, le->cursor));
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
    remove_range(le, LE_PREV(le, le->cursor), le->cursor);
    return true;
}

bool lineedit_delete(lineedit_t *le) {
    if (le->cursor >= le->len)
        return false;
    remove_range(le, le->cursor, LE_NEXT(le, le->cursor));
    return true;
}

// Swap [a, b) and [b, c) in place, by three reversals (no buffer: the line may hold a secret,
// and a copy on the stack would be one more place to wipe).
static void reverse(char *t, size_t from, size_t to) {
    while (from + 1 < to) {
        char x = t[from];
        t[from++] = t[--to];
        t[to] = x;
    }
}

bool lineedit_transpose(lineedit_t *le) {
    if (le->cursor == 0)
        return false;
    size_t b = le->cursor, c;
    if (b >= le->len) {                     // at the end: the two characters before the cursor
        c = b;
        b = LE_PREV(le, c);
        if (b == 0)
            return false;                   // only one character
    } else {
        c = LE_NEXT(le, b);
    }
    size_t a = LE_PREV(le, b);
    reverse(le->text, a, b);
    reverse(le->text, b, c);
    reverse(le->text, a, c);
    le->cursor = c;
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
    return insert(le, le->kill, le->kill_len, false);
}

void lineedit_wipe_kill(lineedit_t *le) {
    wipe(le->kill, sizeof(le->kill));
    le->kill_len = 0;
}

void lineedit_wipe(lineedit_t *le) {
    size_t max = le->limit;
    wipe(le, sizeof(*le));
    le->limit = max;
}

size_t lineedit_columns(const lineedit_t *le, size_t from, size_t to) {
    size_t cols = 0;
    for (size_t i = from; i < to && i < le->len; i = next_char(le->text, le->len, i))
        cols += (size_t)width_at(le->text, le->len, i);
    return cols;
}

// --- drawing -------------------------------------------------------------------------------------

lineedit_view_t lineedit_view(const lineedit_t *le) {
    lineedit_view_t v = {le->text, le->len, le->cursor};
    return v;
}

// Where the cursor is after a visible character `w` columns wide is drawn at p. *margin: it ended
// exactly at the right margin (the terminal is then in its pending-wrap state).
static lineedit_pos_t advance(lineedit_pos_t p, unsigned w, unsigned width, bool *margin) {
    *margin = false;
    if (w == 0)
        return p;
    if (p.col + w > width) {            // doesn't fit: the terminal puts it on the next row
        p.row++;
        p.col = 0;
    }
    p.col += w;
    if (p.col >= width) {
        p.row++;
        p.col = 0;
        *margin = true;
    }
    return p;
}

static lineedit_pos_t start_pos(unsigned prompt_cols, unsigned width) {
    lineedit_pos_t p = {prompt_cols / width, prompt_cols % width};
    return p;
}

lineedit_pos_t lineedit_pos(lineedit_view_t v, size_t upto, unsigned prompt_cols, unsigned width) {
    if (width == 0)
        width = 1;
    lineedit_pos_t p = start_pos(prompt_cols, width);
    bool margin;
    for (size_t i = 0; i < upto && i < v.len; i = next_char(v.text, v.len, i))
        p = advance(p, (unsigned)width_at(v.text, v.len, i), width, &margin);
    return p;
}

static void ctl(lineedit_emit_fn emit, void *ctx, const char *s) {
    emit(ctx, LINEEDIT_CTL, s, strlen(s));
}

// "ESC [ n x"
static void csi(lineedit_emit_fn emit, void *ctx, unsigned n, char final) {
    char seq[16];
    int k = snprintf(seq, sizeof(seq), "\x1b[%u%c", n, final);
    emit(ctx, LINEEDIT_CTL, seq, (size_t)k);
}

#define BS_MAX 8                // moves back this many columns or fewer are sent as backspaces

static bool before(lineedit_pos_t a, lineedit_pos_t b) {
    return a.row < b.row || (a.row == b.row && a.col < b.col);
}

// Move the terminal's cursor from `from` to `to`, both on rows the line already uses.
static void move(lineedit_pos_t from, lineedit_pos_t to, lineedit_emit_fn emit, void *ctx) {
    if (to.row < from.row)
        csi(emit, ctx, from.row - to.row, 'A');
    else if (to.row > from.row)
        csi(emit, ctx, to.row - from.row, 'B');
    if (to.col == from.col)
        return;
    if (to.col == 0)
        ctl(emit, ctx, "\r");
    else if (to.col > from.col)
        csi(emit, ctx, to.col - from.col, 'C');
    else if (from.col - to.col <= BS_MAX)       // a few columns back: backspaces, as the shell
        for (unsigned i = from.col - to.col; i > 0; i--)    // always sent (scripts expect them)
            ctl(emit, ctx, "\b");
    else
        csi(emit, ctx, from.col - to.col, 'D');
}

// Send the text from byte `from` (at position p) to the end; returns where the cursor is after
// it, with the pending wrap at the margin made real (CR LF).
// A wide character that doesn't fit in what's left of a row goes to the next one, and the
// terminal leaves the skipped column as it was: an older character can stay there, so the rest of
// the row is erased (ESC [ K) before it (found by test_lineedit_render).
static lineedit_pos_t send_tail(lineedit_view_t v, size_t from, lineedit_pos_t p, unsigned width,
                                lineedit_emit_fn emit, void *ctx) {
    bool margin = false;
    size_t seg = from;
    for (size_t i = from; i < v.len; i = next_char(v.text, v.len, i)) {
        unsigned w = (unsigned)width_at(v.text, v.len, i);
        if (w && p.col > 0 && p.col + w > width) {
            if (i > seg)
                emit(ctx, LINEEDIT_TEXT, v.text + seg, i - seg);
            ctl(emit, ctx, "\x1b[K");
            seg = i;
        }
        bool m;
        p = advance(p, w, width, &m);
        if (w > 0)
            margin = m;
    }
    if (seg < v.len)
        emit(ctx, LINEEDIT_TEXT, v.text + seg, v.len - seg);
    if (margin)
        ctl(emit, ctx, "\r\n");
    return p;
}

unsigned lineedit_draw(lineedit_view_t v, unsigned prompt_cols, unsigned width,
                       lineedit_emit_fn emit, void *ctx) {
    if (width == 0)
        width = 1;
    lineedit_pos_t p = start_pos(prompt_cols, width);
    if (prompt_cols > 0 && p.col == 0)
        ctl(emit, ctx, "\r\n");                 // the prompt ended at the margin
    lineedit_pos_t end = send_tail(v, 0, p, width, emit, ctx);
    lineedit_pos_t cur = lineedit_pos(v, v.cursor, prompt_cols, width);
    move(end, cur, emit, ctx);
    return cur.row;
}

unsigned lineedit_render(lineedit_view_t old, lineedit_view_t now, unsigned prompt_cols,
                         unsigned width, lineedit_emit_fn emit, void *ctx) {
    if (width == 0)
        width = 1;
    lineedit_pos_t from = lineedit_pos(old, old.cursor, prompt_cols, width);
    // The first change, at the start of a visible character: a combining mark added or removed
    // changes how its base is drawn.
    size_t d = 0;
    while (d < old.len && d < now.len && old.text[d] == now.text[d])
        d++;
    if (d == old.len && d == now.len) {         // the same text: only the cursor
        lineedit_pos_t to = lineedit_pos(now, now.cursor, prompt_cols, width);
        move(from, to, emit, ctx);
        return to.row;
    }
    // d is a character boundary in both texts once it is one in the new text (the bytes before
    // it are the same, so is the character that ends there).
    while (d > 0 && d < now.len && is_cont((unsigned char)now.text[d]))
        d--;
    if (d > 0 && ((d < now.len && zero_width(now.text, now.len, d)) ||
                  (d < old.len && zero_width(old.text, old.len, d))))
        d = prev_cluster(now.text, now.len, d);
    lineedit_pos_t at = lineedit_pos(now, d, prompt_cols, width);
    // Characters deleted at the end of the line, all on the cursor's row: "\b \b" per column, as
    // the shell always sent for Backspace (scripts and tests expect it).
    if (d == now.len && old.cursor == old.len && now.cursor == now.len && from.row == at.row &&
        from.col > at.col) {
        for (unsigned i = from.col - at.col; i > 0; i--)
            ctl(emit, ctx, "\b \b");
        return at.row;
    }
    move(from, at, emit, ctx);
    lineedit_pos_t end = send_tail(now, d, at, width, emit, ctx);
    if (before(end, lineedit_pos(old, old.len, prompt_cols, width)))
        ctl(emit, ctx, "\x1b[J");                 // what's left of the old line
    lineedit_pos_t to = lineedit_pos(now, now.cursor, prompt_cols, width);
    move(end, to, emit, ctx);
    return to.row;
}

void lineedit_erase(unsigned row, lineedit_emit_fn emit, void *ctx) {
    if (row)
        csi(emit, ctx, row, 'A');
    ctl(emit, ctx, "\r\x1b[J");
}
