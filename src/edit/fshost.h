// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_FSHOST_H
#define SOS_FSHOST_H

#include <stdbool.h>
#include <stdint.h>

#include "edit/fsterm.h"
#include "edit/prompt.h"
#include "edit/screen.h"
#include "shell/shell.h"

// The full-screen host (#963): one raw-mode shell job (shell_run_raw) that holds a small stack
// of views, so one full-screen program can open another and get back to where it was (no command
// does now: the firmware's mail reader did). Keys go to the top view; when it closes, the view
// under it gets its result and is redrawn whole. The host owns the terminal side (fsterm.c) and
// the one row scratch every view's screen draws with (only the top view draws), sized to the
// terminal's width (#1332). `edit`, `more`, `man`, the pipe pager and `watch` are one-view users
// of it.
//
// A view is the program's own state (`self`, its own memory), its screen, its bottom line
// (prompt.h, where the host puts what it has to say), and these callbacks.

#define FSHOST_DEPTH   4                // views on the stack at most
#define FSHOST_IDLE_US 1000000u         // the longest wait between steps (wake-on-event.md §3.4)
#define FSHOST_MSG_MAX (SHELL_LINE_MAX + 128)   // a closing view's message: watch's holds its line
// The columns the row scratch starts with room for: a screen's width before the terminal has
// said its own.
#define FSHOST_COLS    SCREEN_COLS_START

// What a view's step says about its next work without a key: now, or no time of its own.
#define FSHOST_NOW  0
#define FSHOST_NONE UINT64_MAX

// What the program does once its last view has closed and the screen is the shell's again, from
// the host's step: start its next job (shell_run_job) and return true, or return false to end
// the job there. If the session ends instead, it is called with `cancel` after the views are
// freed, to end what it would have run (its result is then ignored).
typedef bool (*fshost_then_fn)(shell_t *sh, void *arg, bool cancel);

typedef struct fshost fshost_t;

typedef struct {
    // Ctrl-C ends the view or what it does: one typed behind keys that wait overtakes them, and they
    // are dropped (shell_raw_ctrl_c_first()). Not the editor's, where Ctrl-C copies.
    bool ctrl_c_first;
    char end_key;                       // the same for another key, where Ctrl-C is the view's own (0: none)
    // A key (keys.h) for the top view. The host has taken the terminal's own keys (a new
    // terminal, a resize, the size answer) first.
    void (*key)(fshost_t *h, void *self, int key);
    // Once a pass, while on top, before the frame: its work without a key (a command it follows,
    // a scan). Returns when it next has such work (shell_now_us()'s clock): FSHOST_NOW,
    // a time, or FSHOST_NONE. NULL: FSHOST_NONE.
    uint64_t (*step)(fshost_t *h, void *self);
    // Asked after the step and the frame: true when it has work that must go on before it takes
    // another key (the pager's frame or page move, part done). NULL: never.
    bool (*keys_wait)(void *self);
    // The terminal's size (the answer to the size query): every view, so one uncovered later is
    // laid out for it.
    void (*resize)(void *self, int rows, int cols);
    // The console's held log messages, for its status row (while on top). NULL: not shown.
    void (*log_waiting)(void *self, int n);
    // The view above it closed with this result. NULL: ignored.
    void (*result)(fshost_t *h, void *self, int result);
    // It is closing: end what it runs (the pager's command, watch's run) while its screen is still
    // the terminal's. `cancel`: the session is gone. NULL: nothing to end.
    void (*stop)(fshost_t *h, void *self, bool cancel);
    // After stop and after its screen is gone: free everything (its state included).
    void (*free)(void *self);
} fsview_ops_t;

typedef struct {
    const fsview_ops_t *ops;
    void *self;
    screen_t *scr;                      // the view's screen (in its own state)
    prompt_t *prompt;                   // its bottom line, for the host's messages (NULL: dropped)
} fsview_t;

struct fshost {
    shell_t *sh;
    fsterm_t term;
    fsview_t stack[FSHOST_DEPTH];
    int depth;
    bool closing;                       // the top view asked to close (fshost_close)
    int result;                         // ... with this, for the view under it
    // The views' size, once the terminal has answered (else 0): the terminal's, its width cut
    // to row_cols and its rows to max_rows.
    int rows, cols;
    int max_rows;                       // fshost_max_rows(): 0, no limit of the program's own
    int log_waiting;
    uint32_t wake_on;                   // fshost_wake_on(), for the wait after this step
    char msg[FSHOST_MSG_MAX];           // what the last closing view said (fshost_say)
    bool msg_failed;                    // ... and that the command failed with it
    // The one row scratch every view's screen draws with: a block of its own with room for
    // row_cols columns (SCREEN_ROW_BYTES_FOR()), FSHOST_COLS at first. A wider terminal gets a
    // bigger one when its size arrives, if the heap has one above its reserve; if not, the views
    // stay row_cols wide, and the next size answer asks again. It never shrinks.
    char *row;
    int row_cols;
    // The width last refused, still to be said (0: none): on the top view's bottom line, once
    // it shows nothing else (a question, a message, progress). A view without a bottom line
    // (watch) draws narrower without a word.
    int cols_refused;
    // What runs once the last view has closed (fshost_then()); NULL: the job ends.
    fshost_then_fn then;
    void *then_arg;
};

// The host's memory (two blocks, about 4 KB with the row scratch of an 80-column terminal, about
// 9 KB at the widest; internal RAM: the editor's saves go through its terminal buffer to the
// card), taken before the first view's own, so what a view sizes from the heap's free space (the
// editor's text, the pager's window) is counted without it. NULL if short. A bigger row scratch
// comes later, with the terminal's size, after the views have taken theirs: only from what the
// heap has above its reserve (heap_alloc_or_reclaim_in()).
fshost_t *fshost_new(void);
// What fshost_new() takes, all of it SRAM.
size_t fshost_size(void);
// Start the job with `self` as its first view, on the shell's terminal.
// `prompt`: the view's bottom line, where the host's messages go (an open refused, what a view
// above said as it closed); NULL for a view without one, which drops them.
void fshost_run(fshost_t *h, shell_t *sh, const fsview_ops_t *ops, void *self, screen_t *scr,
                prompt_t *prompt);
// Set it before fshost_run(): a program that opened the screen from a job of its own (a Lua
// script's, sos.screen) goes on with that job.
void fshost_then(fshost_t *h, fshost_then_fn then, void *arg);
// A host that won't run (the first view couldn't start): given back. NULL is ignored.
void fshost_discard(fshost_t *h);
// The most rows of the terminal the host's views use, every one of them (0: the terminal's, up
// to SCREEN_ROWS_MAX as for any screen): for a program whose memory grows with its rows. A
// taller terminal is used from its top, the rows below left blank. It cuts the sizes that arrive
// after it is set, so set it before fshost_run().
void fshost_max_rows(fshost_t *h, int rows);

// Open a view on top of the current one (from a view's key or step). False, with the reason in
// the current view's message line, if the stack is full: `self` is still the caller's.
bool fshost_open(fshost_t *h, const fsview_ops_t *ops, void *self, screen_t *scr,
                 prompt_t *prompt);

// The top view is done (from its key or step): after this callback, it is stopped, its screen
// given back (or the next one shown), freed, and the view under it gets `result`. Keys meanwhile
// are dropped. Once only per view.
void fshost_close(fshost_t *h, int result);

// From a closing view's stop: what to say. On the bottom view, after the terminal is the shell's
// again, on the shell's error output (and with `failed` the command fails); on a view above
// another, in the next one's message line.
void fshost_say(fshost_t *h, bool failed, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

// From a view's key: it has done a pass's work, and the keys after this one wait for the next
// pass (shell_raw_pass_full()).
void fshost_pass_full(fshost_t *h);

// Ask the terminal for its size again (Ctrl-L, a view's "resize").
void fshost_ask_size(fshost_t *h);
// From a view's stop: `n` keys were lost; with `rest`, what comes behind them is dropped too (shell_input_drop()).
void fshost_drop_input(fshost_t *h, uint32_t n, bool rest);
// From a view's step that has nothing to do now: a wake of these classes (core/loopwake.h) steps it before its time.
void fshost_wake_on(fshost_t *h, uint32_t classes);
// A message on the top view's bottom line (its prompt_t), until the next key.
void fshost_message(fshost_t *h, const char *msg);
// The shell the host runs on.
static inline shell_t *fshost_shell(const fshost_t *h) {
    return h->sh;
}
// Views on the stack (1 while only the first one is open).
static inline int fshost_depth(const fshost_t *h) {
    return h->depth;
}

// The job's two callbacks (shell_run_raw), for tests.
bool fshost_step(shell_t *sh, void *arg, bool cancel);
void fshost_key(shell_t *sh, int key, void *arg);

#endif
