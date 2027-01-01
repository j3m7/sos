// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_PAGER_H
#define SOS_PAGER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "edit/prompt.h"
#include "edit/screen.h"

// The pager's model and screen, without the card or the shell: a text of any size read through a
// window, keys (keys.h codes) in, terminal output out (screen.h). Pure C, host tested; view.c
// connects it to a shell, a file on the card or a text in RAM (`more <file>`, edit_view()).
// A read that fails marks the pager failed: the status row says so until it quits, and no line
// total is kept from a count cut short.
//
// The text is `size` bytes read on demand with `read`, a window (PAGER_WINDOW bytes, or the whole
// text if smaller) of it held in RAM, so a file larger than memory can be read. Lines are
// separated by '\n'; a CR before it shows as '?', like any control character, so a CRLF file
// reads with a '?' at each line's end. Lines don't wrap: the view scrolls sideways (Left/Right).
// Line numbers are counted from the start as the view moves, and the total is counted (one pass
// over the text) the first time it is needed: the end key, or a match in the last screenful. That
// pass and a search are scans, stepped PAGER_SCAN_STEP bytes at a time (pager_step()) so a large
// file doesn't hold the main loop (#540).
//
// Search (/ or Ctrl-F, then n for the next): a new search starts at the top line shown, n just
// past the match before it while that is still on screen (else at the top line), and both wrap
// around to the start. The line holding the match goes to the top (or the last screenful is
// shown), every match on screen is shown in reverse video, and the status row says the match's
// line number. A search with no capital letter ignores ASCII case, as less -i does.
//
// A line longer than PAGER_LINE_MAX is shown as several: a line also starts at each multiple of
// PAGER_LINE_MAX (inside the text, not at 0) that has no '\n' in the PAGER_LINE_MAX bytes before
// it. Only lines longer than that are split, and the parts count as lines everywhere (moving,
// the line numbers, the total, a search's "found on line N"). So finding where a line starts or
// ends reads at most two PAGER_LINE_MAX, and drawing a frame or moving a line reads a bounded
// amount however long a run without '\n' is (a disk image, a file of zeros). A split may fall
// inside a multibyte character: each side shows its bytes as invalid ones.
//
// A frame and a page move on such a text still read up to PAGER_LINE_MAX a row. With `pass_read`
// set, they stop after that many bytes read and go on at the next pager_step(): the caller calls
// it once a pass, and hands no key over while pager_keys_wait().

#define PAGER_WINDOW   (16 * 1024)      // of the text in RAM at a time
#define PAGER_FIND_MAX PROMPT_TEXT_MAX
// A scan over the whole text (the line count for the end key, a search) reads at most this much
// per pager_step(), so a large file on the card doesn't hold the main loop (and the watchdog)
// for its whole length (#540): the first step runs in pager_key(), the rest one per pass.
#define PAGER_SCAN_STEP (32 * 1024)
// The longest line shown as one (above): one window.
#define PAGER_LINE_MAX PAGER_WINDOW
// `pass_read` for a source that is slow to read (a file on the card).
#define PAGER_PASS_READ (3 * PAGER_WINDOW)     // 48 KB: an ordinary page move fits

typedef struct {
    // Copy up to n bytes from off into buf; the count copied, fewer than asked only at the end of
    // the text, 0 on error.
    size_t (*read)(void *ctx, size_t off, char *buf, size_t n);
    void *ctx;
    size_t size;                // bytes in the text (so far, if growing)
    // The text grows while it is shown (pager_grow()): the window is allocated whole from the
    // start, as `size` says nothing about how large the text will get. Set it here, before
    // pager_init(); pager_set_growing() ends it, when the text is complete.
    bool growing;
    // The window stays in SRAM (HEAP_INTERNAL), not the PSRAM pool: a file in a protected place
    // (/sys, /var/conf; view.c sets it by the file's path, docs/design/psram.md §3.3). False for
    // a text in RAM, whose block is already where its owner put it.
    bool internal;
} pager_source_t;

typedef enum {
    PAGER_NONE,         // nothing for the caller to do
    PAGER_QUIT,         // leave the pager
    PAGER_RESIZE,       // ask the terminal for its size (the answer goes to pager_resize)
} pager_action_t;

typedef struct {
    screen_t scr;
    pager_source_t src;

    char *win;                  // the window: bytes [win_off, win_off + win_len) of the text
    size_t win_cap, win_off, win_len;
    bool failed;                // a read failed: the message says so

    size_t top;                 // offset of the first line shown
    long top_line;              // its line number, from 0
    long lines;                 // lines in the text, or -1 until counted
    size_t end_top;             // `top` with the last line on the bottom row (SIZE_MAX: not known)
    long end_top_line;          // its line number (-1: not counted yet)
    int end_shown;              // lines on screen at end_top
    size_t col_off;             // first column shown (horizontal scrolling)
    bool growing;               // the text may still grow: no total, the end is the end so far
    bool follow;                // growing: stay on the end as text arrives (the F key)

    // The status row's other uses (prompt.h): the search prompt, or a message until the next key.
    prompt_t prompt;
    bool finding;               // its prompt is the search's
    char last_find[PAGER_FIND_MAX + 1];
    bool fold;                  // last_find has no capital letter: ASCII case is ignored
    size_t hit;                 // where the last match starts (SIZE_MAX: none), and its line
    long hit_line;

    // The bytes a pass may read for keys and moves, and again for drawing (0: no limit).
    size_t pass_read;
    size_t read, drawn;         // what this pass has read so far for each
    // What a key left to do (pager_moving()): lines still to move (down if positive), and where
    // to go first (pager.c's GOAL_*; goal_top, goal_line and goal_msg for GOAL_SHOW).
    long move;
    int goal;
    size_t goal_top;
    long goal_line;
    char goal_msg[64];          // "": none
    size_t walk_top;            // end_top, as far as it has been walked back to,
    int walk_shown;             // and the lines from there to the end (0: not started)

    char name[64];              // shown in the status row
    int log_waiting;            // console log messages held back while paging

    // A scan in progress (pager_busy()): the line count (then go to the end, or show the match
    // found), or a search (from `from` to the end, then from the start to `from`).
    struct {
        int kind;               // 0 none, else SCAN_COUNT or SCAN_FIND (pager.c)
        int after;              // a count: what to do with it
        size_t off, stop;       // the part still to read: [off, stop)
        size_t from;            // a search: where it started
        long from_line;         // ...and that line's number
        long n;                 // lines started so far: '\n's and splits (from the start, or
                                // from where this part began)
        size_t run;             // bytes since the last '\n' read (at most PAGER_LINE_MAX)
        unsigned char last;     // a count: the last byte read
        bool wrapped;           // a search: in its second part, from the start of the text
        bool timed;             // shown_us is set: the scan has had a pager_step()
        uint64_t shown_us;      // when the status row's progress was last redrawn
        char msg[64];           // shown when the scan ends (a count for a match: its message)
    } scan;

    // Drawing: where the row being rendered starts, and how many lines the frame has shown.
    size_t draw_pos;
    bool draw_past_end;
    int shown;
} pager_t;

// Its screen, for the frame driver and for view_key() of a program.
static inline screen_t *pager_screen(pager_t *p) {
    return &p->scr;
}

// Is a search text being typed? Then every key is the pager's.
static inline bool pager_asking(const pager_t *p) {
    return p->finding;
}

// Start on `src`, with a window of `window` bytes (0: PAGER_WINDOW) or the whole text if it is
// smaller. `name` is shown in the status row. False if out of memory.
bool pager_init(pager_t *p, const char *name, pager_source_t src, size_t window);
void pager_free(pager_t *p);

// Handle one key: a byte or a KEY_* code (keys.h). Returns what the caller must do next. A key
// that needs a scan of the text (the end key while the lines aren't counted, a search) reads at
// most PAGER_SCAN_STEP bytes of it here, and leaves the rest to pager_step(). While a scan runs,
// Ctrl-C (or Ctrl-G) stops it and q quits; other keys are ignored.
pager_action_t pager_key(pager_t *p, int key);

// A scan is in progress: call pager_step() once a pass until it isn't.
bool pager_busy(const pager_t *p);
// A move is in progress (`pass_read`): pager_step() goes on with it, and nothing is drawn until it
// is done (a resize during a scan: after the scan). No key is to be handed over meanwhile; of one
// that is, q and Ctrl-C quit and the rest are ignored.
bool pager_moving(const pager_t *p);
// Whether keys should wait for the next pass: a move is in progress, the pass has read its share,
// or the frame stopped part way (never during a scan, which Ctrl-C must reach).
bool pager_keys_wait(const pager_t *p);
// Once a pass, after its keys: go on with a move and a scan. A new pass's share begins here.
// Read up to PAGER_SCAN_STEP more bytes of the scan, and finish it when that was the last.
// `now_us`: a clock in microseconds. The status row's progress is redrawn at most every
// PAGER_PROGRESS_US of it, not at every step: a frame renders every text row, and on a text
// without '\n's that reads each row's PAGER_LINE_MAX part again. The end of a scan (a match,
// the count, a stop) is drawn at once.
#define PAGER_PROGRESS_US 1000000u
void pager_step(pager_t *p, uint64_t now_us);

// The terminal's size, from the cursor position report; clamped to screen.h's limits.
void pager_resize(pager_t *p, int rows, int cols);

void pager_message(pager_t *p, const char *msg);
// Console log messages waiting (log_pending()), shown in the status row.
void pager_set_log_waiting(pager_t *p, int n);

// A text that grows while it is shown (a pipeline's output, a log being written). The source
// is marked `growing` in pager_init(); the caller appends to the text and then calls
// pager_grow() with the new size (larger than before; a smaller one is ignored). The line count
// is extended, not redone; a view scrolled back doesn't move; a view on the end shows the new
// lines on the next frame, and so does one in follow mode (the F key: stay on the end as text
// arrives; any other key, except h, ? and Ctrl-L, leaves it). While growing, the status row shows
// the total as `...` and the end key goes to the end so far. pager_set_growing(p, false) says
// the text is complete: the total is shown from then on, and follow mode ends.
// Bytes already in the text must not change; only the end grows.
void pager_grow(pager_t *p, size_t size);
void pager_set_growing(pager_t *p, bool growing);

// Terminal output goes through the screen: screen_draw(&p->scr, ...) until screen_drawn().

// A source over a text in RAM: ctx points at the text. If the caller's block moves as the text
// grows (realloc), it sets p->src.ctx to the new block before the next pager call (the window
// holds copies of what was read, and the text before the end doesn't change). That is the
// re-pointing rule: ctx stays the pointer to the text, not to a pointer to it.
size_t pager_read_mem(void *ctx, size_t off, char *buf, size_t n);

#endif
