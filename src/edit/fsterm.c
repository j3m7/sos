// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The terminal side of a full-screen job (see fsterm.h). It uses the terminal's alternate screen
// (xterm, and most terminals since), so the shell's output is back as it was afterwards.

#include "edit/fsterm.h"

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/log.h"
#include "shell/keys.h"

#define SIZE_WAIT_US    500000      // first frame: wait this long for the terminal's size
#define SIZE_ANSWER_US  3000000     // a cursor position report later than this isn't the answer
#define LOG_CHECK_US    1000000     // how often to count held log messages (console)

// A full-screen program that is a background job (`<line> &` with a command that turns into one,
// docs/design/jobs.md §3.4) has no screen: nothing of it reaches the channel, which is the
// foreground's. It is stopped (or ended) before it draws; on `fg` KEY_ATTACHED draws it whole.
static void out(shell_t *sh, const char *s, size_t n) {
    if (!shell_in_background(sh))
        sh->io->write(sh->ctx, s, (int)n);
}

static void put(shell_t *sh, const char *s) {
    out(sh, s, strlen(s));                          // raw: no newline translation needed
}

void fsterm_enter(shell_t *sh, fsterm_t *t) {
    memset(t, 0, sizeof(*t));
    shell_term_flush(sh);
    put(sh, "\x1b[?1049h\x1b[?7l");
    t->want_size = true;
}

bool fsterm_attached(shell_t *sh, fsterm_t *t, screen_t *scr, int key) {
    if (key != KEY_ATTACHED)
        return false;
    put(sh, "\x1b[?1049h\x1b[?7l");
    t->size_asked = false;              // a question to the old terminal gets no answer
    t->want_size = true;                // no frame before the answer (fsterm_step)
    screen_new_terminal(scr);
    return true;
}

void fsterm_ask_size(fsterm_t *t) {
    t->want_size = true;
}

bool fsterm_resized(fsterm_t *t, int key) {
    if (key != KEY_RESIZED)
        return false;
    uint64_t now = time_us_64();
    if (!t->resize_at)
        t->resize_by = now + FSTERM_RESIZE_MAX_US;
    t->resize_at = now + FSTERM_RESIZE_SETTLE_US;
    if (t->resize_at > t->resize_by)
        t->resize_at = t->resize_by;
    return true;
}

bool fsterm_size_key(shell_t *sh, fsterm_t *t, int key, int *rows, int *cols) {
    if (key != KEY_CURSOR_POS)
        return false;
    *rows = *cols = 0;
    if (t->size_asked) {
        t->size_asked = false;
        t->size_wait_until = 0;
        *rows = sh->in.keys.param[0];
        *cols = sh->in.keys.param[1];
    }
    return true;
}

bool fsterm_step(shell_t *sh, fsterm_t *t, int *log_waiting) {
    uint64_t now = time_us_64();
    if (t->size_asked && now >= t->size_expires)
        t->size_asked = false;
    // Only the console's log is held while a full-screen job runs there (main.c's log hold).
    if (sh->io->console && now >= t->next_log_check) {
        *log_waiting = log_pending();
        t->next_log_check = now + LOG_CHECK_US;
    }
    if (t->resize_at && now >= t->resize_at) {
        t->resize_at = 0;
        t->want_size = true;
    }
    if (t->want_size && !t->size_asked && shell_write_space(sh) >= 32) {
        put(sh, "\x1b[999;999H\x1b[6n");
        t->want_size = false;
        t->size_asked = true;
        t->size_wait_until = now + SIZE_WAIT_US;
        t->size_expires = now + SIZE_ANSWER_US;
    }
    return now >= t->size_wait_until;
}

static void earliest(uint64_t *due, uint64_t at) {
    if (at && at < *due)
        *due = at;
}

uint64_t fsterm_due(const shell_t *sh, const fsterm_t *t) {
    if (t->want_size && !t->size_asked)
        return 0;                       // the query goes out once there's room
    uint64_t due = UINT64_MAX;
    if (t->size_asked) {                // the first frame's wait, while it lasts; the expiry
        if (t->size_wait_until > time_us_64())
            earliest(&due, t->size_wait_until);
        earliest(&due, t->size_expires);
    }
    earliest(&due, t->resize_at);
    if (sh->io->console)
        earliest(&due, t->next_log_check);
    return due;
}

void fsterm_send(shell_t *sh, fsterm_t *t, screen_t *scr) {
    int space;
    while (!screen_drawn(scr) && (space = shell_write_space(sh)) > 0) {
        size_t n = screen_draw(scr, t->out, (size_t)space < sizeof(t->out) ? (size_t)space
                                                                           : sizeof(t->out));
        if (!n)
            break;                          // too little room to make progress: next pass
        out(sh, t->out, n);
    }
}

void fsterm_finish_row(shell_t *sh, screen_t *scr) {
    size_t len;
    const char *rest = screen_finish_row(scr, &len);
    if (rest)
        out(sh, rest, len);
}

void fsterm_leave(shell_t *sh, screen_t *scr, bool cancel) {
    if (cancel && !sh->io->console)
        return;
    fsterm_finish_row(sh, scr);
    char bye[48];
    // Bottom row, erased; the cursor shown again (hidden while a frame draws, and the pager keeps
    // it hidden); autowrap on; back to the shell's screen.
    snprintf(bye, sizeof(bye), "\x1b[%d;1H\x1b[K\x1b[?25h\x1b[?7h\x1b[?1049l", scr->rows);
    put(sh, bye);
}
