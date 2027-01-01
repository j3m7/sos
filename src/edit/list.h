// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_LIST_H
#define SOS_LIST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "edit/prompt.h"
#include "edit/screen.h"

// A list for full-screen programs (#966): rows of text with a cursor row, scrolled and searched,
// of any length. The list never holds its rows: it asks a source for the ones on screen, a row
// at a time, so a folder of 20,000 messages costs a screenful. It keeps the cursor, the scroll
// position, the search and the bottom row. Pure C, host tested. It is for C
// programs, which show it with libscreen (sdk/view/libscreen.h; mail does): no command of the firmware uses it.
//
// The screen: rows of the list, the cursor's in reverse video, and one bottom row for the
// status (the title, the program's own words, the position: 12/480), the search prompt, or a
// message until the next key.
//
// Keys (mutt's and less's): j k and the arrows, PgDn or Space, PgUp or b, g or Home, G or End
// (g and G are the program's instead if it claims them, list_init(); Home and End stay), a
// number then Enter (go to that row); / (also Ctrl-F, Ctrl-W) searches the rows' text from the
// cursor on, wrapping once, and n searches again (no capital letter in the text: case is
// ignored, ASCII only); Ctrl-L redraws; q (also Ctrl-Q, Ctrl-X) quits. Enter and the program's
// own keys (list_init(), list_bind()) are the program's: list_key() says so, with the cursor's
// row. A `;` before one of the program's keys asks for it on the tagged rows (what is tagged is
// the program's to keep, by whatever names its rows: the list only passes the request on). The
// program can ask its own questions in the bottom row (list_ask(), list_choose()).

#define LIST_TEXT_MAX  512              // a row's text, bytes (with its NUL); more is cut
#define LIST_FIND_MAX  PROMPT_TEXT_MAX
#define LIST_TITLE_MAX 48               // bytes, with its NUL; more is cut
// A search reads at most this many rows per list_step(), so a long list on the card doesn't
// hold the main loop: the first step runs in list_key(), the rest one per pass.
#define LIST_SCAN_ROWS 64
#define LIST_PROGRESS_US 1000000u       // a search's progress is redrawn this often at most
#define LIST_NO_ROW    SIZE_MAX         // list_cursor() on an empty list
#define LIST_KEEP      SIZE_MAX         // list_changed(): the cursor keeps its index

// How a row is drawn (the cursor's row is in reverse video besides).
#define LIST_BOLD      1u               // unread, say
#define LIST_DIM       2u               // deleted
#define LIST_UNDERLINE 4u

typedef struct {
    // How many rows there are now. Asked at list_init() and list_changed() only.
    size_t (*count)(void *ctx);
    // Row i as text: a C string into `out` (`cap` bytes), for `cols` columns. Plain text: the
    // list lays it out as the editor and the pager do (screen_put_text(): what a terminal could
    // act on shows as '?'), cuts it to the width and searches it. Columns: list_cell().
    // The search looks in this text, all of it: leave the cutting of the row's last part (a
    // subject) to the list, and what is past the screen's edge can still be found.
    void (*row)(void *ctx, size_t i, char *out, size_t cap, size_t cols);
    // LIST_* flags for row i. NULL: plain.
    unsigned (*attr)(void *ctx, size_t i);
    // The rows asked for next are in [first, first + n): told before every frame (the rows on
    // screen) and before every step of a search (up to LIST_SCAN_ROWS rows), so a source that
    // reads its rows from the card can read them in one go and keep them. No row is asked for
    // outside the last window told (a search waits while a frame is part out). NULL: not told.
    void (*window)(void *ctx, size_t first, size_t n);
    void *ctx;
} list_source_t;

typedef enum {
    LIST_NONE,          // nothing for the caller to do
    LIST_OPEN,          // Enter on the cursor's row
    LIST_KEY,           // one of the program's keys: list_last_key(), list_for_tagged()
    LIST_QUIT,          // leave the list
    LIST_RESIZE,        // ask the terminal for its size (the answer goes to list_resize)
    LIST_ANSWER,        // the program's question was answered or cancelled: list_answer()
} list_action_t;

// The answer to the program's question (list_ask(), list_choose()).
typedef struct {
    int id;                     // the question's, as the program gave it
    bool cancelled;             // Ctrl-C, Ctrl-G or Ctrl-Q: no answer
    const char *text;           // list_ask(): what was typed (valid until the next key; "" may
                                // be an answer); NULL for a choice or when cancelled
    int choice;                 // list_choose(): the key chosen, lower case; 0 otherwise
} list_answer_t;

// One place where rows came or went (list_spliced()): at row `at`, `removed` rows went and
// `added` new ones are there in their place.
typedef struct {
    size_t at, removed, added;
} list_splice_t;

typedef struct {
    screen_t scr;
    list_source_t src;
    size_t count;               // rows, as last asked
    size_t cursor, top;         // the cursor's row and the first one shown

    // The bottom row's other uses (prompt.h): the search and row-number prompts, a message.
    prompt_t prompt;
    bool finding, jumping;      // its prompt is the search's, or the row number's
    bool asking;                // ... or the program's question
    int ask_id;
    list_answer_t answer;
    char last_find[LIST_FIND_MAX + 1];
    bool fold;                  // last_find has no capital letter: ASCII case is ignored
    bool semicolon;             // `;` was pressed: the next key is for the tagged rows
    bool for_tagged;            // ... and the key just handed over was
    int key;                    // the program's key just handed over

    const char *keys;           // the program's own keys ("" for none)
    const int *codes;           // ... and key codes (list_bind()), 0 at the end; NULL for none
    char title[LIST_TITLE_MAX]; // shown in the status row
    char status[48];            // the program's own words there
    const char *empty;          // shown in place of the rows when there are none (NULL: nothing)
    int log_waiting;            // console log messages held back while it shows

    // A search in progress (list_busy()): rows still to look at, from `i` on.
    struct {
        bool on;
        size_t i, left;
        bool wrapped;           // past the last row, on from the first (for its message)
        uint64_t shown_us;      // when its progress was last redrawn
        bool timed;
    } scan;

    char text[LIST_TEXT_MAX];   // the row being drawn or searched (nothing to read between calls)
} list_t;

// Programs take what they need of a list, a pager or an editor from functions, and never from its fields: those may change.
// Its screen, for the frame driver and for view_key() of a program.
static inline screen_t *list_screen(list_t *l) {
    return &l->scr;
}

// Start on `src`, the cursor on the first row. `title` is shown in the status row (up to 47
// bytes); `keys` are the program's own: printable ASCII characters (not digits, nor the
// list's keys above, except g and G, which the program may claim: it gets them, and the list's
// go to the first and last row stay on Home and End), in a string that outlives the list; ""
// or NULL for none. Other keys: list_bind(). Nothing is allocated: the list is all in *l.
void list_init(list_t *l, const char *title, list_source_t src, const char *keys);

// More keys for the program, as key codes (keys.h) where `keys` above takes only printable
// characters: Tab, the left and right arrows, Delete, Backspace (0x7f), control keys. `codes`
// ends with a 0 and must outlive the list; NULL drops them. The list's own keys (above, and
// Ctrl-Home, Ctrl-End) are never handed over on their own, whatever is bound; nor is any key
// while a search runs (Ctrl-C and Ctrl-G stop it then). Shift with a key comes as the key
// without it: bind KEY_LEFT, not KEY_SHIFT_LEFT. Esc is no use: a lone Esc swallows the next
// key (keys.h). They come as the printable ones do: LIST_KEY, `;` first for the tagged rows.
void list_bind(list_t *l, const int *codes);

// Handle one key: a byte or a KEY_* code (keys.h). Returns what the caller must do next. While
// a search runs, Ctrl-C (or Ctrl-G) stops it and q quits; other keys are ignored.
list_action_t list_key(list_t *l, int key);
// After LIST_KEY: which key, and whether `;` came before it.
int list_last_key(const list_t *l);
bool list_for_tagged(const list_t *l);

// The program's own question in the bottom row ("Save to folder: ", "Purge 3 messages? (y/n)"):
// a text prompt or a choice (prompt.h's prompt_ask() and prompt_choose(); `label`, `question`
// `label` and `keys` are kept by pointer and must outlive the question, none NULL; the
// question's words are copied; `prefill` may be the last answer's text). Every key goes to it
// until it is answered or cancelled; then list_key() returns LIST_ANSWER and list_answer() has
// the answer, tagged with the program's `id` to tell its questions apart. The question leaves
// the bottom row with the answer. Rows may change meanwhile (a sync), and a message set
// meanwhile (list_message(), the host's) waits under the question and shows after it; the
// cursor still can't move. A new question may be asked from the answer. False, with nothing asked, while the bottom
// row is taken: a search running, the search or row-number prompt, a question already open
// (the user's own work comes first: ask again later, or from a key).
bool list_ask(list_t *l, int id, const char *label, const char *prefill, size_t cap);
bool list_choose(list_t *l, int id, const char *question, const char *keys);
// A question of the program's is open.
bool list_asking(const list_t *l);
// The user is typing at the list's own prompt, a search's text or a row's number: a program that
// can choose when its rows change waits, since a number counted on the screen would mean another.
bool list_typing(const list_t *l);
// A message is on the bottom row, or waits under a question: no key has cleared it yet.
bool list_has_message(const list_t *l);
// After LIST_ANSWER.
const list_answer_t *list_answer(const list_t *l);

// A search is in progress: call list_step() once a pass until it isn't. A step does nothing
// while a frame is part out (screen_draw() had less room than the frame): draw on.
bool list_busy(const list_t *l);
void list_step(list_t *l, uint64_t now_us);

// The cursor's row, or LIST_NO_ROW when the list is empty.
size_t list_cursor(const list_t *l);
// Move the cursor to row i (clamped to the last row); the list scrolls only as far as it must.
void list_goto(list_t *l, size_t i);

// What rows show changed (a tag, a flag) but none came or went: drawn again. The count isn't
// asked, and a search in progress goes on.
void list_redraw(list_t *l);

// Rows came or went underneath: the count is asked again and everything is drawn again.
// `cursor` says where the cursor's item is now, if the program can say (it noted
// list_cursor()'s item before the change); LIST_KEEP for the same index. It is not a way to
// move the cursor: the item stays on the row of the screen it was on, and the list scrolls
// under it (new rows above don't move what is being looked at). To move on to another row
// afterwards ("delete, then the next one"), call list_goto(). Either is clamped to the rows
// there are. A search in progress is stopped, with a message: list_spliced() keeps it.
void list_changed(list_t *l, size_t cursor);

// Rows came or went at places the program knows: `n` splices, applied in order, each one's `at`
// counted in the list as the splices before it left it (so several in one call go from the last
// row up, or from the first down with each `at` moved by the ones before). The count is asked
// again after them. The cursor stays on its item, on the same row of the screen where it can;
// an item of its that went puts it on the row now at its place. A search in progress goes on: it
// still looks at each row it hadn't looked at, and at new rows that come in among those (rows
// that come in where it has already been, or right before the row it started from, it doesn't
// look at). If a splice doesn't fit the list (an `at` or a count past the end) or the count
// asked isn't what the splices make, the list does what list_changed(l, LIST_KEEP) does.
void list_spliced(list_t *l, const list_splice_t *ch, size_t n);

// The terminal's size, from the cursor position report; clamped to screen.h's limits.
void list_resize(list_t *l, int rows, int cols);

// Another title (a list that turns to another folder), cut as list_init()'s is.
void list_set_title(list_t *l, const char *title);
// The program's own words in the status row ("3 new", "syncing"), up to 47 bytes. This and the
// three below, and the title, draw only if what is shown changes, so they may be called at every step.
// Other words here draw the status row alone: a program whose rows changed says so itself.
void list_set_status(list_t *l, const char *text);
// What to show when there are no rows ("no messages"); a string that outlives the list and
// isn't changed in place (other words: another call).
void list_set_empty(list_t *l, const char *text);
// A message in the bottom row until the next key.
void list_message(list_t *l, const char *msg);
// Console log messages waiting (log_pending()), shown in the status row.
void list_set_log_waiting(list_t *l, int n);

// For a source's row(): `text` appended to out at n as one cell of `width` columns, cut to it
// and padded with spaces, by the screen's own measure (a wide character is two columns; what
// would show as '?' is put as '?'). Returns the new n, under `cap` as the n given must be;
// `out` stays a C string within `cap`.
size_t list_cell(char *out, size_t cap, size_t n, const char *text, size_t width);

// Terminal output goes through the screen: screen_draw(&l->scr, ...) until screen_drawn().

#endif
