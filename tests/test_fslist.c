// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The list as a view of the full-screen host (src/edit/fslist.c, #966), shown by a program on
// rows of its own: Enter and the program's keys with the row, a view opened on a row and its
// result, rows changed from a key and from the program's step, a search stepped by the host,
// how it closes and what it gives back. The list (list.c) and the host (fshost.c) are real; the
// terminal side (fsterm.c) is the tiny terminal in termemu.h, so the tests see what is shown.

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>

#include "core/heap.h"
#include "core/heaptag.h"
#include "edit/fshost.h"
#include "edit/fslist.h"
#include "edit/fsterm.h"
#include "shell/keys.h"
#include "termemu.h"
#include "test.h"

// --- the rest of the board ---------------------------------------------------------------------

static shell_job_fn job;
static shell_key_fn job_key;
static void *job_arg;

void shell_printf(shell_t *sh, const char *fmt, ...) { (void)sh; (void)fmt; }
void shell_run_raw(shell_t *sh, shell_job_fn step, shell_key_fn key, void *arg) {
    (void)sh;
    job = step;
    job_key = key;
    job_arg = arg;
}

// The terminal: every pass sends the top view's frame whole, and a made-up key carries the
// terminal's size.
#define KEY_SIZE_ANSWER 0x7f000001
static int size_rows, size_cols;
static int log_held;

void fsterm_enter(shell_t *sh, fsterm_t *t) { (void)sh; (void)t; }
static int size_asks;
void fsterm_ask_size(fsterm_t *t) {
    (void)t;
    size_asks++;
}
bool fsterm_attached(shell_t *sh, fsterm_t *t, screen_t *scr, int key) {
    (void)sh; (void)t; (void)scr; (void)key;
    return false;
}
bool fsterm_resized(fsterm_t *t, int key) { (void)t; (void)key; return false; }
bool fsterm_size_key(shell_t *sh, fsterm_t *t, int key, int *rows, int *cols) {
    (void)sh; (void)t;
    if (key != KEY_SIZE_ANSWER)
        return false;
    *rows = size_rows;
    *cols = size_cols;
    return true;
}
bool fsterm_step(shell_t *sh, fsterm_t *t, int *log_waiting) {
    (void)sh; (void)t;
    *log_waiting = log_held;
    return true;
}
void fsterm_send(shell_t *sh, fsterm_t *t, screen_t *scr) {
    (void)sh; (void)t;
    static char out[65536];
    while (!screen_drawn(scr)) {
        size_t n = screen_draw(scr, out, sizeof(out));
        CHECK(n > 0);
        t_feed(out, n);
    }
}
void fsterm_leave(shell_t *sh, screen_t *scr, bool cancel) { (void)sh; (void)scr; (void)cancel; }
void fsterm_finish_row(shell_t *sh, screen_t *scr) { (void)sh; (void)scr; }
uint64_t fsterm_due(const shell_t *sh, const fsterm_t *t) { (void)sh; (void)t; return UINT64_MAX; }

static uint64_t now_us;
uint64_t shell_now_us(void) { return now_us; }
// The job's waits: how many, and until when the last one.
static int waits;
static uint64_t wait_until;
void shell_job_wait_until(shell_t *sh, uint64_t at_us) {
    (void)sh;
    waits++;
    wait_until = at_us;
}
void shell_job_wait_event(shell_t *sh, uint32_t on, uint64_t at_us) {
    (void)on;
    shell_job_wait_until(sh, at_us);
}
void shell_eprintf(shell_t *sh, const char *fmt, ...) { (void)sh; (void)fmt; }
void shell_job_failed(shell_t *sh) { (void)sh; }

size_t heap_free(void) { return (size_t)512 * 1024; }
// A block can be refused (heap_zalloc_in() wrapped at link time, tests/CMakeLists.txt; the
// host's comes from it as well, so the test says when).
static bool no_block;
void *__real_heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *__wrap_heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *__wrap_heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n) {
    return no_block ? NULL : __real_heap_zalloc_in(tag, cls, n);
}
// Blocks given back (heap_release() wrapped the same way): how many still held `release_mark`,
// and how many there were.
static const char *release_mark;
static int released_marked, released;
void __real_heap_release(heap_tag_t tag, void *p);
void __wrap_heap_release(heap_tag_t tag, void *p);
static void *view_block;                    // the view's own, to see when it goes back
static char events[96];                     // "freed" (the view's block), "closed", "result"
void __wrap_heap_release(heap_tag_t tag, void *p) {
    if (p)
        released++;
    if (p && p == view_block)
        strcat(events, "freed ");
    if (p && release_mark) {
        size_t n = malloc_usable_size(p), m = strlen(release_mark);
        for (size_t i = 0; i + m <= n; i++)
            if (!memcmp((char *)p + i, release_mark, m)) {
                released_marked++;
                break;
            }
    }
    __real_heap_release(tag, p);
}

// --- a program with rows of its own: a folder of messages ---------------------------------------

#define FOLDER_MAX 400

typedef struct {
    int ids[FOLDER_MAX];                    // message `ids[i]` is row i
    bool tagged[1000];                      // by id (new mail comes in as 900 on)
    size_t n;
    long rows_asked;
    // What the list told it.
    int opens, keys, results, steps, closed, stops;
    size_t open_row, key_row;
    int key, result;
    bool key_tagged, cancelled;
    int answers, answer_id, answer_choice;
    size_t answer_row;
    bool answer_cancelled;
    char answer_text[PROMPT_TEXT_MAX + 1];
    // What its step does.
    int arrive;                             // this many messages come in at the next step
    uint64_t next_step;                     // what the step answers
    bool step_closes, step_opens;
} folder_t;

static folder_t folder;
static shell_t sh;
static fslist_t *view;                      // the list under test, while it is open

static size_t folder_count(void *ctx) {
    return ((folder_t *)ctx)->n;
}

static void folder_row(void *ctx, size_t i, char *out, size_t cap, size_t cols) {
    folder_t *f = ctx;
    (void)cols;
    CHECK(i < f->n);
    f->rows_asked++;
    snprintf(out, cap, "%c message %03d", f->tagged[f->ids[i]] ? '*' : ' ', f->ids[i]);
}

static unsigned folder_attr(void *ctx, size_t i) {
    folder_t *f = ctx;
    return f->tagged[f->ids[i]] ? LIST_BOLD : 0;
}

static void folder_remove(folder_t *f, size_t i) {
    memmove(&f->ids[i], &f->ids[i + 1], (f->n - i - 1) * sizeof(f->ids[0]));
    f->n--;
}

// What a message shows when it is opened: a view of the test's own, closed by a digit (its
// result).
typedef struct {
    screen_t scr;
    prompt_t prompt;
} reader_t;

static reader_t reader;
static int reader_frees;

static void no_begin(void *ctx) { (void)ctx; }
static size_t reader_row(void *ctx, int r, char *out) {
    (void)ctx;
    size_t n = screen_row_start(r, out);
    return r ? n : screen_put(out, n, "reading", 7);
}
static void no_cursor(void *ctx, int *row, int *col, bool *shown) {
    (void)ctx;
    *row = *col = 1;
    *shown = false;
}
static void reader_key(fshost_t *h, void *self, int k) {
    (void)self;
    if (k >= '0' && k <= '9')
        fshost_close(h, k - '0');
}
static void reader_resize(void *self, int rows, int cols) {
    screen_resize(&((reader_t *)self)->scr, rows, cols);
}
static void reader_free(void *self) {
    (void)self;
    reader_frees++;
}
static const fsview_ops_t reader_ops = {
    .key = reader_key,
    .resize = reader_resize,
    .free = reader_free,
};

static void folder_open(fshost_t *h, fslist_t *v, void *arg, size_t i) {
    folder_t *f = arg;
    CHECK(v == view);
    f->opens++;
    f->open_row = i;
    screen_init(&reader.scr, no_begin, reader_row, no_cursor, &reader);
    prompt_init(&reader.prompt);
    CHECK(fshost_open(h, &reader_ops, &reader, &reader.scr, &reader.prompt));
}

// Its keys: t tags the row, d deletes it (or, after `;`, the tagged ones), m says something,
// x closes the list with a result of its own.
static void folder_key(fshost_t *h, fslist_t *v, void *arg, int key, size_t i, bool tagged) {
    folder_t *f = arg;
    list_t *l = fslist_list(v);
    f->keys++;
    f->key = key;
    f->key_row = i;
    f->key_tagged = tagged;
    if (key == 'x')
        fshost_close(h, 42);
    if (key == 'm')
        fshost_message(h, "nothing to send");
    if (key == 'a')
        CHECK(list_ask(l, 5, "Save to: ", NULL, 20));
    if (key == 'p')
        CHECK(list_choose(l, 6, "purge? (y/n)", "yn"));
    if (i == LIST_NO_ROW)
        return;
    if (key == 't') {
        f->tagged[f->ids[i]] = !f->tagged[f->ids[i]];
        list_changed(l, LIST_KEEP);
    } else if (key == 'd' && !tagged) {
        folder_remove(f, i);
        list_changed(l, LIST_KEEP);
    } else if (key == 'd') {
        int at = f->ids[i];                 // the cursor's message, to find again
        for (size_t r = f->n; r--;)
            if (f->tagged[f->ids[r]])
                folder_remove(f, r);
        size_t now = LIST_KEEP;
        for (size_t r = 0; r < f->n; r++)
            if (f->ids[r] == at)
                now = r;
        list_changed(l, now);
    }
}

static void folder_answer(fshost_t *h, fslist_t *v, void *arg, const list_answer_t *a, size_t i) {
    folder_t *f = arg;
    (void)h;
    CHECK(v == view);
    f->answers++;
    f->answer_id = a->id;
    f->answer_row = i;
    f->answer_cancelled = a->cancelled;
    f->answer_choice = a->choice;
    snprintf(f->answer_text, sizeof(f->answer_text), "%s", a->text ? a->text : "(none)");
    // "Save to: " answered with a name ending in '!': asked again, from what was typed.
    if (a->id == 5 && a->text && a->text[0] && a->text[strlen(a->text) - 1] == '!')
        CHECK(list_ask(fslist_list(v), 5, "Save to: ", a->text, 20));
}

static uint64_t folder_step(fshost_t *h, fslist_t *v, void *arg) {
    folder_t *f = arg;
    f->steps++;
    if (f->step_closes) {
        fshost_close(h, 3);
        return FSHOST_NONE;
    }
    if (f->step_opens) {
        f->step_opens = false;
        folder_open(h, v, arg, 0);
        return FSHOST_NONE;
    }
    if (f->arrive) {                        // new mail: on top, so every row moves down
        size_t at = list_cursor(fslist_list(v));
        memmove(&f->ids[f->arrive], &f->ids[0], f->n * sizeof(f->ids[0]));
        for (int i = 0; i < f->arrive; i++)
            f->ids[i] = 900 + i;
        f->n += (size_t)f->arrive;
        list_changed(fslist_list(v), at == LIST_NO_ROW ? LIST_KEEP : at + (size_t)f->arrive);
        list_set_status(fslist_list(v), "new mail");
        f->arrive = 0;
    }
    return f->next_step;
}

static void folder_result(fshost_t *h, fslist_t *v, void *arg, int result) {
    (void)h; (void)v;
    folder_t *f = arg;
    f->results++;
    f->result = result;
    strcat(events, "result ");
}

static void folder_stop(fshost_t *h, fslist_t *v, void *arg, bool cancel) {
    (void)v;
    folder_t *f = arg;
    f->stops++;
    f->cancelled = cancel;
    fshost_say(h, true, "stopped");
    strcat(events, "stop ");
}

static void folder_closed(void *arg, bool cancelled) {
    folder_t *f = arg;
    f->closed++;
    f->cancelled = cancelled;
    strcat(events, "closed ");
}

static const fslist_client_t folder_client = {
    .open = folder_open,
    .key = folder_key,
    .answer = folder_answer,
    .step = folder_step,
    .result = folder_result,
    .stop = folder_stop,
    .closed = folder_closed,
};
static const fslist_client_t quiet_client;  // no callbacks at all

// --- helpers -----------------------------------------------------------------------------------

#define CTRL_C 0x03

static bool running;
static fshost_t *host;

static void reset(size_t n) {
    memset(&sh, 0, sizeof(sh));
    memset(&folder, 0, sizeof(folder));
    folder.n = n;
    for (size_t i = 0; i < n; i++)
        folder.ids[i] = (int)i + 1;
    folder.next_step = FSHOST_NONE;
    events[0] = '\0';
    job = NULL;
    view = NULL;
    view_block = NULL;
    host = NULL;
    running = false;
    no_block = false;
    release_mark = NULL;
    released_marked = released = 0;
    reader_frees = 0;
    log_held = 0;
    now_us = 0;
    waits = 0;
    wait_until = 0;
    t_reset(24, 80);
}

static list_source_t folder_source(void) {
    return (list_source_t){.count = folder_count, .row = folder_row, .attr = folder_attr,
                           .ctx = &folder};
}

// A pass of the job; false once it has ended.
static bool pass(void) {
    return running = job(&sh, job_arg, false);
}

// The folder of `n` messages as a command's first view, its first frame out.
static void open_folder_keys(size_t n, const fslist_client_t *client, const char *keys) {
    reset(n);
    host = fshost_new();
    view = fslist_new(client, &folder, "inbox", folder_source(), keys);
    CHECK(host && view);
    view_block = view;
    fslist_run(view, host, &sh);
    CHECK(job != NULL);
    pass();
}

static void open_folder_with(size_t n, const fslist_client_t *client) {
    open_folder_keys(n, client, "tdmxap");
}

static void open_folder(size_t n) {
    open_folder_with(n, &folder_client);
}

// A key, then a pass of the job.
static void key(int k) {
    job_key(&sh, k, job_arg);
    pass();
}

static void type(const char *s) {
    for (; *s; s++)
        key((unsigned char)*s);
}

static const char *status(void) {
    return t_line(t_rows - 1);
}

// --- tests -------------------------------------------------------------------------------------

TEST(the_rows_are_shown_through_the_host) {
    open_folder(30);
    CHECK(running);
    CHECK(!strcmp(t_line(0), "  message 001"));
    CHECK(!strcmp(t_line(22), "  message 023"));
    CHECK(strstr(status(), " inbox") == status());
    CHECK(strstr(status(), "1/30") != NULL);
    CHECK_EQ(strlen(t_rev_line(0)), 80);    // the cursor's bar
    key('j');
    CHECK(strstr(status(), "2/30") != NULL);
    CHECK_EQ(strlen(t_rev_line(0)), 0);
    CHECK_EQ(strlen(t_rev_line(1)), 80);
    CHECK_EQ(folder.keys, 0);               // the list's own keys stay with it
    CHECK(!job(&sh, job_arg, true));
}

TEST(enter_goes_to_the_program_with_the_row) {
    open_folder(30);
    type("jjj");
    key('\r');
    CHECK_EQ(folder.opens, 1);
    CHECK_EQ(folder.open_row, 3);
    CHECK_EQ(fshost_depth(host), 2);
    CHECK(!strcmp(t_line(0), "reading"));   // what the program opened is on the screen
    CHECK(!strcmp(t_line(1), ""));
    key('j');                               // ... and has the keys
    CHECK_EQ(list_cursor(fslist_list(view)), 3);
    CHECK(!job(&sh, job_arg, true));
}

// The view the program opened closes: the program hears how, and the list is back whole.
TEST(the_result_of_what_a_row_opened_comes_back) {
    open_folder(30);
    key('j');
    key('\r');
    key('7');                               // the reader closes with 7
    CHECK(running);
    CHECK_EQ(fshost_depth(host), 1);
    CHECK_EQ(reader_frees, 1);
    CHECK_EQ(folder.results, 1);
    CHECK_EQ(folder.result, 7);
    CHECK_EQ(folder.closed, 0);
    pass();
    CHECK(!strcmp(t_line(0), "  message 001"));
    CHECK(!strcmp(t_line(1), "  message 002"));
    CHECK_EQ(strlen(t_rev_line(1)), 80);    // the cursor where it was
    CHECK(strstr(status(), "2/30") != NULL);
    key('\r');                              // and again
    key('0');
    CHECK_EQ(folder.results, 2);
    CHECK_EQ(folder.result, 0);
    CHECK(!job(&sh, job_arg, true));
}

TEST(enter_on_an_empty_list_is_not_passed_on) {
    open_folder(0);
    list_set_empty(fslist_list(view), "no messages");
    pass();
    CHECK(!strcmp(t_line(0), "no messages"));
    key('\r');
    CHECK_EQ(folder.opens, 0);
    key('t');                               // a key of the program's is, without a row
    CHECK_EQ(folder.keys, 1);
    CHECK(folder.key_row == LIST_NO_ROW);
    CHECK(!job(&sh, job_arg, true));
}

TEST(the_programs_keys_come_with_the_row) {
    open_folder(30);
    type("jj");
    key('t');
    CHECK_EQ(folder.keys, 1);
    CHECK_EQ(folder.key, 't');
    CHECK_EQ(folder.key_row, 2);
    CHECK(!folder.key_tagged);
    CHECK(!strcmp(t_line(2), "* message 003"));     // the row is drawn again, as it is now
    CHECK(t_attr[2][0] & T_BOLD);
    CHECK(!(t_attr[1][0] & T_BOLD));
    key('z');                               // not one of its keys, nor the list's
    CHECK_EQ(folder.keys, 1);
    CHECK(!job(&sh, job_arg, true));
}

// A program may take g and G for itself (reply to all, say): it gets them with the row, and the
// list's go to the first and last row stay on Home and End. A program that doesn't has them as
// ever.
TEST(g_and_capital_g_are_the_programs_when_it_claims_them) {
    open_folder_keys(30, &folder_client, "tgG");
    type("jj");
    key('g');
    CHECK_EQ(folder.keys, 1);
    CHECK_EQ(folder.key, 'g');
    CHECK_EQ(folder.key_row, 2);                    // told with the row; the list did not move
    CHECK(!folder.key_tagged);
    CHECK(strstr(status(), "3/30") != NULL);
    key('G');
    CHECK_EQ(folder.keys, 2);
    CHECK_EQ(folder.key, 'G');
    CHECK_EQ(folder.key_row, 2);
    CHECK(strstr(status(), "3/30") != NULL);
    type(";G");                                     // for the tagged rows, as any key
    CHECK_EQ(folder.keys, 3);
    CHECK(folder.key_tagged);
    key(KEY_END);
    CHECK_EQ(folder.keys, 3);                       // the list's own
    CHECK(strstr(status(), "30/30") != NULL);
    CHECK(!strcmp(t_line(22), "  message 030"));
    key(KEY_HOME);
    CHECK_EQ(folder.keys, 3);
    CHECK(strstr(status(), "1/30") != NULL);
    CHECK(!strcmp(t_line(0), "  message 001"));
    CHECK(!job(&sh, job_arg, true));

    open_folder(30);                                // not claimed: the list's, never the program's
    key('G');
    CHECK(strstr(status(), "30/30") != NULL);
    key('g');
    CHECK(strstr(status(), "1/30") != NULL);
    CHECK_EQ(folder.keys, 0);
    CHECK(!job(&sh, job_arg, true));
}

// `;` then a key: the program is told it is for the tagged rows, and what it removes is gone
// from the screen with the cursor still on its message.
TEST(a_key_for_the_tagged_rows_says_so) {
    open_folder(30);
    key('t');                               // message 1
    type("jj");
    key('t');                               // message 3
    type("jj");                             // the cursor on message 5
    type(";d");
    CHECK_EQ(folder.keys, 3);
    CHECK(folder.key_tagged);
    CHECK_EQ(folder.key_row, 4);
    CHECK_EQ(folder.n, 28);
    CHECK(!strcmp(t_line(0), "  message 002"));
    CHECK(!strcmp(t_line(1), "  message 004"));
    CHECK(!strcmp(t_line(2), "  message 005"));
    CHECK_EQ(strlen(t_rev_line(2)), 80);
    CHECK(strstr(status(), "3/28") != NULL);
    key('d');                               // without `;`: the cursor's row alone
    CHECK(!folder.key_tagged);
    CHECK(!strcmp(t_line(2), "  message 006"));
    CHECK(strstr(status(), "3/27") != NULL);
    CHECK(!job(&sh, job_arg, true));
}

// The program's own questions, answered through the view with the cursor's row.
TEST(the_programs_question_is_answered_through_the_view) {
    open_folder(30);
    type("jj");
    key('a');
    CHECK(!strncmp(status(), "Save to:", 8));
    type("Arch q");                         // q is text there, not a quit
    CHECK(running);
    CHECK(!strcmp(status(), "Save to: Arch q"));
    key('\r');
    CHECK_EQ(folder.answers, 1);
    CHECK_EQ(folder.answer_id, 5);
    CHECK_EQ(folder.answer_row, 2);
    CHECK(!folder.answer_cancelled);
    CHECK(!strcmp(folder.answer_text, "Arch q"));
    CHECK(strstr(status(), "3/30") != NULL);
    key('a');                               // asked again from the answer's callback
    type("Junk!\r");
    CHECK_EQ(folder.answers, 2);
    CHECK(!strcmp(status(), "Save to: Junk!"));
    key(0x7f);
    key('\r');
    CHECK_EQ(folder.answers, 3);
    CHECK(!strcmp(folder.answer_text, "Junk"));
    folder.answers = 1;
    key('p');
    CHECK(!strcmp(status(), "purge? (y/n)"));
    fshost_message(host, "can't open another view");   // the host's words wait under it
    pass();
    CHECK(!strcmp(status(), "purge? (y/n)"));
    folder.arrive = 2;                      // new mail while it is asked: the step still runs
    pass();
    CHECK(!strcmp(status(), "purge? (y/n)"));
    key(CTRL_C);
    CHECK_EQ(folder.answers, 2);
    CHECK_EQ(folder.answer_id, 6);
    CHECK(folder.answer_cancelled);
    CHECK_EQ(folder.answer_row, 4);         // the cursor followed its message
    CHECK(!strcmp(t_line(2), "  message 003"));   // ... on the same screen row
    CHECK_EQ(strlen(t_rev_line(2)), 80);
    CHECK(!job(&sh, job_arg, true));
    open_folder_with(30, &quiet_client);    // no answer callback: dropped
    CHECK(list_choose(fslist_list(view), 1, "ok? (y/n)", "yn"));
    key('y');
    CHECK(running);
    CHECK(strstr(status(), "1/30") != NULL);
    CHECK(!job(&sh, job_arg, true));
}

TEST(q_closes_it_with_result_0) {
    open_folder(30);
    key('q');
    CHECK(!running);
    CHECK_EQ(folder.closed, 1);
    CHECK(!folder.cancelled);
    CHECK_EQ(released, 3);                  // the view, the host and its row scratch
    CHECK(!strcmp(events, "stop freed closed "));   // the program hears once the view's memory is back
    CHECK_EQ(folder.stops, 1);              // told while the screen was still the terminal's
}

// Ctrl-L is the list's "draw again": through the view, the terminal is asked its size.
TEST(ctrl_l_asks_the_terminal_its_size) {
    open_folder(30);
    int before = size_asks;
    key(0x0c);
    CHECK_EQ(size_asks, before + 1);
    CHECK(running);
    CHECK(!job(&sh, job_arg, true));
}

TEST(the_session_going_away_closes_it_cancelled) {
    open_folder(30);
    key('\r');                              // with a message open on top
    CHECK(!job(&sh, job_arg, true));
    CHECK_EQ(folder.closed, 1);
    CHECK(folder.cancelled);
    CHECK_EQ(folder.stops, 1);              // stopped once, cancelled
    CHECK_EQ(folder.results, 0);            // no result for a view that is going too
    CHECK_EQ(reader_frees, 1);
}

// A search over more rows than one step reads: the host steps it without waiting, the status
// row says it is running, and the job waits again once it has ended.
TEST(the_host_steps_a_search_to_its_end) {
    open_folder(FOLDER_MAX);
    CHECK_EQ(waits, 1);                     // idle after the first frame
    type("/message 390\r");
    list_t *l = fslist_list(view);
    CHECK(list_busy(l));
    CHECK(strstr(status(), "searching") != NULL);
    int before = waits, passes = 0;
    while (list_busy(l) && passes < 100) {
        CHECK_EQ(waits, before);            // no wait while it runs
        pass();
        passes++;
    }
    CHECK(passes >= 389 / LIST_SCAN_ROWS - 2 && passes < 100);  // (two steps are the keys')
    CHECK_EQ(list_cursor(l), 389);
    pass();
    CHECK(waits > before);
    CHECK(strstr(status(), "390/400") != NULL);
    CHECK_EQ(strlen(t_rev_line(22)), 80);
    CHECK(strstr(t_line(22), "message 390") != NULL);
    CHECK(!job(&sh, job_arg, true));
}

// The clock the list counts a search's progress by is the shell's: the status row's count
// moves on after a second of it, not before.
TEST(a_searchs_progress_follows_the_clock) {
    open_folder(FOLDER_MAX);
    now_us = 5000000;
    type("/no such row\r");                 // a step in the key, one in its pass
    CHECK(strstr(status(), "searching: 128 of 400") != NULL);
    pass();
    CHECK(strstr(status(), "searching: 128 of 400") != NULL);   // 192 by now, not shown yet
    now_us += LIST_PROGRESS_US;
    pass();
    CHECK(list_busy(fslist_list(view)));
    CHECK(strstr(status(), "searching: 256 of 400") != NULL);
    CHECK(!job(&sh, job_arg, true));
}

// The program's step opens a view over the list while a search runs: the search waits under
// it, from that step on, and goes on when the list is on top again.
TEST(a_search_waits_while_the_list_is_covered) {
    open_folder(FOLDER_MAX);
    type("/message 390\r");
    list_t *l = fslist_list(view);
    CHECK(list_busy(l));
    long asked = folder.rows_asked;
    folder.step_opens = true;
    pass();
    CHECK_EQ(fshost_depth(host), 2);
    pass();
    pass();
    CHECK_EQ(folder.rows_asked, asked);     // not a row read since
    CHECK(list_busy(l));
    key('0');                               // the view on top closes
    for (int i = 0; i < 20 && list_busy(l); i++)
        pass();
    CHECK_EQ(list_cursor(l), 389);
    CHECK(!job(&sh, job_arg, true));
}

// Ctrl-C stops a search and leaves the list open.
TEST(a_search_is_stopped_not_the_list) {
    open_folder(FOLDER_MAX);
    type("/no such row\r");
    CHECK(list_busy(fslist_list(view)));
    key(CTRL_C);
    CHECK(running);
    CHECK(!list_busy(fslist_list(view)));
    CHECK(!strcmp(status(), "stopped"));
    CHECK_EQ(list_cursor(fslist_list(view)), 0);
    CHECK(!job(&sh, job_arg, true));
}

// The program's step: its time is when the job is next stepped, and with rows it adds above
// the cursor, the cursor is still on its message, on the same row of the screen.
TEST(the_programs_step_changes_the_list) {
    open_folder(30);
    CHECK(folder.steps >= 1);
    type("jj");                             // on message 3
    folder.arrive = 2;
    folder.next_step = 5000;
    now_us = 1000;
    pass();
    CHECK_EQ(folder.n, 32);
    CHECK(!strcmp(t_line(0), "  message 001"));
    CHECK(!strcmp(t_line(2), "  message 003"));
    CHECK_EQ(strlen(t_rev_line(2)), 80);
    CHECK(strstr(status(), "new mail") != NULL);
    CHECK(strstr(status(), "5/32") != NULL);
    type("kkkk");                           // the new ones are above
    CHECK(!strcmp(t_line(0), "  message 900"));
    CHECK(strstr(status(), "1/32") != NULL);
    pass();
    CHECK_EQ(wait_until, 5000);             // sooner than the host's own idle second
    folder.next_step = FSHOST_NONE;
    pass();
    CHECK_EQ(wait_until, 1000 + FSHOST_IDLE_US);
    CHECK(!job(&sh, job_arg, true));
}

// The program closes the list from its step while a search runs: not one more row is read.
TEST(a_close_from_the_programs_step_ends_a_search_too) {
    open_folder(FOLDER_MAX);
    type("/no such row\r");
    CHECK(list_busy(fslist_list(view)));
    folder.step_closes = true;
    long asked = folder.rows_asked;
    pass();
    CHECK_EQ(folder.rows_asked, asked);
    while (running)
        pass();
    CHECK_EQ(folder.closed, 1);
    CHECK(!folder.cancelled);
}

// A key of the program's can close the list, with a result for the view under it.
static int under_result = -1;
static void under_result_fn(fshost_t *h, void *self, int result) {
    (void)h; (void)self;
    under_result = result;
    strcat(events, "result ");
}
static void under_key(fshost_t *h, void *self, int k) {
    (void)self;
    if (k == 'l') {
        view = fslist_new(&folder_client, &folder, "inbox", folder_source(), "tdmxap");
        CHECK(view != NULL);
        view_block = view;
        if (!fslist_show(view, h)) {
            fslist_discard(view);
            view = NULL;
        }
    } else if (k == 'p') {
        CHECK(fshost_open(h, &reader_ops, &reader, &reader.scr, &reader.prompt));
    }
}
static const fsview_ops_t under_ops = {
    .key = under_key,
    .resize = reader_resize,
    .result = under_result_fn,
    .free = reader_free,
};
static reader_t under;

static void open_under(size_t n) {
    reset(n);
    under_result = -1;
    host = fshost_new();
    CHECK(host != NULL);
    screen_init(&under.scr, no_begin, reader_row, no_cursor, &under);
    prompt_init(&under.prompt);
    screen_init(&reader.scr, no_begin, reader_row, no_cursor, &reader);
    prompt_init(&reader.prompt);
    fshost_run(host, &sh, &under_ops, &under, &under.scr, &under.prompt);
    pass();
}

TEST(the_list_over_another_view_closes_with_a_result) {
    open_under(30);
    CHECK(!strcmp(t_line(0), "reading"));
    key('l');
    CHECK_EQ(fshost_depth(host), 2);
    pass();
    CHECK(!strcmp(t_line(0), "  message 001"));
    key('x');                               // the program's key: close with 42
    CHECK(running);
    CHECK_EQ(fshost_depth(host), 1);
    CHECK_EQ(under_result, 42);
    CHECK(!strcmp(events, "stop freed closed result "));     // the folder is settled before the result
    key('l');                               // again, left with q
    key('q');
    CHECK_EQ(under_result, 0);
    CHECK_EQ(folder.closed, 2);
    CHECK(!job(&sh, job_arg, true));
}

TEST(a_full_stack_leaves_the_list_with_its_opener) {
    open_under(30);
    key('l');                               // depth 2: the list
    list_t *l = fslist_list(view);
    key('\r');                              // 3: a message
    CHECK_EQ(fshost_depth(host), 3);
    fslist_t *first = view;
    // The reader has no keys to open more: fill the stack by hand, then ask for a list.
    CHECK(fshost_open(host, &under_ops, &under, &under.scr, &under.prompt));
    CHECK_EQ(fshost_depth(host), FSHOST_DEPTH);
    int before = released;
    key('l');
    CHECK(view == NULL);                    // refused, and given back by its opener
    CHECK_EQ(released, before + 1);
    CHECK_EQ(folder.closed, 0);             // never shown: `closed` is not called
    CHECK(strstr(under.prompt.msg, "too many") != NULL);    // the host said why
    CHECK_EQ(list_cursor(l), 0);
    view = first;
    CHECK(!job(&sh, job_arg, true));
    CHECK_EQ(folder.closed, 1);
}

// What the host has to say goes to the list's bottom row, until the next key.
TEST(a_message_from_the_host_is_shown_in_the_bottom_row) {
    open_folder(30);
    key('m');
    CHECK(!strcmp(status(), "nothing to send"));
    key('j');
    CHECK(strstr(status(), "2/30") != NULL);
    CHECK(!job(&sh, job_arg, true));
}

TEST(held_log_messages_are_counted_in_the_status_row) {
    open_folder(30);
    log_held = 2;
    pass();
    pass();
    CHECK(strstr(status(), "2 log messages held") != NULL);
    log_held = 0;
    pass();
    pass();
    CHECK(strstr(status(), "held") == NULL);
    CHECK(!job(&sh, job_arg, true));
}

// The terminal's size reaches the list, also while it is covered.
TEST(the_terminals_size_reaches_it) {
    open_folder(30);
    size_rows = 10;
    size_cols = 40;
    t_reset(10, 40);
    key(KEY_SIZE_ANSWER);
    CHECK(!strcmp(t_line(8), "  message 009"));
    CHECK(strstr(t_line(9), "1/30") != NULL);
    CHECK_EQ(strlen(t_rev_line(9)), 40);    // the status row spans the new width
    key('\r');                              // covered by a message
    size_rows = 6;
    size_cols = 30;
    t_reset(6, 30);
    key(KEY_SIZE_ANSWER);
    key('0');
    pass();
    CHECK(!strcmp(t_line(4), "  message 005"));
    CHECK(strstr(t_line(5), "1/30") != NULL);
    CHECK_EQ(strlen(t_rev_line(5)), 30);
    CHECK(!job(&sh, job_arg, true));
}

// A program that only shows rows: Enter and keys do nothing, q leaves.
TEST(a_client_without_callbacks_is_read_and_left) {
    open_folder_with(30, &quiet_client);
    key('\r');
    key('t');
    type(";d");
    CHECK(running);
    CHECK_EQ(fshost_depth(host), 1);
    CHECK_EQ(folder.n, 30);
    key('q');
    CHECK(!running);
    CHECK_EQ(folder.closed, 0);
}

TEST(no_memory_for_the_view_is_null) {
    reset(30);
    no_block = true;
    CHECK(fslist_new(&folder_client, &folder, "inbox", folder_source(), "") == NULL);
    fslist_discard(NULL);                   // nothing to give back
    CHECK_EQ(released, 0);
    CHECK_EQ(folder.closed, 0);
}

// A view never shown is given back without a word to the client.
TEST(a_discarded_view_is_given_back) {
    reset(30);
    view = fslist_new(&folder_client, &folder, "inbox", folder_source(), "");
    CHECK(view != NULL);
    fslist_discard(view);
    CHECK_EQ(released, 1);
    CHECK_EQ(folder.closed, 0);
}

// The view's block holds what was searched for and the last row read, and the host's row scratch
// the last row drawn: zeroed before they go back to the heap.
TEST(nothing_of_the_rows_is_left_in_what_is_given_back) {
    open_folder(30);
    type("/zebra crossing\r");
    CHECK(!strcmp(status(), "not found"));
    release_mark = "zebra crossing";
    key('q');
    CHECK(!running);
    CHECK_EQ(released, 3);                  // the row scratch among them
    CHECK_EQ(released_marked, 0);
    open_folder(30);
    release_mark = "message 0";             // a row's text
    key('q');
    CHECK_EQ(released, 3);
    CHECK_EQ(released_marked, 0);
}

TEST_MAIN(
    RUN(the_rows_are_shown_through_the_host);
    RUN(enter_goes_to_the_program_with_the_row);
    RUN(the_result_of_what_a_row_opened_comes_back);
    RUN(enter_on_an_empty_list_is_not_passed_on);
    RUN(the_programs_keys_come_with_the_row);
    RUN(g_and_capital_g_are_the_programs_when_it_claims_them);
    RUN(a_key_for_the_tagged_rows_says_so);
    RUN(the_programs_question_is_answered_through_the_view);
    RUN(q_closes_it_with_result_0);
    RUN(ctrl_l_asks_the_terminal_its_size);
    RUN(a_searchs_progress_follows_the_clock);
    RUN(a_search_waits_while_the_list_is_covered);
    RUN(the_session_going_away_closes_it_cancelled);
    RUN(the_host_steps_a_search_to_its_end);
    RUN(a_search_is_stopped_not_the_list);
    RUN(the_programs_step_changes_the_list);
    RUN(a_close_from_the_programs_step_ends_a_search_too);
    RUN(the_list_over_another_view_closes_with_a_result);
    RUN(a_full_stack_leaves_the_list_with_its_opener);
    RUN(a_message_from_the_host_is_shown_in_the_bottom_row);
    RUN(held_log_messages_are_counted_in_the_status_row);
    RUN(the_terminals_size_reaches_it);
    RUN(a_client_without_callbacks_is_read_and_left);
    RUN(no_memory_for_the_view_is_null);
    RUN(a_discarded_view_is_given_back);
    RUN(nothing_of_the_rows_is_left_in_what_is_given_back);
)
