// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_EDITOR_H
#define SOS_EDITOR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/memlimit.h"
#include "edit/prompt.h"
#include "edit/screen.h"

// The full-screen text editor's model and screen, without the card or the shell: text in a gap
// buffer, keys (keys.h codes) in, terminal output out (through screen.h). Pure C, host tested;
// edit.c connects it to a shell and the card.

// Bytes of text at most: the release default (core/memlimit.h's MEMLIMIT_EDIT_TEXT_DEFAULT, 128 KB);
// editor_max_text() is the figure in force, which a test build's `mem limit edit` changes (psram.md
// §5, phase 5). The heap (about 345 KB) is shared with SSH, TLS and Lua, so edit.c lowers the limit
// of an editor it opens to what the heap (or the pool) can spare then (editor_t.limit).
#define EDITOR_MAX_TEXT  MEMLIMIT_EDIT_TEXT_DEFAULT
static inline size_t editor_max_text(void) {
    return memlimit_get(MEMLIMIT_EDIT_TEXT);
}
// The screen's limits (screen.h), under the editor's names.
#define EDITOR_ROWS_MIN  SCREEN_ROWS_MIN
#define EDITOR_ROWS_MAX  SCREEN_ROWS_MAX
#define EDITOR_COLS_MIN  SCREEN_COLS_MIN
#define EDITOR_COLS_MAX  SCREEN_COLS_MAX
#define EDITOR_MAX_MARKS SCREEN_MAX_MARKS
#define EDITOR_FIND_MAX  PROMPT_TEXT_MAX
// The clipboard's most (#748): copied or cut text, taken from the heap at the first copy or cut
// (leaving HEAP_RESERVE), freed when the editor closes. As much as a file's room to grow (the
// editor's own block is allocated at its limit, edit.c).
#define EDITOR_CLIP_MAX  (32 * 1024)
#define EDITOR_TAB       SCREEN_TAB

enum { EDITOR_UNDO_NONE, EDITOR_UNDO_CUT, EDITOR_UNDO_PASTE, EDITOR_UNDO_REPLACE, EDITOR_UNDO_DELETE };

// Find and replace (#959): where Ctrl-R is.
enum {
    EDITOR_REP_NONE,
    EDITOR_REP_WHAT,    // the message line asks "Replace: " (the search text)
    EDITOR_REP_WITH,    // ... then "With: "
    EDITOR_REP_EACH,    // a match is highlighted: replace it? Y, N, A (all), Ctrl-C (stop)
    EDITOR_REP_ALL,     // replace all N of the rest? Y or N
};

typedef enum {
    EDITOR_NONE,        // nothing for the caller to do
    EDITOR_SAVE,        // save the text (editor_export), then call editor_saved()
    EDITOR_QUIT,        // leave the editor
    EDITOR_RESIZE,      // ask the terminal for its size (the answer goes to editor_resize)
} editor_action_t;

typedef struct {
    screen_t scr;               // the terminal's size, and what each row shows now

    // Text: a gap buffer, bytes [0, gap) and [gap_end, cap) of buf.
    char *buf;
    size_t cap, gap, gap_end;
    size_t limit;               // the text may grow to this many bytes (at most EDITOR_MAX_TEXT,
                                //   or `mem limit edit` in a test build)
    bool crlf;                  // the file had CRLF line ends: saved with them again
    size_t newlines;            // in the text: saved as two bytes each when crlf

    size_t cursor;              // byte offset into the text
    size_t top;                 // offset of the first line on screen
    size_t want_col;            // column Up/Down aim for
    bool want_stale;            // ... which is the cursor's, not yet worked out
    size_t walked;              // text that keys walked, since editor_pass_full() said so
    size_t col_off;             // first column shown (horizontal scrolling)

    bool modified;
    bool quit_armed;            // Ctrl-Q with unsaved changes: a second one quits

    // The message line (prompt.h): messages, the search and replace prompts, replace's questions.
    prompt_t prompt;
    bool finding;               // its prompt is the search's
    char last_find[EDITOR_FIND_MAX + 1];

    // Find and replace (#959): last_find is what is replaced, `with` what replaces it. The match
    // asked about is [rep_at, rep_at + strlen(last_find)); the search goes on from rep_from up
    // to the end, then wraps once from the start up to rep_stop (where it began), so each place
    // is offered once and text a replacement put in is never searched again.
    unsigned char replacing;    // EDITOR_REP_*
    char with[EDITOR_FIND_MAX + 1];
    size_t with_len;
    size_t rep_at, rep_from, rep_stop;
    size_t rep_start_cursor;    // where Ctrl-R was pressed: the cursor goes back there if
                                // nothing is replaced, else after the last replacement (rep_last)
    size_t rep_last, rep_all;   // rep_all: the matches "A" counted
    bool rep_wrapped;
    unsigned rep_done, rep_skipped;

    char name[64];              // shown in the status bar
    int log_waiting;            // console log messages held back while editing

    // The selection (#748): from `mark` to the cursor while `selecting` (empty when they meet).
    // Both ends are always on a character's boundary: the cursor moves by character.
    bool selecting;
    bool shift_sel;             // started by Shift+movement: a movement without Shift ends it
    size_t mark;
    // The clipboard (#748): HEAP_EDIT, NULL until the first copy or cut.
    char *clip;
    size_t clip_len, clip_cap;  // used, and the block's size (wiped whole when replaced or freed)
    // One step of undo (#749): the last cut or paste, of `undo_len` bytes at `undo_pos`; its text
    // is the clipboard's (a copy clears the record, so it never needs a copy of its own). Or the
    // last selection deleted: its text is still in the gap, the undo_len bytes before gap_end. Any
    // other edit clears it. `undo_done`: undone, so Ctrl-Z again redoes it.
    unsigned char undo_kind;    // EDITOR_UNDO_*
    bool undo_done;
    bool undo_cursor_end;       // the selection taken out had the cursor at its end
    size_t undo_pos, undo_len;
    // A replacement's undo (EDITOR_UNDO_REPLACE): `undo_old` was at undo_pos, `undo_new` is
    // there now (undo_len bytes) until undone. Their own copies: a later search changes last_find.
    char undo_old[EDITOR_FIND_MAX + 1], undo_new[EDITOR_FIND_MAX + 1];
    // Drawing: the text line for the row being rendered, or past the last line.
    size_t draw_line;
    bool draw_past_end;
} editor_t;

// Its screen, for the frame driver and for view_key() of a program.
static inline screen_t *editor_screen(editor_t *ed) {
    return &ed->scr;
}

// Is a search or a replacement under way? Then every key belongs to that, and the message line is taken.
static inline bool editor_asking(const editor_t *ed) {
    return ed->finding || ed->replacing;
}

// Has the text changed since it was opened or saved?
static inline void editor_set_modified(editor_t *ed) {
    ed->modified = true;
}
static inline bool editor_modified(const editor_t *ed) {
    return ed->modified;
}

// Was Ctrl-Q pressed with changes that aren't saved? A second one leaves.
static inline bool editor_leaving(const editor_t *ed) {
    return ed->quit_armed;
}

// Did the file have CRLF line ends? The text is without them, so places in the two differ.
static inline bool editor_crlf(const editor_t *ed) {
    return ed->crlf;
}

// Start with `len` bytes of file contents (copied; CRLF line ends are stripped and remembered).
// `name` is shown in the status bar. False if out of memory or over EDITOR_MAX_TEXT (or
// `mem limit edit` in a test build).
bool editor_init(editor_t *ed, const char *name, const char *text, size_t len);
// The same in two steps, so a file can be read straight into the editor without a second copy
// of it: editor_open() gives room for `len` bytes, the caller fills it (all of it), then
// editor_opened() looks at the text (CRLF) and the editor is ready. `limit` is the most text
// this editor may hold, at most EDITOR_MAX_TEXT (or `mem limit edit` in a test build), and is
// allocated whole at once (fsedit.c passes the file's size plus its room). NULL if `len` (the
// file's bytes as stored, CRs included) is over the limit or memory is short; editor_free()
// is safe after either outcome, and nothing else may be called in between.
// `bulk`: the text may go to the PSRAM pool, on a board with one (HEAP_BULK: a full pool falls
// back to SRAM, keeping HEAP_RESERVE). The caller's choice, by what the text is: `edit` allows
// it for any path but a protected one (edit.c; docs/design/psram.md §3.3). Otherwise SRAM, as
// editor_init()'s always is. Wiped before it is freed either way.
char *editor_open(editor_t *ed, const char *name, size_t len, size_t limit, bool bulk);
void editor_opened(editor_t *ed);
void editor_free(editor_t *ed);             // the clipboard too

// Handle one key: a byte or a KEY_* code (keys.h). Returns what the caller must do next.
// Selecting (#748): Shift + a movement key extends a selection from the cursor (a movement
// without Shift then ends it); Ctrl-^ or Ctrl-Space sets a mark, and movement extends from it
// (for terminals that send no Shift codes); Ctrl-G clears it, as does any edit. Ctrl-K cuts the
// selection (or the line), Ctrl-C copies it, Ctrl-U pastes; Backspace, Delete and Ctrl-D delete it
// and leave the clipboard alone (#2100). Ctrl-Z undoes the last cut, paste or deleted selection
// and a second one redoes it (#749). A paste or an undo that doesn't fit editor_t.limit is
// refused whole. Ctrl-R replaces (#959): it asks what (the last search by default) and with
// what, then at each match from the cursor on (wrapping once) Y, N, A (all the rest, after a
// count and a question: it can't be undone, and refused whole if it wouldn't fit) or Ctrl-C;
// a single replacement is one undo step.
editor_action_t editor_key(editor_t *ed, int key);

// Whether the keys since it last said so have walked EDITOR_PASS_WALK of text or more, or one of
// them saves: the caller then leaves the keys after this one for its next pass. On a very long
// line a key may walk the whole of it; typing a character walks nothing.
bool editor_pass_full(editor_t *ed);
#define EDITOR_PASS_WALK (256 * 1024)

// The terminal's size, from the cursor position report; clamped to the screen's limits.
void editor_resize(editor_t *ed, int rows, int cols);

// After an EDITOR_SAVE: whether it worked, and a message for the message line.
void editor_saved(editor_t *ed, bool ok, const char *msg);
// The text was saved without an EDITOR_SAVE, and nobody is told: a message or a question stays.
static inline void editor_saved_quietly(editor_t *ed) {
    ed->modified = false;
    screen_changed(&ed->scr);
}
// The cursor to byte `at` of a text just opened: its end at most, and the start of a character. Up and Down go to the first
// column until a key has moved it sideways.
void editor_goto(editor_t *ed, size_t at);
void editor_message(editor_t *ed, const char *msg);
// Console log messages waiting (log_pending()), shown in the status bar.
void editor_set_log_waiting(editor_t *ed, int n);

// Text length as saved (with CRLF restored), and the bytes from *pos on: fills up to `cap` bytes
// of `out` (at least 2, room for a CRLF), advances *pos, returns the count (0 at the end).
size_t editor_saved_len(const editor_t *ed);
size_t editor_export(const editor_t *ed, size_t *pos, char *out, size_t cap);

// Terminal output: screen_draw() and screen_drawn() on ed->scr (screen.h), under the editor's
// names.
size_t editor_draw(editor_t *ed, char *out, size_t cap);
bool editor_drawn(const editor_t *ed);
// Redraw everything (Ctrl-L, a new size, or the screen was disturbed).
void editor_invalidate(editor_t *ed);

// Text access, for tests and saving.
size_t editor_len(const editor_t *ed);
char editor_at(const editor_t *ed, size_t i);

#endif
