// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/edit/fshost.c, the full-screen host (#963): a stack of views on one raw-mode
// job. Fake views stand in for the editor and the pager; the terminal side (fsterm.c) and the
// frame driver (screen.c) are real, over a channel the test reads.

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/heaptag.h"
#include "core/log.h"
#include "edit/fshost.h"
#include "edit/fsterm.h"
#include "edit/screen.h"
#include "shell/keys.h"
#include "shell/shell.h"
#include "test.h"

// --- what the host and fsterm.c use besides -----------------------------------------------------

static uint64_t now;
uint64_t time_us_64(void) {
    return now;
}
uint64_t shell_now_us(void) {
    return now;
}
static int logs_held;                       // the console's held log messages
int log_pending(void) {
    return logs_held;
}
void shell_term_flush(shell_t *sh) {
    (void)sh;
}
static int room;                            // what the channel still takes this pass
static int pass_room = 4096;                // ... at the start of each
int shell_write_space(shell_t *sh) {
    (void)sh;
    return room;
}
static uint64_t wait_at;                    // the job's last wait (0: none)
void shell_job_wait_until(shell_t *sh, uint64_t at_us) {
    (void)sh;
    wait_at = at_us;
}
static char err[512];                       // the shell's error output
static bool failed;
void shell_eprintf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    va_list ap;
    va_start(ap, fmt);
    size_t n = strlen(err);
    vsnprintf(err + n, sizeof(err) - n, fmt, ap);
    va_end(ap);
}
void shell_job_failed(shell_t *sh) {
    (void)sh;
    failed = true;
}
static shell_job_fn job;
static shell_key_fn job_key;
static void *job_arg;
void shell_run_raw(shell_t *sh, shell_job_fn step, shell_key_fn key, void *arg) {
    (void)sh;
    job = step;
    job_key = key;
    job_arg = arg;
}
static int host_blocks;                     // the host's block, while it is held
static heap_class_t host_class = HEAP_FAST;
void *heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n) {
    (void)tag;
    host_class = cls;
    host_blocks++;
    return calloc(1, n);
}
void heap_release(heap_tag_t tag, void *p) {
    (void)tag;
    if (p)
        host_blocks--;
    free(p);
}

// The channel: everything written, and where the last frame left off.
static char screen_out[1 << 16];
static size_t screen_len;
static void out_write(void *ctx, const char *buf, int len) {
    (void)ctx;
    room -= len;
    if (screen_len + (size_t)len < sizeof(screen_out)) {
        memcpy(screen_out + screen_len, buf, (size_t)len);
        screen_len += (size_t)len;
        screen_out[screen_len] = '\0';
    }
}
static const shell_io_t io = {.name = "ssh", .write = out_write};
static const shell_io_t console = {.name = "console", .write = out_write, .console = true};
static shell_t sh;

// --- the fake views ------------------------------------------------------------------------------

// Each draws its name on every row; a key 'q' closes it with the result 'r' sets (else 7), 'o'
// opens the next fake view on top, 's' asks the terminal its size.
typedef struct {
    char name[16];
    screen_t scr;
    char row_text[64];
    int rows, cols;                     // its last resize
    int result;                         // the last result from a view above (-1: none)
    prompt_t prompt;                    // its bottom line: the host's messages
    int keys;
    int log_waiting;
    uint64_t due;                       // what its step returns
    int steps;
    bool close_in_step, open_in_step;   // its next step closes it, or opens another
    int stops, cancelled;
    const char *say;                    // what it says as it closes
    bool fail;
    int close_result;
} fake_t;

#define NFAKE 6
static fake_t fakes[NFAKE];
static int freed[NFAKE];                // each fake's frees
static int nopened;                     // fakes handed out
static int order[16], norder;           // the frees, in order
static char events[64];                 // stops (S<n>) and frees (F<n>), in order

static int index_of(const fake_t *f) {
    return (int)(f - fakes);
}

static void begin(void *ctx) {
    (void)ctx;
}
static size_t render(void *ctx, int r, char *out) {
    fake_t *f = ctx;
    size_t n = screen_row_start(r, out);
    return screen_put(out, n, f->row_text, strlen(f->row_text));
}
static void cursor(void *ctx, int *row, int *col, bool *shown) {
    (void)ctx;
    *row = 1;
    *col = 1;
    *shown = false;
}

static fake_t *new_fake(const char *name);
static const fsview_ops_t fake_ops;

static void fake_key(fshost_t *h, void *self, int key) {
    fake_t *f = self;
    f->keys++;
    if (key == 'q') {
        fshost_close(h, f->close_result);
    } else if (key == 'o') {
        fake_t *g = new_fake("upper");
        if (!fshost_open(h, &fake_ops, g, &g->scr, &g->prompt))
            freed[index_of(g)]++;           // refused: still ours
    } else if (key == 's') {
        fshost_ask_size(h);
    }
}
static uint64_t fake_step(fshost_t *h, void *self) {
    fake_t *f = self;
    f->steps++;
    if (f->close_in_step) {
        f->close_in_step = false;
        fshost_close(h, f->close_result);
    }
    if (f->open_in_step) {
        f->open_in_step = false;
        fake_t *g = new_fake("upper");
        if (!fshost_open(h, &fake_ops, g, &g->scr, &g->prompt))
            freed[index_of(g)]++;
    }
    return f->due;
}
static void fake_resize(void *self, int rows, int cols) {
    fake_t *f = self;
    f->rows = rows;
    f->cols = cols;
    screen_resize(&f->scr, rows, cols);
}
static void fake_log(void *self, int n) {
    ((fake_t *)self)->log_waiting = n;
}
static void fake_result(fshost_t *h, void *self, int result) {
    (void)h;
    ((fake_t *)self)->result = result;
}
static void fake_stop(fshost_t *h, void *self, bool cancel) {
    fake_t *f = self;
    f->stops++;
    f->cancelled += cancel;
    snprintf(events + strlen(events), sizeof(events) - strlen(events), "S%d", index_of(f));
    if (f->say)
        fshost_say(h, f->fail, "%s: %s", f->name, f->say);
}
static void fake_free(void *self) {
    fake_t *f = self;
    freed[index_of(f)]++;
    order[norder++] = index_of(f);
    snprintf(events + strlen(events), sizeof(events) - strlen(events), "F%d", index_of(f));
}
static const fsview_ops_t fake_ops = {
    .key = fake_key,
    .step = fake_step,
    .resize = fake_resize,
    .log_waiting = fake_log,
    .result = fake_result,
    .stop = fake_stop,
    .free = fake_free,
};

static fake_t *new_fake(const char *name) {
    fake_t *f = &fakes[nopened++];
    memset(f, 0, sizeof(*f));
    snprintf(f->name, sizeof(f->name), "%s", name);
    snprintf(f->row_text, sizeof(f->row_text), "<%s>", name);
    f->result = -1;
    f->close_result = 7;
    f->due = FSHOST_NONE;
    screen_init(&f->scr, begin, render, cursor, f);
    return f;
}

// --- helpers -------------------------------------------------------------------------------------

#define MS 1000u

static fshost_t *host(void) {
    return job_arg;
}

// A pass of the main loop: the job's step. False once the job has ended.
static bool pass(void) {
    wait_at = 0;
    room = pass_room;
    bool more = job(&sh, job_arg, false);
    if (!more)
        job = NULL;
    return more;
}

static void key(int k) {
    job_key(&sh, k, job_arg);
}

// The terminal answers the size question.
static void answer_size(unsigned short rows, unsigned short cols) {
    sh.in.keys.param[0] = rows;
    sh.in.keys.param[1] = cols;
    key(KEY_CURSOR_POS);
}

// The bottom view started on `on`, the size answered, the first frame out.
static fake_t *start_on(const shell_io_t *on) {
    memset(&sh, 0, sizeof(sh));
    sh.io = on;
    events[0] = '\0';
    logs_held = 0;
    memset(freed, 0, sizeof(freed));
    nopened = norder = 0;
    screen_len = 0;
    screen_out[0] = '\0';
    err[0] = '\0';
    failed = false;
    pass_room = 4096;
    now = 1000 * MS;
    host_blocks = 0;
    fake_t *f = new_fake("base");
    fshost_t *h = fshost_new();
    CHECK(h != NULL);
    CHECK_EQ(host_class, HEAP_INTERNAL);    // the editor's saves go through it to the card
    fshost_run(h, &sh, &fake_ops, f, &f->scr, &f->prompt);
    CHECK(job != NULL);
    pass();                             // the size question goes out
    answer_size(24, 80);
    pass();                             // the first frame
    CHECK(screen_drawn(&f->scr));
    return f;
}

static fake_t *start(void) {
    return start_on(&io);
}

static bool shows(const char *s) {
    return strstr(screen_out, s) != NULL;
}

// --- tests ---------------------------------------------------------------------------------------

// One view opens another and gets its result back; the one under it is redrawn whole.
TEST(a_view_opens_another_and_gets_its_result) {
    fake_t *base = start();
    key('o');
    CHECK_EQ(fshost_depth(host()), 2);
    fake_t *up = &fakes[1];
    CHECK_EQ(up->rows, 24);                 // laid out for the size known so far
    CHECK_EQ(up->cols, 80);
    screen_len = 0;
    pass();
    CHECK(shows("<upper>"));
    CHECK(!shows("<base>"));
    key('x');
    CHECK_EQ(up->keys, 1);                  // 'o' went to the base, 'x' to the top
    CHECK_EQ(base->keys, 1);
    up->close_result = 42;
    key('q');
    key('y');                               // after the close: dropped
    CHECK_EQ(up->keys, 2);
    CHECK(pass());                          // the close
    CHECK_EQ(freed[1], 1);
    CHECK_EQ(up->stops, 1);
    CHECK_EQ(base->result, 42);
    CHECK_EQ(fshost_depth(host()), 1);
    screen_len = 0;
    pass();
    CHECK(shows("\x1b[2J"));                // cleared, and drawn whole
    CHECK(shows("<base>"));
    key('q');
    CHECK(!pass());
    CHECK_EQ(freed[0], 1);
    CHECK_EQ(host_blocks, 0);
    CHECK(shows("\x1b[?1049l"));            // the shell's screen again
}

// A new size reaches every view on the stack, so one uncovered later is already laid out for it.
TEST(a_new_size_reaches_every_view) {
    fake_t *base = start();
    key('o');
    fake_t *up = &fakes[1];
    key(KEY_RESIZED);
    now += FSHOST_IDLE_US;
    pass();                                 // the question again
    answer_size(30, 100);
    CHECK_EQ(base->rows, 30);
    CHECK_EQ(base->cols, 100);
    CHECK_EQ(up->rows, 30);
    CHECK_EQ(up->cols, 100);
    key('q');
    pass();
    key('q');
    CHECK(!pass());
}

// The stack is full: the open is refused, the reason in the top view's message line, and that
// view stays.
TEST(an_open_on_a_full_stack_is_refused) {
    start();
    for (int i = 1; i < FSHOST_DEPTH; i++)
        key('o');
    CHECK_EQ(fshost_depth(host()), FSHOST_DEPTH);
    fake_t *top = &fakes[FSHOST_DEPTH - 1];
    pass();                                 // its frame is out: only the message can dirty it
    CHECK(screen_drawn(&top->scr));
    key('o');
    CHECK_EQ(fshost_depth(host()), FSHOST_DEPTH);
    CHECK(strstr(top->prompt.msg, "too many") != NULL);
    CHECK(!screen_drawn(&top->scr));        // and it is drawn with the next frame
    CHECK_EQ(freed[FSHOST_DEPTH], 1);       // the refused one, given back by its opener
    job(&sh, job_arg, true);
    CHECK_EQ(host_blocks, 0);
}

// The session ends: every view is stopped from the top down, then freed from the top down;
// nothing is said, even by a view that had something to say.
TEST(a_cancel_stops_and_frees_every_view_from_the_top) {
    fake_t *base = start();
    key('o');
    key('o');
    base->say = "should not be said";
    CHECK(!job(&sh, job_arg, true));
    for (int i = 0; i < 3; i++) {
        CHECK_EQ(fakes[i].stops, 1);
        CHECK_EQ(fakes[i].cancelled, 1);
        CHECK_EQ(freed[i], 1);
    }
    CHECK(!strcmp(events, "S2S1S0F2F1F0"));    // every stop before any free
    CHECK_EQ(err[0], '\0');
    CHECK(!failed);
    CHECK_EQ(host_blocks, 0);
}

// The last view's closing message goes to the shell once the screen is given back, and fails the
// command; a view above another says it in the next one's message line instead.
TEST(a_closing_message_goes_where_it_can_be_read) {
    fake_t *base = start();
    key('o');
    fake_t *up = &fakes[1];
    up->say = "it stopped";
    key('q');
    pass();
    CHECK(!strcmp(base->prompt.msg, "upper: it stopped"));
    CHECK(!failed);
    CHECK_EQ(err[0], '\0');
    base->say = "no more";
    base->fail = true;
    key('q');
    size_t before = screen_len;
    CHECK(!pass());
    CHECK(!strcmp(err, "base: no more\n"));
    CHECK(failed);
    // Said after the screen was given back.
    CHECK(strstr(screen_out + before, "\x1b[?1049l") != NULL);
}

// The host waits for the earliest of the top view's own time, the terminal's and the idle cap;
// not at all while the view has work now.
TEST(the_wait_is_the_earliest_due_time) {
    fake_t *base = start();
    base->due = now + 300 * MS;
    pass();
    CHECK_EQ(wait_at, now + 300 * MS);
    base->due = FSHOST_NONE;
    pass();
    CHECK_EQ(wait_at, now + FSHOST_IDLE_US);
    base->due = FSHOST_NOW;
    pass();
    CHECK_EQ(wait_at, 0u);
    // A view below isn't stepped: only the top one's time counts.
    base->due = now + 10 * MS;
    key('o');
    int steps = base->steps;
    pass();
    CHECK_EQ(base->steps, steps);
    CHECK_EQ(wait_at, now + FSHOST_IDLE_US);    // the top one's: none of its own
    job(&sh, job_arg, true);
}

// The views share one row scratch. A row cut short (the channel had less room than the row) goes
// out to its end before another view draws, so the terminal never sees a cut sequence.
TEST(a_row_cut_short_goes_out_whole_before_another_view_draws) {
    fake_t *base = start();
    memset(base->row_text, 'b', 60);
    base->row_text[60] = '\0';
    screen_changed(&base->scr);
    pass_room = 30;                         // less than a row
    screen_len = 0;
    pass();
    CHECK(base->scr.row_sent < base->scr.row_len);  // cut part way
    size_t cut = screen_len;
    key('o');                               // the rest of it, before the new view
    CHECK_EQ(base->scr.row_sent, base->scr.row_len);
    CHECK(screen_len > cut);
    size_t bs = 0;
    for (size_t i = 0; i < screen_len; i++)
        bs += screen_out[i] == 'b';
    CHECK_EQ(bs, 60u);                      // the whole row
    pass_room = 4096;
    pass();
    CHECK(shows("<upper>"));
    job(&sh, job_arg, true);
}

// A new terminal (an SSH shell attached again) is the host's: the top view's screen is redrawn
// whole, and the key doesn't reach the view.
TEST(a_new_terminal_redraws_the_top_view) {
    fake_t *base = start();
    key('o');
    fake_t *up = &fakes[1];
    pass();
    int keys = up->keys;
    key(KEY_ATTACHED);
    CHECK_EQ(up->keys, keys);
    pass();                                 // the size question
    answer_size(24, 80);
    screen_len = 0;
    pass();
    CHECK(shows("\x1b[2J"));
    CHECK(shows("<upper>"));
    CHECK_EQ(base->keys, 1);
    job(&sh, job_arg, true);
}

// The console's held log count goes to the top view; a view below isn't told until it's on top.
TEST(the_log_count_goes_to_the_top_view) {
    fake_t *base = start_on(&console);
    key('o');
    fake_t *up = &fakes[1];
    logs_held = 3;
    now += FSHOST_IDLE_US;                  // the next count is due
    base->log_waiting = -1;
    pass();
    CHECK_EQ(up->log_waiting, 3);
    CHECK_EQ(base->log_waiting, -1);
    key('q');
    pass();                                 // the close
    pass();
    CHECK_EQ(base->log_waiting, 3);
    job(&sh, job_arg, true);
}

// A view closes from its own step (watch's refused run): it's closed in that same step, and the
// one under it is shown.
TEST(a_view_can_close_from_its_step) {
    fake_t *base = start();
    key('o');
    fake_t *up = &fakes[1];
    pass();
    up->close_in_step = true;
    up->close_result = 5;
    CHECK(pass());
    CHECK_EQ(freed[1], 1);
    CHECK_EQ(base->result, 5);
    screen_len = 0;
    pass();
    CHECK(shows("<base>"));
    base->close_in_step = true;
    CHECK(!pass());                         // the last: the job ends
    CHECK_EQ(host_blocks, 0);
}

// A view opened from a step gets its first step at once: no wait on the opener's time.
TEST(a_view_opened_from_a_step_is_stepped_next) {
    fake_t *base = start();
    base->due = FSHOST_NONE;
    base->open_in_step = true;
    pass();
    CHECK_EQ(fshost_depth(host()), 2);
    CHECK_EQ(wait_at, 0u);
    pass();
    CHECK_EQ(fakes[1].steps, 1);
    job(&sh, job_arg, true);
}

// A row the closing view had cut short goes out whole before the view under it draws.
TEST(a_row_cut_short_goes_out_whole_when_a_view_closes) {
    start();
    key('o');
    fake_t *up = &fakes[1];
    pass();
    memset(up->row_text, 'u', 60);
    up->row_text[60] = '\0';
    screen_changed(&up->scr);
    pass_room = 30;
    pass();
    CHECK(up->scr.row_sent < up->scr.row_len);
    key('q');
    screen_len = 0;
    pass_room = 0;                          // the rest goes out whatever the room
    pass();                                 // the close
    size_t us = 0;
    for (size_t i = 0; i < screen_len; i++)
        us += screen_out[i] == 'u';
    CHECK(us > 0);
    CHECK_EQ(freed[1], 1);
    pass_room = 4096;
    job(&sh, job_arg, true);
}

// The terminal's own time (a resize's question) comes before the view's: the wait is the
// earlier one. With the frame out and a question waiting for its answer, it still waits.
TEST(the_terminal_time_can_come_first) {
    fake_t *base = start();
    base->due = now + 800 * MS;
    key(KEY_RESIZED);
    pass();
    CHECK_EQ(wait_at, now + FSTERM_RESIZE_SETTLE_US);
    now += FSTERM_RESIZE_SETTLE_US;
    pass();                                 // the question goes out; the frame is still out
    CHECK(wait_at != 0u);
    CHECK(wait_at <= now + 800 * MS);
    answer_size(24, 80);
    job(&sh, job_arg, true);
}

TEST_MAIN(
    RUN(a_view_opens_another_and_gets_its_result);
    RUN(a_new_size_reaches_every_view);
    RUN(an_open_on_a_full_stack_is_refused);
    RUN(a_cancel_stops_and_frees_every_view_from_the_top);
    RUN(a_closing_message_goes_where_it_can_be_read);
    RUN(the_wait_is_the_earliest_due_time);
    RUN(a_row_cut_short_goes_out_whole_before_another_view_draws);
    RUN(a_new_terminal_redraws_the_top_view);
    RUN(the_log_count_goes_to_the_top_view);
    RUN(a_view_can_close_from_its_step);
    RUN(a_view_opened_from_a_step_is_stepped_next);
    RUN(a_row_cut_short_goes_out_whole_when_a_view_closes);
    RUN(the_terminal_time_can_come_first);
)
