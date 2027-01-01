// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The full-screen host (see fshost.h): one raw-mode shell job, a stack of views, the terminal
// side (fsterm.c) and the one row scratch the views' screens share.

#include "edit/fshost.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "core/heap.h"
#include "core/heaptag.h"

// A block of the host's back to the heap, zeroed first: its terminal buffer and row scratch held
// what the views showed (the editor's text, a mail), and the editor's saves went through the
// buffer.
static void zero_release(void *block, size_t n) {
    volatile unsigned char *p = block;
    while (n--)
        *p++ = 0;
    heap_release(HEAP_EDIT, block);
}

static void host_release(fshost_t *h) {
    if (h->row)
        zero_release(h->row, SCREEN_ROW_BYTES_FOR(h->row_cols));
    zero_release(h, sizeof(*h));
}

// The top view's place. There is always one while the job runs (it ends with the last), and
// never more than FSHOST_DEPTH (fshost_open()); kept in range for the analyzer all the same.
static int top_index(const fshost_t *h) {
    int i = h->depth - 1;
    return i < 0 ? 0 : i >= FSHOST_DEPTH ? FSHOST_DEPTH - 1 : i;
}

static fsview_t *top(fshost_t *h) {
    return &h->stack[top_index(h)];
}

static void push(fshost_t *h, const fsview_ops_t *ops, void *self, screen_t *scr,
                 prompt_t *prompt) {
    screen_set_row(scr, h->row, h->row_cols);
    if (h->rows)
        ops->resize(self, h->rows, h->cols);    // the size known so far; a new view draws whole
    // h->depth: there is room (fshost_open()); kept in range for the analyzer all the same.
    int at = h->depth < 0 ? 0 : h->depth >= FSHOST_DEPTH ? FSHOST_DEPTH - 1 : h->depth;
    h->stack[at] = (fsview_t){ .ops = ops, .self = self, .scr = scr, .prompt = prompt };
    h->depth = at + 1;
}

size_t fshost_size(void) {
    return sizeof(fshost_t) + SCREEN_ROW_BYTES_FOR(FSHOST_COLS);
}

fshost_t *fshost_new(void) {
    fshost_t *h = heap_zalloc_in(HEAP_EDIT, HEAP_INTERNAL, sizeof(fshost_t));
    if (!h)
        return NULL;
    h->row = heap_zalloc_in(HEAP_EDIT, HEAP_INTERNAL, SCREEN_ROW_BYTES_FOR(FSHOST_COLS));
    if (!h->row) {
        host_release(h);
        return NULL;
    }
    h->row_cols = FSHOST_COLS;
    return h;
}

void fshost_discard(fshost_t *h) {
    if (h)
        host_release(h);
}

void fshost_then(fshost_t *h, fshost_then_fn then, void *arg) {
    h->then = then;
    h->then_arg = arg;
}

void fshost_max_rows(fshost_t *h, int rows) {
    h->max_rows = rows < 0 ? 0 : rows;
}

void fshost_run(fshost_t *h, shell_t *sh, const fsview_ops_t *ops, void *self, screen_t *scr,
                prompt_t *prompt) {
    h->sh = sh;
    push(h, ops, self, scr, prompt);
    fsterm_enter(sh, &h->term);
    shell_run_raw(sh, fshost_step, fshost_key, h);
}

// A message on a view's bottom line, drawn with its next frame.
static void say(fsview_t *v, const char *msg) {
    if (!v->prompt)
        return;
    prompt_message(v->prompt, msg);
    screen_changed(v->scr);
}

void fshost_message(fshost_t *h, const char *msg) {
    say(top(h), msg);
}

bool fshost_open(fshost_t *h, const fsview_ops_t *ops, void *self, screen_t *scr,
                 prompt_t *prompt) {
    if (h->depth >= FSHOST_DEPTH) {
        fshost_message(h, "can't open another view: too many open");
        return false;
    }
    // The view under it may have a row cut short in the shared scratch: out whole first.
    fsterm_finish_row(h->sh, top(h)->scr);
    push(h, ops, self, scr, prompt);
    return true;
}

void fshost_close(fshost_t *h, int result) {
    h->closing = true;
    h->result = result;
}

void fshost_say(fshost_t *h, bool failed, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(h->msg, sizeof(h->msg), fmt, ap);
    va_end(ap);
    h->msg_failed = failed;
}

void fshost_wake_on(fshost_t *h, uint32_t classes) {
    h->wake_on |= classes;
}

void fshost_pass_full(fshost_t *h) {
    shell_raw_pass_full(h->sh);
}

void fshost_ask_size(fshost_t *h) {
    fsterm_ask_size(&h->term);
}

void fshost_drop_input(fshost_t *h, uint32_t n, bool rest) {
    (rest ? shell_input_drop : shell_input_lost)(h->sh, n);
}

// The top view, closed: stopped while its screen is still the terminal's, then the screen given
// back (the last view) or the next one shown, then freed. False when it was the last: the host
// is freed too.
static bool pop(fshost_t *h) {
    shell_t *sh = h->sh;
    fsview_t v = *top(h);
    bool last = h->depth == 1;
    h->msg[0] = '\0';
    h->msg_failed = false;
    if (v.ops->stop)
        v.ops->stop(h, v.self, false);
    if (last)
        fsterm_leave(sh, v.scr, false);
    else
        fsterm_finish_row(sh, v.scr);
    v.ops->free(v.self);
    h->depth--;
    h->closing = false;
    if (last) {
        if (h->msg[0])
            shell_eprintf(sh, "%s\n", h->msg);
        if (h->msg_failed)
            shell_job_failed(sh);
        fshost_then_fn then = h->then;
        void *arg = h->then_arg;
        host_release(h);
        return then && then(sh, arg, false);    // true: it started the shell's next job
    }
    fsview_t *under = top(h);
    screen_invalidate(under->scr);
    if (h->msg[0])
        say(under, h->msg);
    if (under->ops->result)
        under->ops->result(h, under->self, h->result);
    return true;
}

// The session is gone: every view stopped from the top down, the screen given back once (on the
// console only, fsterm_leave()), then every view freed. Nothing is said.
static void cancel_all(fshost_t *h) {
    shell_t *sh = h->sh;
    for (int i = top_index(h); i >= 0; i--)
        if (h->stack[i].ops->stop)
            h->stack[i].ops->stop(h, h->stack[i].self, true);
    fsterm_leave(sh, top(h)->scr, true);
    for (int i = top_index(h); i >= 0; i--)
        h->stack[i].ops->free(h->stack[i].self);
    fshost_then_fn then = h->then;
    void *arg = h->then_arg;
    host_release(h);
    if (then)
        then(sh, arg, true);
}

// The terminal is wider than the row scratch the heap had: said on the top view's bottom line,
// once that shows nothing else, so it takes nothing's place: under a question or a text prompt
// it would wait unseen (and a later message would take its place before it showed), and progress
// or what a command just said would be lost. That is the step after the prompt closes or the
// key that clears the line, or the one in which the progress ends. A view without a bottom line
// (watch) draws narrower without a word.
static void say_refused(fshost_t *h, fsview_t *v) {
    if (v->prompt && prompt_shown(v->prompt))
        return;
    char msg[PROMPT_MSG_MAX];
    snprintf(msg, sizeof(msg), "not enough free memory to draw %d columns: using %d",
             h->cols_refused, h->cols);
    say(v, msg);
    h->cols_refused = 0;
}

bool fshost_step(shell_t *sh, void *arg, bool cancel) {
    fshost_t *h = arg;
    if (cancel) {
        cancel_all(h);
        return false;
    }
    if (h->closing)
        return pop(h);                  // the next pass draws the view under it
    fsview_t *v = top(h);
    int depth = h->depth;
    h->wake_on = 0;
    uint64_t due = v->ops->step ? v->ops->step(h, v->self) : FSHOST_NONE;
    if (h->closing)
        return pop(h);
    if (h->depth != depth) {            // its step opened another: that one's first step next
        v = top(h);
        due = FSHOST_NOW;
    }
    if (h->cols_refused)
        say_refused(h, v);
    int waiting = h->log_waiting;
    bool draw = fsterm_step(sh, &h->term, &waiting);
    h->log_waiting = waiting;
    if (v->ops->log_waiting)
        v->ops->log_waiting(v->self, waiting);
    if (draw)
        fsterm_send(sh, &h->term, v->scr);
    shell_raw_ctrl_c_first(sh, v->ops->ctrl_c_first);
    shell_raw_end_key(sh, v->ops->end_key);
    if (v->ops->keys_wait && v->ops->keys_wait(v->self)) {
        fshost_pass_full(h);            // the next pass goes on before it takes a key
        due = FSHOST_NOW;
    }
    // Idle, the frame out: nothing to do before a key, the view's own time or the terminal's
    // (wake-on-event.md §3.4); FSHOST_IDLE_US at most, as any wait without a time of its own.
    // Also while a size question waits for its answer with the frame already out (a resize,
    // Ctrl-L): the answer is a key, and fsterm_due() holds the question's own times.
    if (due != FSHOST_NOW && screen_drawn(v->scr)) {
        uint64_t at = shell_now_us() + FSHOST_IDLE_US;
        uint64_t term = fsterm_due(sh, &h->term);
        if (due < at)
            at = due;
        if (term < at)
            at = term;
        shell_job_wait_event(sh, h->wake_on, at);
    }
    return true;
}

// The row scratch for a terminal `cols` wide, and the width the views draw at: `cols` (the
// screen's limit at most) when the scratch has room for it or a bigger one can be had, else the
// width it has room for. The bigger block is taken before the old one is given back, so a
// refusal leaves a screen that works; and only from above the heap's reserve (the directory
// tables asked for theirs first), as the views sized their own memory from the heap's free
// space before the terminal said how wide it is. The rest of a row cut short is in the old block
// (the top view's: one under it was sent whole when it was covered, fshost_open()), so it goes
// out first. Never smaller: a terminal made narrower is often made wider again.
static int fit_cols(fshost_t *h, int cols) {
    if (cols > SCREEN_COLS_MAX)
        cols = SCREEN_COLS_MAX;
    if (cols <= h->row_cols)
        return cols;
    char *row = heap_alloc_or_reclaim_in(HEAP_EDIT, HEAP_INTERNAL, SCREEN_ROW_BYTES_FOR(cols));
    if (!row)
        return h->row_cols;
    fsterm_finish_row(h->sh, top(h)->scr);
    zero_release(h->row, SCREEN_ROW_BYTES_FOR(h->row_cols));
    h->row = row;
    h->row_cols = cols;
    for (int i = 0; i <= top_index(h); i++)
        screen_set_row(h->stack[i].scr, h->row, h->row_cols);
    return cols;
}

void fshost_key(shell_t *sh, int key, void *arg) {
    fshost_t *h = arg;
    int rows, cols;
    if (h->closing)
        return;
    fsview_t *v = top(h);
    if (fsterm_attached(sh, &h->term, v->scr, key) || fsterm_resized(&h->term, key))
        return;
    if (fsterm_size_key(sh, &h->term, key, &rows, &cols)) {
        if (rows) {
            int wanted = cols > SCREEN_COLS_MAX ? SCREEN_COLS_MAX : cols;
            if (h->max_rows && rows > h->max_rows)
                rows = h->max_rows;         // the program's limit (fshost_max_rows())
            h->rows = rows;
            h->cols = fit_cols(h, cols);
            for (int i = 0; i <= top_index(h); i++)
                h->stack[i].ops->resize(h->stack[i].self, rows, h->cols);
            // The heap had no bigger row scratch: said by the next step that can (say_refused()).
            h->cols_refused = h->cols < wanted ? wanted : 0;
            v = top(h);
            if (v->ops->keys_wait && v->ops->keys_wait(v->self))
                fshost_pass_full(h);        // the new size's work goes before the next key
        }
        return;
    }
    v->ops->key(h, v->self, key);
}
