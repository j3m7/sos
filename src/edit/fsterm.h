// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_FSTERM_H
#define SOS_FSTERM_H

#include <stdbool.h>
#include <stdint.h>

#include "edit/screen.h"
#include "shell/shell.h"

// The terminal side of a full-screen program run as a raw-mode shell job (shell_run_raw): the
// full-screen host (fshost.c) holds the one a job has. It puts the terminal on its alternate
// screen with autowrap off (so a wide character can't push a row onto the next one), asks the
// terminal for its size by moving the cursor to the far corner and asking where it ended up
// (ESC [ 6 n; the answer comes as KEY_CURSOR_POS), sends each frame as the channel's free space
// allows, counts the console's held log messages, and gives the screen back at the end.

typedef struct {
    bool want_size;                 // send the size query when there's room
    bool size_asked;                // ... sent: the next cursor position report is the answer
    uint64_t size_wait_until;       // no drawing before then (unless the answer comes)
    uint64_t size_expires;          // size_asked ends then (Ctrl+F3 sends the same bytes)
    uint64_t resize_at;             // a window change: ask the size then (0: none pending)
    uint64_t resize_by;             // ... and no later than this, while changes keep coming
    uint64_t next_log_check;
    char out[2048];                 // one write's worth of output (SSH takes 2048 a pass)
} fsterm_t;

// On the way in: the alternate screen, autowrap off; the size is asked at the first step.
void fsterm_enter(shell_t *sh, fsterm_t *t);
// Ask the terminal for its size (again).
void fsterm_ask_size(fsterm_t *t);
// A key for the job: true if it was KEY_ATTACHED (the program ignores it): the job's channel is
// a new terminal now, so it is switched to the alternate screen with autowrap off again, asked
// its size (it may differ), and `scr` is redrawn whole once it answers.
bool fsterm_attached(shell_t *sh, fsterm_t *t, screen_t *scr, int key);
// A key for the job: true if it was KEY_RESIZED (the program ignores it): the SSH client's window
// changed size, so the terminal is asked its size again, as for Ctrl-L, and the answer redraws
// the screen. Dragging a window's edge sends a burst of changes: the question waits until they
// have stopped for FSTERM_RESIZE_SETTLE_US, or FSTERM_RESIZE_MAX_US after the first, so a burst
// asks once (or once in that long).
#define FSTERM_RESIZE_SETTLE_US 100000
#define FSTERM_RESIZE_MAX_US    500000
bool fsterm_resized(fsterm_t *t, int key);
// A key for the job: true if it was a cursor position report (the program ignores it), with
// *rows and *cols set if it answers the size query, 0 otherwise.
bool fsterm_size_key(shell_t *sh, fsterm_t *t, int key, int *rows, int *cols);
// Once per pass, before drawing: sends the size query when there's room and no earlier one waits
// for its answer (that answer would be taken for this one's), and on the console counts
// the held log messages into *log_waiting (unchanged elsewhere, or when it isn't time to count).
// False while the first frame waits for the terminal's size.
bool fsterm_step(shell_t *sh, fsterm_t *t, int *log_waiting);
// As much of the next frame as the channel takes without waiting.
void fsterm_send(shell_t *sh, fsterm_t *t, screen_t *scr);
// After fsterm_step(): when it next has something to do without a key (wake-on-event.md §3.4):
// the size query's wait or expiry, a resize to ask about, the console's log count. 0 when it has
// work now (a size query waiting for room); UINT64_MAX for none.
uint64_t fsterm_due(const shell_t *sh, const fsterm_t *t);
// On the way out: a row cut short goes out to its end (so the terminal never sees a cut
// sequence), the bottom row is erased (the prompt goes there on a terminal without an alternate
// screen), the cursor is shown again, autowrap on, back to the shell's screen. With `cancel` (the
// session is gone) only on the console, which cancels a job when it locks itself with the
// terminal possibly still there.
void fsterm_leave(shell_t *sh, screen_t *scr, bool cancel);
// A row of `scr` cut short goes out to its end, whatever the room (as on the way out): before
// another screen draws with the same row scratch (fshost.c), the terminal never sees a cut
// sequence.
void fsterm_finish_row(shell_t *sh, screen_t *scr);

#endif
