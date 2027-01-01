// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The shell's input line as an edit buffer: the text, a cursor, and a one-entry kill buffer
// (docs/design/line-editing.md §2, #355). Pure C (no SDK), host-tested and fuzzed; drawing it
// on a terminal is the renderer's job, not this module's.
//
// The text is valid UTF-8 of characters the terminal shows as themselves (the shell's line_add()
// decides what may go in), and never starts with a zero-width character: on a terminal that would
// join the prompt's last cell. The cursor is a byte offset that is always on a character
// boundary, and never between a character and the zero-width characters that follow it
// (combining marks): moving and deleting by one character takes the whole visible character.
//
// Words (the user's decision D3, as bash):
//   - Ctrl-W (lineedit_kill_word_back_ws) deletes back to whitespace, so a path or URL goes whole;
//   - Alt-B/F/D and Alt-Backspace use letters and digits: ASCII A-Z, a-z, 0-9, and any non-ASCII
//     character, so `https://a.b/c` stops at each '/' and '.'.
//
// The kill buffer holds the text the last kill took (Ctrl-W/U/K, Alt-D, Alt-Backspace); Ctrl-Y
// (lineedit_yank) inserts it at the cursor. The caller wipes it at logout, at the end of a session
// and when Ctrl-C clears a question (lineedit_wipe_kill), and never kills at a secret prompt.

#ifndef SOS_LINEEDIT_H
#define SOS_LINEEDIT_H

#include <stdbool.h>
#include <stddef.h>

#ifndef LINEEDIT_MAX                // (a program on core 1 may have more: apps/irc)
#define LINEEDIT_MAX 256            // room for the text, bytes: SHELL_LINE_MAX (src/shell/shell.h)
#endif

// All zero before its first use (lineedit_wipe() isn't enough: it keeps the limit).
typedef struct {
    char text[LINEEDIT_MAX];
    size_t len;
    size_t cursor;                  // 0..len, on a character boundary
    char kill[LINEEDIT_MAX];
    size_t kill_len;
    size_t limit;                   // the most bytes of text: lineedit_limit(); 0: LINEEDIT_MAX
    // Some of the line's text was lost: typed past the limit (lineedit_insert()) or cut by
    // lineedit_set(). Enter must refuse such a line rather than run what is left of it (#1067).
    // Cleared with the line: lineedit_clear(), lineedit_set() with a text that fits, or every
    // character deleted.
    bool lost;
} lineedit_t;

// From now on the line takes at most `max` bytes of text, LINEEDIT_MAX at the most; 0: LINEEDIT_MAX, as at first. What is
// there stays. Clearing or wiping the line doesn't change it.
void lineedit_limit(lineedit_t *le, size_t max);

// Empty line, cursor at 0, nothing lost. The kill buffer is kept.
void lineedit_clear(lineedit_t *le);

// Replace the line with `text` (valid UTF-8, at most the limit; longer is cut at a
// character boundary, and the line is marked lost; zero-width characters at its start are left
// out), cursor at the end: what Up/Down put in. The kill buffer is kept. Returns the bytes left
// out at the start, so a position in `text` is that much less in the line.
size_t lineedit_set(lineedit_t *le, const char *text, size_t n);

// The bytes of zero-width characters at the start of text (what lineedit_set() leaves out).
size_t lineedit_lead_skip(const char *text, size_t n);

// Put the cursor at `at`, clamped to the line's end and moved back to a character's start: for a
// cursor that comes from outside (a search match, a saved position). Edits take len - cursor as a
// size, so a cursor past the end would be a memmove of SIZE_MAX (#495).
void lineedit_set_cursor(lineedit_t *le, size_t at);

// Insert n bytes of complete characters at the cursor, which moves past them. At the start of the
// line, leading zero-width characters are left out (the line never starts with one). Nothing is
// inserted and false returned if they don't all fit (the line is then marked lost: the bytes were
// typed and are gone), or if nothing is left to insert (not a loss).
bool lineedit_insert(lineedit_t *le, const char *s, size_t n);

// Cursor moves. Each returns true if the cursor moved.
bool lineedit_left(lineedit_t *le);         // one character (Left, Ctrl-B)
bool lineedit_right(lineedit_t *le);        // one character (Right, Ctrl-F)
bool lineedit_word_left(lineedit_t *le);    // to the start of this or the previous word (Alt-B)
bool lineedit_word_right(lineedit_t *le);   // to the end of this or the next word (Alt-F)
bool lineedit_home(lineedit_t *le);         // start (Home, Ctrl-A)
bool lineedit_end(lineedit_t *le);          // end (End, Ctrl-E)

// Deletes. Each returns true if the text changed.
bool lineedit_backspace(lineedit_t *le);    // the character before the cursor (Backspace)
bool lineedit_delete(lineedit_t *le);       // the character under the cursor (Delete, Ctrl-D)

// Ctrl-T (bash's transpose-chars, docs/design/line-editing-2.md §3): swap the character before
// the cursor with the one under it, and put the cursor after both; at the end of the line, swap
// the two characters before the cursor (the cursor stays at the end). "Character" is a visible
// one, with its zero-width marks. False (nothing changes) at the start of the line or with fewer
// than two characters. The kill buffer isn't touched.
bool lineedit_transpose(lineedit_t *le);

// Kills: delete and keep the text in the kill buffer (replacing what it held). An empty range
// changes nothing, the kill buffer included. Each returns true if the text changed.
bool lineedit_kill_word_back_ws(lineedit_t *le);    // back to whitespace (Ctrl-W)
bool lineedit_kill_word_back(lineedit_t *le);       // back to the word's start (Alt-Backspace)
bool lineedit_kill_word_forward(lineedit_t *le);    // to the word's end (Alt-D)
bool lineedit_kill_to_start(lineedit_t *le);        // start of line to cursor (Ctrl-U)
bool lineedit_kill_to_end(lineedit_t *le);          // cursor to end of line (Ctrl-K)

// Insert the kill buffer at the cursor (Ctrl-Y). False (nothing inserted) if it is empty or
// doesn't fit.
bool lineedit_yank(lineedit_t *le);

// Zero the kill buffer.
void lineedit_wipe_kill(lineedit_t *le);

// Zero everything: line, cursor and kill buffer.
void lineedit_wipe(lineedit_t *le);

// Terminal columns the bytes [from, to) of the text take (charwidth.c: wide characters 2,
// combining marks 0). from and to on character boundaries.
size_t lineedit_columns(const lineedit_t *le, size_t from, size_t to);

// --- drawing (docs/design/line-editing.md §3, §4) ------------------------------------------------
// The renderer never writes to a terminal itself: it hands bytes to `emit`, marked as text (the
// line's own characters, which the shell sends as output) or as control (cursor moves and erases,
// which the shell sends through shell_term_ctl()). Positions are counted from the prompt's first
// row and column 0, on a terminal `width` columns wide with autowrap on: a character that would
// cross the right margin goes to the next row (a wide character at the last column leaves it
// empty, as xterm does, and the renderer erases it), and a position exactly at the margin is the
// next row's column 0. When
// the line ends exactly at the margin the renderer sends CR LF, so the terminal's cursor is where
// the model says rather than in its "pending wrap" state.

typedef enum { LINEEDIT_TEXT, LINEEDIT_CTL } lineedit_kind_t;
typedef void (*lineedit_emit_fn)(void *ctx, lineedit_kind_t kind, const char *s, size_t n);

typedef struct {
    unsigned row, col;
} lineedit_pos_t;

// What the screen shows of a line: the text, where the cursor is in it, and how it was laid out.
typedef struct {
    const char *text;
    size_t len, cursor;
} lineedit_view_t;

lineedit_view_t lineedit_view(const lineedit_t *le);

// Where byte `upto` of the text sits after a prompt `prompt_cols` columns wide.
lineedit_pos_t lineedit_pos(lineedit_view_t v, size_t upto, unsigned prompt_cols, unsigned width);

// Draw the whole line from the end of the prompt (the terminal's cursor right after it, nothing
// after it on screen) and leave the cursor at v.cursor. Returns the cursor's row.
unsigned lineedit_draw(lineedit_view_t v, unsigned prompt_cols, unsigned width,
                       lineedit_emit_fn emit, void *ctx);

// Bring the screen from showing `old` (as lineedit_draw/lineedit_render left it, same width and
// prompt) to showing `now`: the cursor moves to the first change, the text from there is sent,
// what's left of the old line is erased if it was longer, and the cursor goes to now.cursor.
// Nothing is sent when nothing changed; only a move when only the cursor did. Typing at the end
// sends just the characters, deleting at the end of a row "\b \b" per column, and a short move
// back on a row backspaces: the bytes the shell sent before it had a cursor. Returns the
// cursor's row.
unsigned lineedit_render(lineedit_view_t old, lineedit_view_t now, unsigned prompt_cols,
                         unsigned width, lineedit_emit_fn emit, void *ctx);

// Take the screen back to the prompt's first row, column 0, and erase from there to the end of
// the screen: `row` is the cursor's row as the last draw or render returned it.
void lineedit_erase(unsigned row, lineedit_emit_fn emit, void *ctx);

#endif
