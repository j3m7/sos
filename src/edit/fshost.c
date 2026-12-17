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

// The host's block back to the heap, zeroed first: its terminal buffer and row scratch held what
// the views showed (the editor's text, a mail), and the editor's saves went through the buffer.
static void host_release(fshost_t *h) {
    volatile unsigned char *p = (volatile unsigned char *)h;
    for (size_t n = sizeof(*h); n--;)
        *p++ = 0;
    heap_release(HEAP_EDIT, h);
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
    screen_set_row(scr, h->row);
    if (h->rows)
        ops->resize(self, h->rows, h->cols);    // the size known so far; a new view draws whole
    h->stack[h->depth++] = (fsview_t){ .ops = ops, .self = self, .scr = scr, .prompt = prompt };
}

fshost_t *fshost_new(void) {
    return heap_zalloc_in(HEAP_EDIT, HEAP_INTERNAL, sizeof(fshost_t));
}

void fshost_discard(fshost_t *h) {
    if (h)
        host_release(h);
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

void fshost_ask_size(fshost_t *h) {
    fsterm_ask_size(&h->term);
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
        host_release(h);
        return false;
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
    host_release(h);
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
    uint64_t due = v->ops->step ? v->ops->step(h, v->self) : FSHOST_NONE;
    if (h->closing)
        return pop(h);
    if (h->depth != depth) {            // its step opened another: that one's first step next
        v = top(h);
        due = FSHOST_NOW;
    }
    int waiting = h->log_waiting;
    bool draw = fsterm_step(sh, &h->term, &waiting);
    h->log_waiting = waiting;
    if (v->ops->log_waiting)
        v->ops->log_waiting(v->self, waiting);
    if (draw)
        fsterm_send(sh, &h->term, v->scr);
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
        shell_job_wait_until(sh, at);
    }
    return true;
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
            h->rows = rows;
            h->cols = cols;
            for (int i = 0; i <= top_index(h); i++)
                h->stack[i].ops->resize(h->stack[i].self, rows, cols);
        }
        return;
    }
    v->ops->key(h, v->self, key);
}
