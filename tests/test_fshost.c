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
static uint32_t wait_on;
void shell_job_wait_event(shell_t *sh, uint32_t on, uint64_t at_us) {
    wait_on = on;
    shell_job_wait_until(sh, at_us);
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
void shell_raw_pass_full(shell_t *sh) { (void)sh; }
void shell_input_drop(shell_t *sh, uint32_t n) { (void)sh; (void)n; }
void shell_input_lost(shell_t *sh, uint32_t n) { (void)sh; (void)n; }
static char end_key;
void shell_raw_end_key(shell_t *sh, char c) { (void)sh; end_key = c; }
void shell_raw_ctrl_c_first(shell_t *sh, bool on) { (void)sh; (void)on; }
void shell_run_raw(shell_t *sh, shell_job_fn step, shell_key_fn key, void *arg) {
    (void)sh;
    job = step;
    job_key = key;
    job_arg = arg;
}
// What the program does after its last view (fshost_then()): counted, and it says whether it
// started a job of its own.
static int then_steps, then_cancels;
static bool then_starts;
static bool then_step(shell_t *s, void *arg, bool cancel) {
    (void)s;
    CHECK(arg == &then_steps);
    then_steps++;
    then_cancels += cancel;
    return then_starts;
}
// The host's blocks (itself and its row scratch), each of exactly the bytes asked for, so the
// sanitizer catches a row that outgrows the scratch.
#define NBLOCK 8
static struct {
    void *p;
    size_t n;
} blocks[NBLOCK];
static int host_blocks;                     // blocks held
static int host_allocs;                     // blocks asked for, refused ones too
static heap_class_t host_class = HEAP_FAST; // the class of the last one asked for
static size_t refuse_over;                  // refuse a block bigger than this (0: none)
static int refuse_nth;                      // refuse the nth block asked for from now (0: none)
static int released_dirty;                  // blocks given back with something still in them
static size_t last_released;                // the size of the last block given back
static int reserved_allocs;                 // ... of them, those that keep the heap's reserve
static void *take(heap_tag_t tag, heap_class_t cls, size_t n, int fill) {
    CHECK_EQ(tag, HEAP_EDIT);
    host_class = cls;
    host_allocs++;
    if (refuse_over && n > refuse_over)
        return NULL;
    if (refuse_nth && !--refuse_nth)
        return NULL;
    for (int i = 0; i < NBLOCK; i++)
        if (!blocks[i].p) {
            blocks[i].p = malloc(n);
            if (!blocks[i].p)
                abort();
            memset(blocks[i].p, fill, n);
            blocks[i].n = n;
            host_blocks++;
            return blocks[i].p;
        }
    abort();
}
void *heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n) {
    return take(tag, cls, n, 0);
}
// Only from above the heap's reserve, on the board (heaptag.h); not zeroed.
void *heap_alloc_or_reclaim_in(heap_tag_t tag, heap_class_t cls, size_t n) {
    reserved_allocs++;
    return take(tag, cls, n, 0x5a);
}
void heap_release(heap_tag_t tag, void *p) {
    CHECK_EQ(tag, HEAP_EDIT);
    for (int i = 0; i < NBLOCK; i++)
        if (p && blocks[i].p == p) {
            for (size_t k = 0; k < blocks[i].n; k++)
                if (((const unsigned char *)p)[k]) {
                    released_dirty++;
                    break;
                }
            last_released = blocks[i].n;
            blocks[i].p = NULL;
            host_blocks--;
            free(p);
            return;
        }
    CHECK(!p);                              // only what was taken
}
// The size of the block at p (0: not one held).
static size_t block_size(const void *p) {
    for (int i = 0; i < NBLOCK; i++)
        if (p && blocks[i].p == p)
            return blocks[i].n;
    return 0;
}

// The channel: everything written, and where the last frame left off.
static char screen_out[1 << 18];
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
    bool fill;                          // its rows take every byte a row of its width may
    int rows, cols;                     // its last resize
    int result;                         // the last result from a view above (-1: none)
    prompt_t prompt;                    // its bottom line: the host's messages
    int keys;
    int log_waiting;
    uint64_t due;                       // what its step returns
    int steps;
    uint32_t wakes;
    int frames;                         // frames started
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
    ((fake_t *)ctx)->frames++;
}
static size_t render(void *ctx, int r, char *out) {
    fake_t *f = ctx;
    size_t n = screen_row_start(r, out);
    if (f->fill) {
        memset(out + n, 'x', SCREEN_ROW_BYTES_FOR(f->scr.cols) - n);
        return SCREEN_ROW_BYTES_FOR(f->scr.cols);
    }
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
    if (f->wakes) {                         // in two calls: both count
        fshost_wake_on(h, f->wakes & 4);
        fshost_wake_on(h, f->wakes & ~4u);
    }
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
    .end_key = 0x1c,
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
    CHECK_EQ(host_blocks, 0);               // the last test gave everything back
    CHECK_EQ(released_dirty, 0);            // ... zeroed
    host_allocs = 0;
    reserved_allocs = 0;
    refuse_over = 0;
    refuse_nth = 0;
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
    CHECK_EQ(end_key, 0x1c);                // the top view's, for the shell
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
    base->wakes = 5;
    pass();
    CHECK_EQ(wait_at, now + FSHOST_IDLE_US);
    CHECK_EQ(wait_on, 5u);
    base->wakes = 0;                            // for one wait
    pass();
    CHECK_EQ(wait_on, 0u);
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

// --- the row scratch's size (#1332) --------------------------------------------------------------

static void resize_to(unsigned short rows, unsigned short cols) {
    key(KEY_RESIZED);
    now += FSHOST_IDLE_US;
    pass();                                 // the question again
    answer_size(rows, cols);
}

// Passes until the top view's frame is out.
static void draw_all(fake_t *f) {
    for (int i = 0; i < 1000 && !screen_drawn(&f->scr); i++)
        pass();
    CHECK(screen_drawn(&f->scr));
}

static size_t count(char c) {
    size_t n = 0;
    for (size_t i = 0; i < screen_len; i++)
        n += screen_out[i] == c;
    return n;
}

// The host starts with a row scratch for 80 columns, a block of its own beside the host's, and
// both go back zeroed. A view's rows may take every byte their width allows.
TEST(the_row_scratch_starts_at_80_columns) {
    fake_t *base = start();
    fshost_t *h = host();
    CHECK_EQ(host_blocks, 2);
    CHECK_EQ(reserved_allocs, 0);           // taken before the views size their own memory
    CHECK_EQ(h->row_cols, 80);
    CHECK_EQ(block_size(h->row), SCREEN_ROW_BYTES_FOR(80));
    CHECK_EQ(block_size(h->row), 1300u);
    CHECK(block_size(h) < 4096);            // the host without its scratch
    CHECK(base->scr.row == h->row);
    CHECK_EQ(base->scr.row_cols, 80);
    base->fill = true;
    screen_changed(&base->scr);
    screen_len = 0;
    draw_all(base);
    // every row whole, less its positioning (9 bytes on rows 1 to 9, 10 from there)
    CHECK_EQ(count('x'), 24 * SCREEN_ROW_BYTES_FOR(80) - (9 * 9 + 15 * 10));
    key('q');
    CHECK(!pass());
    CHECK_EQ(host_blocks, 0);
    CHECK_EQ(released_dirty, 0);
}

// No block for the scratch: no host, and its own block is given back.
TEST(a_host_without_a_row_scratch_is_not_made) {
    start();
    job(&sh, job_arg, true);
    CHECK_EQ(host_blocks, 0);
    host_allocs = 0;
    refuse_nth = 2;                         // the host's own, then the scratch: refused
    CHECK(fshost_new() == NULL);
    CHECK_EQ(host_allocs, 2);
    CHECK_EQ(host_blocks, 0);
    CHECK_EQ(released_dirty, 0);
    refuse_nth = 1;                         // not even the host's own
    CHECK(fshost_new() == NULL);
    CHECK_EQ(host_allocs, 3);
    CHECK_EQ(host_blocks, 0);
    fshost_t *h = fshost_new();             // and with both, one that is never run
    CHECK(h != NULL);
    CHECK_EQ(host_blocks, 2);
    fshost_discard(h);
    CHECK_EQ(host_blocks, 0);
    CHECK_EQ(released_dirty, 0);
}

// A wider terminal: a bigger scratch for every view on the stack, the old one given back zeroed,
// and rows of the new width fit.
TEST(a_wider_terminal_gets_a_bigger_row_scratch) {
    fake_t *base = start();
    key('o');
    fake_t *up = &fakes[1];
    pass();
    fshost_t *h = host();
    last_released = 0;
    resize_to(30, 200);
    CHECK_EQ(h->row_cols, 200);
    CHECK_EQ(block_size(h->row), SCREEN_ROW_BYTES_FOR(200));
    CHECK_EQ(reserved_allocs, 1);           // after the views' own memory: above the reserve only
    CHECK_EQ(host_class, HEAP_INTERNAL);
    CHECK_EQ(last_released, SCREEN_ROW_BYTES_FOR(80));
    CHECK_EQ(released_dirty, 0);
    CHECK_EQ(host_blocks, 2);
    CHECK_EQ(up->cols, 200);
    CHECK_EQ(base->cols, 200);
    CHECK_EQ(up->scr.cols, 200);
    CHECK_EQ(base->scr.cols, 200);
    CHECK(up->scr.row == h->row);
    CHECK(base->scr.row == h->row);         // the covered view too: it draws when uncovered
    CHECK_EQ(up->prompt.msg[0], '\0');
    up->fill = base->fill = true;
    screen_len = 0;
    draw_all(up);
    CHECK(count('x') > 30 * (SCREEN_ROW_BYTES_FOR(200) - 12));
    key('q');
    pass();                                 // the close
    draw_all(base);                         // drawn whole at the new width
    key('o');                               // a view opened now is as wide
    CHECK_EQ(fakes[2].cols, 200);
    CHECK(fakes[2].scr.row == h->row);
    CHECK_EQ(fakes[2].scr.row_cols, 200);
    job(&sh, job_arg, true);
    CHECK_EQ(host_blocks, 0);
    CHECK_EQ(released_dirty, 0);
}

// A terminal wider than a screen can be: the scratch of the widest screen, no more.
TEST(the_row_scratch_stops_at_the_widest_screen) {
    fake_t *base = start();
    fshost_t *h = host();
    resize_to(50, 1000);
    CHECK_EQ(h->row_cols, SCREEN_COLS_MAX);
    CHECK_EQ(block_size(h->row), SCREEN_ROW_BYTES);
    CHECK_EQ(base->cols, SCREEN_COLS_MAX);
    CHECK_EQ(base->prompt.msg[0], '\0');    // the screen's limit, not the heap's: nothing to say
    base->fill = true;
    draw_all(base);
    job(&sh, job_arg, true);
    CHECK_EQ(released_dirty, 0);
}

// The heap has no bigger block: the old scratch stays, the views get the new height at the old
// width, the top one says why, and the screen still draws. The next size answer asks again.
TEST(a_bigger_row_scratch_refused_keeps_the_old_width) {
    fake_t *base = start();
    key('o');
    fake_t *up = &fakes[1];
    pass();
    fshost_t *h = host();
    const char *row = h->row;
    refuse_over = SCREEN_ROW_BYTES_FOR(80);
    resize_to(30, 200);
    CHECK(h->row == row);
    CHECK_EQ(h->row_cols, 80);
    CHECK_EQ(host_blocks, 2);
    CHECK_EQ(up->rows, 30);
    CHECK_EQ(up->cols, 80);
    CHECK_EQ(base->rows, 30);
    CHECK_EQ(base->cols, 80);
    CHECK_EQ(reserved_allocs, 1);
    CHECK_EQ(up->prompt.msg[0], '\0');      // said by the next step
    CHECK_EQ(h->cols_refused, 200);
    draw_all(up);
    CHECK(!strcmp(up->prompt.msg, "not enough free memory to draw 200 columns: using 80"));
    CHECK_EQ(base->prompt.msg[0], '\0');
    CHECK_EQ(h->cols_refused, 0);           // once
    up->fill = true;
    screen_changed(&up->scr);
    screen_len = 0;
    draw_all(up);
    CHECK(count('x') > 30 * (SCREEN_ROW_BYTES_FOR(80) - 12));
    // A view opened meanwhile is as wide as the scratch, whatever the terminal.
    key('o');
    CHECK_EQ(fakes[2].rows, 30);
    CHECK_EQ(fakes[2].cols, 80);
    key('q');
    pass();
    pass();
    // Asked again with the next size, and refused again: said again.
    prompt_message(&up->prompt, "");
    resize_to(30, 500);
    CHECK_EQ(h->row_cols, 80);
    pass();
    CHECK(!strcmp(up->prompt.msg, "not enough free memory to draw 400 columns: using 80"));
    // The heap has it now.
    prompt_message(&up->prompt, "");
    refuse_over = 0;
    resize_to(30, 200);
    CHECK_EQ(h->row_cols, 200);
    CHECK_EQ(block_size(h->row), SCREEN_ROW_BYTES_FOR(200));
    CHECK_EQ(up->cols, 200);
    CHECK_EQ(base->cols, 200);
    pass();
    CHECK_EQ(up->prompt.msg[0], '\0');
    draw_all(up);
    job(&sh, job_arg, true);
    CHECK_EQ(host_blocks, 0);
    CHECK_EQ(released_dirty, 0);
}

// The refusal is said only once the top view's bottom line shows nothing else: under a question
// or a text prompt it would wait unseen, and progress or a message just shown would be lost.
TEST(a_refusal_waits_for_an_empty_bottom_line) {
    fake_t *base = start();
    fshost_t *h = host();
    refuse_over = SCREEN_ROW_BYTES_FOR(80);
    // A choice.
    prompt_choose(&base->prompt, "Save changes? (y/n)", "yn");
    resize_to(30, 200);
    pass();
    pass();
    CHECK(!strcmp(base->prompt.question, "Save changes? (y/n)"));
    CHECK_EQ(base->prompt.msg[0], '\0');    // not put under the question either
    CHECK_EQ(base->prompt.mode, PROMPT_CHOICE);
    CHECK_EQ(base->cols, 80);
    CHECK_EQ(h->cols_refused, 200);
    CHECK_EQ(prompt_key(&base->prompt, 'y'), PROMPT_CHOSE);
    pass();                                 // answered: the line is empty
    CHECK(!strcmp(base->prompt.msg, "not enough free memory to draw 200 columns: using 80"));
    // A message just shown: until the key that clears it.
    prompt_message(&base->prompt, "saved, 11 bytes");
    resize_to(30, 250);
    pass();
    CHECK(!strcmp(base->prompt.msg, "saved, 11 bytes"));
    CHECK_EQ(prompt_key(&base->prompt, 'x'), PROMPT_NOT_MINE);
    pass();
    CHECK(!strcmp(base->prompt.msg, "not enough free memory to draw 250 columns: using 80"));
    // A text prompt, then progress.
    prompt_message(&base->prompt, "");
    prompt_ask(&base->prompt, "Search: ", NULL, PROMPT_TEXT_MAX, 0);
    resize_to(30, 300);
    pass();
    CHECK_EQ(base->prompt.msg[0], '\0');
    CHECK_EQ(base->prompt.mode, PROMPT_TEXT);
    prompt_close(&base->prompt);
    prompt_progress(&base->prompt, "syncing 3/10");
    pass();
    CHECK(!strcmp(base->prompt.msg, "syncing 3/10"));
    CHECK(base->prompt.keep);
    prompt_progress(&base->prompt, "");
    draw_all(base);                         // its frame out: only the message can dirty it
    int frames = base->frames;
    pass();
    CHECK(!strcmp(base->prompt.msg, "not enough free memory to draw 300 columns: using 80"));
    CHECK_EQ(base->frames, frames + 1);     // and it is drawn, in the same pass
    // A size that fits, or a bigger scratch after all, while it waits: nothing left to say.
    prompt_message(&base->prompt, "");
    prompt_choose(&base->prompt, "Replace? (y/n)", "yn");
    resize_to(30, 200);
    pass();
    CHECK_EQ(h->cols_refused, 200);
    resize_to(30, 70);
    CHECK_EQ(h->cols_refused, 0);
    resize_to(30, 200);
    CHECK_EQ(h->cols_refused, 200);
    refuse_over = 0;
    resize_to(30, 200);
    CHECK_EQ(h->cols_refused, 0);
    CHECK_EQ(base->cols, 200);
    prompt_key(&base->prompt, 'n');
    prompt_key(&base->prompt, 'x');
    pass();
    CHECK_EQ(base->prompt.msg[0], '\0');
    job(&sh, job_arg, true);
}

// A view without a bottom line (watch) draws at the width there is a scratch for, without a
// word; the view under it doesn't get the message later.
TEST(a_refusal_on_a_view_without_a_bottom_line_is_not_said) {
    fake_t *base = start();
    fshost_t *h = host();
    fake_t *mute = new_fake("mute");
    CHECK(fshost_open(h, &fake_ops, mute, &mute->scr, NULL));
    pass();
    refuse_over = SCREEN_ROW_BYTES_FOR(80);
    resize_to(30, 200);
    CHECK_EQ(h->cols_refused, 200);
    pass();
    CHECK_EQ(h->cols_refused, 0);
    CHECK_EQ(mute->cols, 80);
    CHECK_EQ(mute->rows, 30);
    draw_all(mute);
    CHECK(shows("<mute>"));
    key('q');
    pass();
    pass();
    CHECK_EQ(base->prompt.msg[0], '\0');
    job(&sh, job_arg, true);
    CHECK_EQ(host_blocks, 0);
}

// A narrower terminal keeps the scratch it has, and so does one made wider again within it:
// nothing is asked of the heap.
TEST(a_narrower_terminal_keeps_the_row_scratch) {
    fake_t *base = start();
    fshost_t *h = host();
    resize_to(30, 200);
    const char *row = h->row;
    int allocs = host_allocs;
    resize_to(30, 60);
    CHECK_EQ(base->cols, 60);
    CHECK_EQ(base->scr.cols, 60);
    resize_to(30, 150);
    CHECK_EQ(base->cols, 150);
    CHECK_EQ(base->scr.cols, 150);
    resize_to(30, 200);
    CHECK_EQ(base->scr.cols, 200);
    CHECK(h->row == row);
    CHECK_EQ(h->row_cols, 200);
    CHECK_EQ(host_allocs, allocs);
    CHECK_EQ(base->prompt.msg[0], '\0');
    job(&sh, job_arg, true);
}

// A row cut short is in the old scratch: it goes out to its end before the scratch is replaced,
// and the new one starts with no row under way.
TEST(a_row_cut_short_goes_out_whole_before_the_row_scratch_is_replaced) {
    fake_t *base = start();
    memset(base->row_text, 'b', 60);
    base->row_text[60] = '\0';
    screen_changed(&base->scr);
    pass_room = 30;                         // less than a row
    screen_len = 0;
    pass();
    CHECK(base->scr.row_sent < base->scr.row_len);  // cut part way
    key(KEY_RESIZED);
    now += FSTERM_RESIZE_SETTLE_US;
    pass_room = 40;                         // room for the question; no frame until its answer
    pass();
    CHECK(base->scr.row_sent < base->scr.row_len);  // still cut
    size_t cut = screen_len;
    answer_size(24, 120);
    CHECK_EQ(host()->row_cols, 120);
    CHECK(screen_len > cut);
    CHECK_EQ(count('b'), 60u);              // the whole row, from the old scratch
    CHECK_EQ(base->scr.row_len, 0u);
    CHECK_EQ(base->scr.row_sent, 0u);
    CHECK_EQ(released_dirty, 0);
    pass_room = 4096;
    screen_len = 0;
    draw_all(base);
    CHECK_EQ(count('b'), 24u * 60);         // drawn whole again, from the new one
    job(&sh, job_arg, true);
    CHECK_EQ(host_blocks, 0);
}

// The screen itself keeps a row within its scratch: a size wider than the scratch is cut to it,
// and a narrower scratch cuts a screen already wider.
TEST(a_screen_is_never_wider_than_its_row_scratch) {
    fake_t *f = new_fake("alone");
    char *row = malloc(SCREEN_ROW_BYTES_FOR(100));
    screen_set_row(&f->scr, row, 100);
    CHECK_EQ(f->scr.cols, 80);              // narrower already: as it was
    screen_resize(&f->scr, 30, 250);
    CHECK_EQ(f->scr.rows, 30);
    CHECK_EQ(f->scr.cols, 100);
    screen_resize(&f->scr, 30, 90);
    CHECK_EQ(f->scr.cols, 90);
    char *narrow = malloc(SCREEN_ROW_BYTES_FOR(40));
    static char out[65536];
    while (!screen_drawn(&f->scr))
        screen_draw(&f->scr, out, sizeof(out));
    screen_set_row(&f->scr, narrow, 40);
    CHECK_EQ(f->scr.cols, 40);
    CHECK_EQ(f->scr.rows, 30);
    CHECK(!screen_drawn(&f->scr));          // and drawn again at that width
    f->fill = true;
    while (!screen_drawn(&f->scr))
        screen_draw(&f->scr, out, sizeof(out));
    free(row);
    free(narrow);
    nopened = 0;
}

// A program's own limit on its rows (fshost_max_rows(), the mail reader's on a board without
// PSRAM): a taller terminal is cut to it for every view, also one opened later; a shorter one
// is used whole; the columns are the terminal's.
TEST(a_programs_row_limit_cuts_a_taller_terminal_for_every_view) {
    fake_t *base = start();
    fshost_max_rows(host(), 20);
    key('o');
    fake_t *up = &fakes[1];
    resize_to(30, 100);
    CHECK_EQ(base->rows, 20);
    CHECK_EQ(up->rows, 20);
    CHECK_EQ(base->cols, 100);
    CHECK_EQ(base->scr.rows, 20);
    key('o');
    CHECK_EQ(fakes[2].rows, 20);            // the size it is given when it opens
    resize_to(12, 100);
    CHECK_EQ(base->rows, 12);
    CHECK_EQ(fakes[2].rows, 12);
    resize_to(200, 100);
    CHECK_EQ(up->rows, 20);
    fshost_max_rows(host(), 0);             // no limit: the terminal's rows
    resize_to(30, 100);
    CHECK_EQ(base->rows, 30);
    for (int i = 0; i < 2; i++) {
        key('q');
        pass();
    }
    key('q');
    CHECK(!pass());
}

// With a job to go on with (fshost_then(), sos.screen's script): the last view's close gives the
// screen back, frees the host and hands the shell that job; the host's step says the job goes on.
TEST(the_job_set_with_then_runs_after_the_last_view) {
    start();
    fshost_then(host(), then_step, &then_steps);
    then_steps = then_cancels = 0;
    then_starts = true;
    key('o');
    key('q');
    CHECK(pass());                          // the upper one closes: not yet
    CHECK_EQ(then_steps, 0);
    key('q');
    CHECK(pass());                          // the last: the program's job goes on
    CHECK_EQ(then_steps, 1);
    CHECK_EQ(then_cancels, 0);
    CHECK_EQ(host_blocks, 0);
    CHECK(shows("\x1b[?1049l"));            // the shell's screen again first
}

// A program that starts no job after all: the host's job ends there.
TEST(then_without_a_job_ends_the_job) {
    start();
    fshost_then(host(), then_step, &then_steps);
    then_steps = 0;
    then_starts = false;
    key('q');
    CHECK(!pass());
    CHECK_EQ(then_steps, 1);
    CHECK_EQ(host_blocks, 0);
}

// The session ends with a job to go on with: every view is stopped and freed, then the job is
// told once, with `cancel`, so it can end what it would have run.
TEST(a_cancel_tells_the_job_set_with_then) {
    start();
    fshost_then(host(), then_step, &then_steps);
    then_steps = then_cancels = 0;
    key('o');
    CHECK(!job(&sh, job_arg, true));
    job = NULL;
    CHECK_EQ(freed[0], 1);
    CHECK_EQ(freed[1], 1);
    CHECK_EQ(then_steps, 1);
    CHECK_EQ(then_cancels, 1);
    CHECK_EQ(host_blocks, 0);
}

TEST_MAIN(
    RUN(the_job_set_with_then_runs_after_the_last_view);
    RUN(then_without_a_job_ends_the_job);
    RUN(a_cancel_tells_the_job_set_with_then);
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
    RUN(the_row_scratch_starts_at_80_columns);
    RUN(a_host_without_a_row_scratch_is_not_made);
    RUN(a_wider_terminal_gets_a_bigger_row_scratch);
    RUN(the_row_scratch_stops_at_the_widest_screen);
    RUN(a_bigger_row_scratch_refused_keeps_the_old_width);
    RUN(a_refusal_waits_for_an_empty_bottom_line);
    RUN(a_refusal_on_a_view_without_a_bottom_line_is_not_said);
    RUN(a_narrower_terminal_keeps_the_row_scratch);
    RUN(a_row_cut_short_goes_out_whole_before_the_row_scratch_is_replaced);
    RUN(a_screen_is_never_wider_than_its_row_scratch);
    RUN(a_programs_row_limit_cuts_a_taller_terminal_for_every_view);
)
