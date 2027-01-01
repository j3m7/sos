// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// libscreen: SOS's full-screen list, pager and editor, a typed line, and rows of a program's own, as a shared library
// (/var/lib/libscreen.so.1, sdk/tools/screen-so.sh). A program needs this header alone, and the shared C library.
//
//     ui_rows rows = { .size = sizeof rows, .count = count, .row = row };
//     ui_list *l = ui_list_new("fruit", &rows, "d", NULL);
//     if (!l || ui_open() < 0) { perror("fruit"); return 1; }
//     for (int did; (did = ui_list_next(l, -1)) != UI_FAILED && did != UI_QUIT;)
//         if (did == UI_OPEN) ...                      // Enter on the row ui_list_cursor(l)
//     ui_close();
//
// What a program is promised, so that it runs with every later library of this number:
//   - a name stays, and means the same. New ones are added (offers.txt);
//   - a structure that a program fills in begins with its own size. Fields are added at its end, and zero there is always what
//     the library did before. One with a field set that the library doesn't know is refused: errno is ENOSYS;
//   - a structure that the library gives the address of is the library's, and may get more fields at its end: don't copy it
//     whole, and don't count on its size;
//   - a newer library may return answers and keys that aren't listed here: skip what you don't know.
// Nothing here may be used in two programs' memory or by two at once: a program has one screen.

#ifndef LIBSCREEN_H
#define LIBSCREEN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __SOS_SHARED__
#pragma GCC visibility push(default)
#endif

typedef struct ui_screen ui_screen;     // what can be shown: a list's, a pager's, an editor's, or the program's own
typedef struct ui_list ui_list;
typedef struct ui_pager ui_pager;
typedef struct ui_edit ui_edit;
typedef struct ui_line ui_line;

// What ui_list_next() and the like return.
enum {
    UI_FAILED = -2,                     // the screen is gone, or Ctrl-C ended it (ui_interrupted()); errno says why
    UI_IDLE = -1,                       // no key came within the time
    UI_NONE = 0,                        // something was done, and nothing is left for the program
    UI_OPEN = 1,                        // a list: Enter
    UI_KEY = 2,                         // one of the program's own keys: ui_list_last_key(), ui_pager_last_key()
    UI_QUIT = 3,
    UI_ANSWER = 5,                      // a list: the program's question is answered, or wasn't: ui_list_answer()
    UI_SAVE = 6,                        // an editor: save the text, then ui_edit_saved()
};

// A key is a byte (Enter '\r', Backspace 0x7f, Ctrl-A 1; a character past ASCII comes as its bytes) or one of these.
enum {
    UI_KEY_UP = 0x100, UI_KEY_DOWN, UI_KEY_RIGHT, UI_KEY_LEFT, UI_KEY_HOME, UI_KEY_END, UI_KEY_INSERT, UI_KEY_DELETE,
    UI_KEY_PGUP, UI_KEY_PGDN, UI_KEY_WORD_LEFT, UI_KEY_WORD_RIGHT, UI_KEY_WORD_DELETE, UI_KEY_WORD_BACKSPACE,
    UI_KEY_CTRL_HOME, UI_KEY_CTRL_END,
    UI_KEY_RESIZED = 0x113,             // the first for each screen shown, and after a new size
};

// --- the screen --------------------------------------------------------------------------------------

int ui_open(void);                      // 0, or -1 and errno: ENOTTY without a terminal (a pipe, `&`)
int ui_close(void);
int ui_screen_rows(const ui_screen *s);
int ui_screen_cols(const ui_screen *s);

// Shows `s` and waits for a key, `ms` at most, below 0 for ever: the key, UI_IDLE or UI_FAILED. For programs that look at keys
// before the list, pager or editor does, which then gets them from ui_list_key() and the like; ui_list_next() and the others do
// both. One screen over another is just another `s`. The new size is in it already when UI_KEY_RESIZED comes.
// A search under way in `s` goes on in here: with `ms` from 0 on it is one step of it, then UI_IDLE while it isn't over. Keys typed meanwhile wait
// for its end, 256 of them, but Ctrl-C and Ctrl-G stop it at once and drop what was typed before; q when it is the next key.
int ui_key(ui_screen *s, int ms);
// A search is under way: a program that waits for something else too (a connection) doesn't, and calls with 0 again.
bool ui_screen_busy(const ui_screen *s);
int ui_unshift(int key);                // an arrow or the like with Shift as the key without it, any other as it is

// Ctrl-C is a key, 0x03: it stops a search, copies in the editor and leaves the pager. After this it ends the program: each
// call that waits for a key returns UI_FAILED, at once and every time after, and the texts name Ctrl-G as what stops a search.
void ui_ctrl_c_ends(void);
bool ui_interrupted(void);              // ... and that was it
void ui_ctrl_c_in_turn(bool on);        // while text is typed: the keys before the Ctrl-C come first, for a last save

// --- a list ------------------------------------------------------------------------------------------

#define UI_BOLD      1u
#define UI_DIM       2u
#define UI_UNDERLINE 4u
#define UI_NO_ROW    SIZE_MAX           // ui_list_cursor() of an empty list
#define UI_KEEP      SIZE_MAX           // ui_list_changed(): the cursor keeps its place

// Where the rows come from. They are asked for when they are shown or searched, and never kept.
typedef struct {
    size_t size;                        // sizeof(ui_rows)
    size_t (*count)(void *ctx);         // asked by ui_list_new() and ui_list_changed()
    // Row i as a C string, `cap` bytes at most, for `cols` columns. A search looks in all of it, also past the edge; what a
    // terminal would act on is shown as '?'.
    void (*row)(void *ctx, size_t i, char *out, size_t cap, size_t cols);
    unsigned (*attr)(void *ctx, size_t i);                      // UI_BOLD and so on, or NULL
    void (*window)(void *ctx, size_t first, size_t n);          // the rows asked for next are among these, or NULL
    void *ctx;
} ui_rows;

// `keys`: letters and signs that are the program's own, `codes`: others, UI_KEY_* or control keys, 0 at the end. NULL for none;
// both are kept by address. NULL and errno if it can't be made.
ui_list *ui_list_new(const char *title, const ui_rows *rows, const char *keys, const int *codes);
void ui_list_free(ui_list *l);          // NULL too
// Shows the list, waits for a key as ui_key() does, and does what it says.
int ui_list_next(ui_list *l, int ms);
int ui_list_key(ui_list *l, int key);   // the same for a key of ui_key()
ui_screen *ui_list_screen(ui_list *l);
int ui_list_last_key(const ui_list *l);
bool ui_list_for_tagged(const ui_list *l);      // `;` came before it: it is meant for the tagged rows
size_t ui_list_cursor(const ui_list *l);
void ui_list_goto(ui_list *l, size_t i);
void ui_list_redraw(ui_list *l);        // rows look different, none came or went
void ui_list_changed(ui_list *l, size_t cursor);        // rows came or went; `cursor`: where its row is now, or UI_KEEP
void ui_list_title(ui_list *l, const char *title);
void ui_list_status(ui_list *l, const char *text);      // the program's words in the last row
void ui_list_empty(ui_list *l, const char *text);       // shown when there are no rows; kept by address
void ui_list_message(ui_list *l, const char *text);     // until the next key
bool ui_list_has_message(const ui_list *l);

typedef struct {
    int id;                             // as the program gave it
    bool cancelled;
    const char *text;                   // of ui_list_ask(), until the next key
    int choice;                         // of ui_list_choose(), lower case
} ui_answer;
// A question in the last row: a text of `most` bytes (64 at most), or one of `keys`, lower case letters. `label` and `keys`
// are kept by address. False, and nothing is asked, while a search or another question has that row. UI_ANSWER comes later.
bool ui_list_ask(ui_list *l, int id, const char *label, const char *prefill, size_t most);
bool ui_list_choose(ui_list *l, int id, const char *question, const char *keys);
const ui_answer *ui_list_answer(ui_list *l);           // until the next key

// A page of `n` rows of text, until q, Left, Enter, h or ?. 0, or UI_FAILED. One at a time.
int ui_page(const char *title, const char *const *row, size_t n);

// --- a pager -----------------------------------------------------------------------------------------

typedef struct {
    size_t size;                        // sizeof(ui_text)
    size_t length;                      // bytes
    // Copies n bytes from `off` on, fewer only at the end, 0 if that fails. NULL: the text is in memory, at ctx.
    size_t (*read)(void *ctx, size_t off, char *to, size_t n);
    void *ctx;
    int growing;                        // since 1.1, not 0: `length` is what there is so far, and ui_pager_grew() says of more
} ui_text;

// As ui_list_new(). The program's own keys come before the pager's, but never while a search is typed or runs.
ui_pager *ui_pager_new(const char *name, const ui_text *text, const char *keys, const int *codes);
void ui_pager_free(ui_pager *p);
int ui_pager_next(ui_pager *p, int ms);
int ui_pager_key(ui_pager *p, int key);
ui_screen *ui_pager_screen(ui_pager *p);
int ui_pager_last_key(const ui_pager *p);
void ui_pager_message(ui_pager *p, const char *text);
// Since 1.1, for a text that is `growing`: it has `length` bytes now, those before are the same and where they were; and nothing more
// comes. Until then the last row has "..." for the number of lines, and F stays at the end.
void ui_pager_grew(ui_pager *p, size_t length);
void ui_pager_complete(ui_pager *p);

// --- an editor ---------------------------------------------------------------------------------------

size_t ui_edit_max(void);               // the longest text it takes
// For a text of `length` bytes that may grow to `limit` (0: the most). *text is where the program puts it, all of it; then
// ui_edit_start(), and nothing before that but ui_edit_free(). NULL and errno: EFBIG, ENOMEM.
ui_edit *ui_edit_new(const char *name, size_t length, size_t limit, char **text);
void ui_edit_start(ui_edit *e);
void ui_edit_free(ui_edit *e);
int ui_edit_next(ui_edit *e, int ms);
int ui_edit_key(ui_edit *e, int key);
ui_screen *ui_edit_screen(ui_edit *e);
size_t ui_edit_length(const ui_edit *e);        // as saved
// The text from *at on, as saved: `cap` bytes at most (2 or more), *at moves on. 0 at its end.
size_t ui_edit_read(const ui_edit *e, size_t *at, char *out, size_t cap);
// It was saved, or not, and what the last row says to it. NULL: nobody is told, and a message or question stays.
void ui_edit_saved(ui_edit *e, bool ok, const char *text);
void ui_edit_message(ui_edit *e, const char *text);
void ui_edit_changed(ui_edit *e);       // since 1.2: the text counts as changed, as one that was recovered
void ui_edit_goto(ui_edit *e, size_t at);       // the cursor to byte `at`
bool ui_edit_modified(const ui_edit *e);
bool ui_edit_asking(const ui_edit *e);          // a search or a replacement has the last row and every key
bool ui_edit_leaving(const ui_edit *e);         // Ctrl-Q with changes: a second one leaves
bool ui_edit_crlf(const ui_edit *e);            // the text had CR LF, and is saved so: places in the two differ

// --- a typed line ------------------------------------------------------------------------------------

ui_line *ui_line_new(size_t max);       // of `max` bytes, 1 to 1,024. NULL and errno
void ui_line_free(ui_line *l);
// False: not a key of the line. Enter, Up, Down, Page Up and Page Down never are.
bool ui_line_key(ui_line *l, int key);
bool ui_line_text(const ui_line *l, char *out);         // max + 1 bytes. False: some of it didn't fit, don't use it
void ui_line_clear(ui_line *l);
bool ui_line_empty(const ui_line *l);
// In a row of a screen of one's own, behind `prompt`. ui_line_cursor() first, in the same frame: the cursor's column, from 1.
int ui_line_cursor(ui_line *l, const char *prompt, size_t cols);
size_t ui_line_row(const ui_line *l, const char *prompt, char *out, size_t n, size_t cols);

// --- a screen of one's own ---------------------------------------------------------------------------

typedef struct {
    size_t size;                        // sizeof(ui_drawing)
    void (*begin)(void *ctx);           // before the rows of a frame, or NULL
    // Row r, from 0, added to `out` at n with the functions below; returns the new n. There is room for `cols` columns of
    // theirs, 12 bytes each at most, and never for more: what is put twice, or past the edge, counts too. No escape sequences
    // of the program's own: what they do isn't promised.
    size_t (*row)(void *ctx, int r, char *out, size_t n, size_t cols);
    bool (*cursor)(void *ctx, int *row, int *col);      // from 1. False, or NULL: none is shown
    void *ctx;
} ui_drawing;

ui_screen *ui_screen_new(const ui_drawing *d);
void ui_screen_free(ui_screen *s);      // of ui_screen_new() only
void ui_screen_changed(ui_screen *s);   // draw it again: only rows that differ are sent

size_t ui_put(char *out, size_t n, const char *s, size_t len);         // as it is: only what a terminal shows as itself
size_t ui_put_text(char *out, size_t n, const char *s, size_t cols, size_t *used);      // *used: its columns, or NULL
// The line at s, to its end or a '\n', from column `from` on.
size_t ui_put_line(char *out, size_t n, const char *s, size_t len, size_t from, size_t cols);
// A whole row in reverse: `left`, cut if need be, and `right` at the edge.
size_t ui_status_row(char *out, size_t n, size_t cols, const char *left, const char *right);
// The bytes of the character at s with its marks, and its columns there, in column `col`.
size_t ui_char(const char *s, size_t len, size_t col, size_t *cols);
// For ui_rows.row: `text` as a cell of `width` columns, cut or filled with spaces. `out` is a C string of `cap` bytes.
size_t ui_cell(char *out, size_t cap, size_t n, const char *text, size_t width);

#ifdef __SOS_SHARED__
#pragma GCC visibility pop
#endif

#endif
