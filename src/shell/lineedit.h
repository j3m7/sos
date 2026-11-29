// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The shell's input line as an edit buffer: the text, a cursor, and a one-entry kill buffer
// (docs/design/line-editing.md §2, #355). Pure C (no SDK), host-tested and fuzzed; drawing it
// on a terminal is the renderer's job, not this module's.
//
// The text is valid UTF-8 of characters the terminal shows as themselves (the shell's line_add()
// decides what may go in). The cursor is a byte offset that is always on a character boundary,
// and never between a character and the zero-width characters that follow it (combining marks):
// moving and deleting by one character takes the whole visible character.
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

#define LINEEDIT_MAX 256            // bytes of text: SHELL_LINE_MAX (src/shell/shell.h)

typedef struct {
    char text[LINEEDIT_MAX];
    size_t len;
    size_t cursor;                  // 0..len, on a character boundary
    char kill[LINEEDIT_MAX];
    size_t kill_len;
} lineedit_t;

// Empty line, cursor at 0. The kill buffer is kept.
void lineedit_clear(lineedit_t *le);

// Replace the line with `text` (valid UTF-8, at most LINEEDIT_MAX bytes; longer is cut at a
// character boundary), cursor at the end: what Up/Down put in. The kill buffer is kept.
void lineedit_set(lineedit_t *le, const char *text, size_t n);

// Insert n bytes of complete characters at the cursor, which moves past them. Nothing is inserted
// and false returned if they don't all fit.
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

#endif
