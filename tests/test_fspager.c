// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The pager as a view on top of another view of the full-screen host (src/edit/view.c,
// fspager.h): what a program that is already running a host gets from edit_view_file_show(), and
// that the pager as a command's first view (`more`) is the same view with no client. The view
// under is a real list (fslist.c) of the test's own; the pager, the list and the host are real,
// the file is on the card in memory (src/fs/fs_mem.c) and the terminal side (fsterm.c) is the
// tiny terminal in termemu.h, so the tests see what is shown.

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/heap.h"
#include "core/heaptag.h"
#include "edit/edit.h"
#include "edit/fshost.h"
#include "edit/fslist.h"
#include "edit/fspager.h"
#include "edit/pager.h"
#include "edit/fsterm.h"
#include "files/files.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "shell/keys.h"
#include "termemu.h"
#ifdef SOS_FSPAGER_PSRAM
#include "core/psheap.h"
#endif
#include "test.h"

// --- the rest of the board ---------------------------------------------------------------------

static shell_job_fn job;
static shell_key_fn job_key;
static void *job_arg;
static char eprinted[256];                  // what the shell was told on its error output
static int failed;

void shell_printf(shell_t *sh, const char *fmt, ...) { (void)sh; (void)fmt; }
void shell_eprintf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(eprinted + strlen(eprinted), sizeof(eprinted) - strlen(eprinted), fmt, ap);
    va_end(ap);
}
void shell_job_failed(shell_t *sh) { (void)sh; failed++; }
void shell_run_raw(shell_t *sh, shell_job_fn step, shell_key_fn key, void *arg) {
    (void)sh;
    job = step;
    job_key = key;
    job_arg = arg;
}
bool shell_output_piped(const shell_t *sh) { (void)sh; return false; }
void files_cat(shell_t *sh, const char *who, const char *arg) { (void)sh; (void)who; (void)arg; }
shell_fed_t shell_pipe_feed(shell_t *sh, shell_feed_t how, char **text, size_t *len) {
    (void)sh; (void)how; (void)text; (void)len;
    return SHELL_FED_GONE;
}
uint64_t shell_now_us(void) { return 0; }
void shell_job_wait_until(shell_t *sh, uint64_t at_us) { (void)sh; (void)at_us; }
void shell_job_wait_event(shell_t *sh, uint32_t on, uint64_t at_us) {
    (void)on;
    shell_job_wait_until(sh, at_us);
}

// The terminal: every pass sends the top view's frame whole.
void fsterm_enter(shell_t *sh, fsterm_t *t) { (void)sh; (void)t; }
void fsterm_ask_size(fsterm_t *t) { (void)t; }
bool fsterm_attached(shell_t *sh, fsterm_t *t, screen_t *scr, int key) {
    (void)sh; (void)t; (void)scr; (void)key;
    return false;
}
bool fsterm_resized(fsterm_t *t, int key) { (void)t; (void)key; return false; }
bool fsterm_size_key(shell_t *sh, fsterm_t *t, int key, int *rows, int *cols) {
    (void)sh; (void)t; (void)key; (void)rows; (void)cols;
    return false;
}
bool fsterm_step(shell_t *sh, fsterm_t *t, int *log_waiting) {
    (void)sh; (void)t;
    *log_waiting = 0;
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

// The card: mounted or not, and the holds on it (view.c holds the files while it reads one).
static bool mounted;
static int holds;
bool sdcard_mount(shell_t *sh) { (void)sh; return mounted; }
bool sdcard_mounted(void) { return mounted; }
files_hold_t files_hold(void) { holds++; return 1; }
void files_release(files_hold_t hold) { (void)hold; holds--; }
static const fs_cred_t *cred = &FS_USER;   // who the shell is: reset() sets FS_USER
const fs_cred_t *files_cred(const shell_t *s) { (void)s; return cred; }

size_t heap_free(void) { return (size_t)512 * 1024; }

// Blocks: the next one the view takes can be refused or noted (heap_zalloc_in() and
// heap_release() are wrapped at link time, tests/CMakeLists.txt). `view_block` is the pager
// view's own, the first block view.c asks for after `note_next`; the events say when it went
// back, with the client's `closed` and the list's `result`.
static bool no_block, no_window, note_next;
static void *view_block;
static char events[96];
void *__real_heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *__wrap_heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *__wrap_heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n) {
    if (no_block)
        return NULL;
    void *p = __real_heap_zalloc_in(tag, cls, n);
    if (note_next) {
        note_next = false;
        view_block = p;
    }
    return p;
}
// The pager's window comes from here: refused, the view is made but the pager can't start.
void *__real_heap_alloc_or_reclaim_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *__wrap_heap_alloc_or_reclaim_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *__wrap_heap_alloc_or_reclaim_in(heap_tag_t tag, heap_class_t cls, size_t n) {
    return no_window ? NULL : __real_heap_alloc_or_reclaim_in(tag, cls, n);
}
void __real_heap_release(heap_tag_t tag, void *p);
void __wrap_heap_release(heap_tag_t tag, void *p);
void __wrap_heap_release(heap_tag_t tag, void *p) {
    if (p && p == view_block)
        strcat(events, "freed ");
    __real_heap_release(tag, p);
}

// --- the client: a program that reads a file over its list --------------------------------------

#define LINES 60

typedef struct {
    // What the pager's client saw.
    int keys, closed;
    int last_key;
    bool cancelled;
    int holds_at_close;
    char seen[16];                          // the keys it was offered, in order
    // What it does with them.
    int take;                               // the key it takes (0: none)
    bool close_on_take;                     // ... by closing the view with that key
    bool say_no;                            // ... and answering false all the same
    int open_again;                         // the key that opens another pager (a full stack)
    // What the list under it saw.
    int results, result;
    int opens;
    // What opening did.
    bool opened;
    const char *path;                       // what Enter opens
    const fspager_client_t *client;
} app_t;

static app_t app;
static shell_t sh;
static fshost_t *host;
static bool running;

static size_t app_count(void *ctx) { (void)ctx; return 3; }
static void app_row(void *ctx, size_t i, char *out, size_t cap, size_t cols) {
    (void)ctx; (void)cols;
    snprintf(out, cap, "message %zu", i + 1);
}

static bool client_key(fshost_t *h, void *arg, int key) {
    app_t *a = arg;
    a->keys++;
    a->last_key = key;
    size_t n = strlen(a->seen);
    if (n + 1 < sizeof(a->seen)) {
        a->seen[n] = (char)key;
        a->seen[n + 1] = '\0';
    }
    if (key == a->open_again && key) {
        a->opened = edit_view_file_show(h, &sh, a->path, "again", a->client, a);
        return true;
    }
    if (key != a->take || !key)
        return false;
    if (a->close_on_take)
        fshost_close(h, key);
    return !a->say_no;
}

static void client_closed(void *arg, bool cancelled) {
    app_t *a = arg;
    a->closed++;
    a->cancelled = cancelled;
    a->holds_at_close = holds;
    strcat(events, "closed ");
}

static const fspager_client_t client = {.key = client_key, .closed = client_closed};
static const fspager_client_t no_key_client = {.closed = client_closed};
static const fspager_client_t bare_client;   // no callbacks at all

static void app_open(fshost_t *h, fslist_t *v, void *arg, size_t i) {
    app_t *a = arg;
    (void)i; (void)v;
    a->opens++;
    note_next = true;
    a->opened = edit_view_file_show(h, &sh, a->path, "message 1", a->client, a);
    note_next = false;
}

static void app_result(fshost_t *h, fslist_t *v, void *arg, int result) {
    app_t *a = arg;
    (void)h; (void)v;
    a->results++;
    a->result = result;
    strcat(events, "result ");
}

static const fslist_client_t app_client = {.open = app_open, .result = app_result};

// --- helpers -----------------------------------------------------------------------------------

#define MSG "/msg.txt"

static void make_file(const char *path, int lines) {
    char text[LINES * 24 + 1] = "";
    for (int i = 1; i <= lines; i++)
        snprintf(text + strlen(text), sizeof(text) - strlen(text), "line %02d of the message\n", i);
    CHECK_EQ(fs_mem_put(path, text, strlen(text)), FS_OK);
}

// A file of `lines` lines, long enough that a search through it takes many passes.
static void make_big_file(const char *path, int lines) {
    char *text = malloc((size_t)lines * 32 + 1);
    CHECK(text != NULL);
    text[0] = '\0';
    size_t n = 0;
    for (int i = 1; i <= lines; i++)
        n += (size_t)sprintf(text + n, "line %05d of the message\n", i);
    CHECK_EQ(fs_mem_put(path, text, n), FS_OK);
    free(text);
}

static void reset(void) {
    memset(&sh, 0, sizeof(sh));
    strcpy(sh.cwd, "/");
    memset(&app, 0, sizeof(app));
    app.path = MSG;
    app.client = &client;
    eprinted[0] = '\0';
    failed = 0;
    events[0] = '\0';
    job = NULL;
    host = NULL;
    running = false;
    mounted = true;
    holds = 0;
    no_block = no_window = note_next = false;
    cred = &FS_USER;
    view_block = NULL;
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    make_file(MSG, LINES);
    t_reset(24, 80);
}

static bool pass(void) {
    return running = job(&sh, job_arg, false);
}

static void key(int k) {
    job_key(&sh, k, job_arg);
    pass();
}

static void type(const char *s) {
    for (; *s; s++)
        key((unsigned char)*s);
}

// The list of three messages as a command's first view, its first frame out.
static void open_list(const fspager_client_t *c) {
    reset();
    app.client = c;
    host = fshost_new();
    list_source_t src = {.count = app_count, .row = app_row, .ctx = &app};
    fslist_t *v = fslist_new(&app_client, &app, "inbox", src, "");
    CHECK(host && v);
    fslist_run(v, host, &sh);
    CHECK(job != NULL);
    pass();
}

// ... and Enter on its first row: the pager opens over it.
static void open_pager(const fspager_client_t *c) {
    open_list(c);
    key('\r');
    CHECK(app.opened);
    CHECK_EQ(fshost_depth(host), 2);
}

static const char *status(void) {
    return t_line(t_rows - 1);
}

// --- tests -------------------------------------------------------------------------------------

TEST(the_file_is_shown_on_top_of_the_list_and_q_goes_back) {
    open_pager(&client);
    CHECK(!strcmp(t_line(0), "line 01 of the message"));
    CHECK_EQ(holds, 1);                                 // the card is held while it is read
    key('j');
    CHECK(strstr(status(), "message 1") != NULL);       // `name` heads the status row
    CHECK(!strcmp(t_line(0), "line 02 of the message"));
    key('q');
    CHECK_EQ(fshost_depth(host), 1);
    CHECK_EQ(holds, 0);
    CHECK_EQ(app.results, 1);
    CHECK_EQ(app.result, 0);                            // q: the pager's own result
    pass();                                             // (it is drawn on the pass after)
    CHECK(!strcmp(t_line(0), "message 1"));             // the list is shown whole again
    CHECK(running);
    CHECK(!job(&sh, job_arg, true));
}

TEST(the_client_is_offered_each_key_before_the_pager) {
    open_pager(&client);
    app.take = 0;
    type("jjk");
    CHECK(!strcmp(app.seen, "jjk"));
    CHECK(!strcmp(t_line(0), "line 02 of the message"));    // none was taken: the pager moved
    key('d');                                               // half a screen down (23 lines: 11)
    CHECK(!strcmp(t_line(0), "line 13 of the message"));
    CHECK_EQ(fshost_depth(host), 2);
    key(KEY_SHIFT_DOWN);                                    // offered as the key without Shift
    CHECK_EQ(app.last_key, KEY_DOWN);
    CHECK(!strcmp(t_line(0), "line 14 of the message"));
    CHECK(!job(&sh, job_arg, true));
}

TEST(a_key_the_client_takes_never_reaches_the_pager) {
    open_pager(&client);
    app.take = 'j';
    key('j');
    key('j');
    CHECK_EQ(app.keys, 2);
    CHECK(!strcmp(t_line(0), "line 01 of the message"));    // the pager did not scroll
    key('k');                                               // not taken: the pager has it
    key('d');
    CHECK(!strcmp(t_line(0), "line 12 of the message"));
    CHECK_EQ(fshost_depth(host), 2);
    CHECK_EQ(app.results, 0);                               // the view is still open
    CHECK(!job(&sh, job_arg, true));
}

TEST(the_keys_the_pager_would_use_can_be_taken_to_close_with_a_result) {
    open_pager(&client);
    app.take = 'd';
    app.close_on_take = true;
    key('d');                                               // the pager's half-page key
    CHECK_EQ(fshost_depth(host), 1);
    CHECK_EQ(app.results, 1);
    CHECK_EQ(app.result, 'd');                              // the list under it gets the key
    CHECK(running);
    CHECK(!job(&sh, job_arg, true));
}

// The pager scrolls sideways with Left; a client that takes it (the user's "back") gets it first.
TEST(the_client_can_take_left_which_the_pager_scrolls_with) {
    open_pager(&client);
    key(KEY_RIGHT);                                         // not taken: the pager's, sideways
    key(KEY_LEFT);
    CHECK_EQ(fshost_depth(host), 2);
    app.take = KEY_LEFT;
    app.close_on_take = true;
    key(KEY_SHIFT_LEFT);                                    // offered as Left
    CHECK_EQ(fshost_depth(host), 1);
    CHECK_EQ(app.result, KEY_LEFT);
    CHECK(!job(&sh, job_arg, true));
}

TEST(a_client_that_closes_the_view_and_says_no_still_has_the_key) {
    open_pager(&client);
    app.take = 'q';                                         // the pager's quit key, result 0
    app.close_on_take = true;
    app.say_no = true;
    key('q');
    CHECK_EQ(fshost_depth(host), 1);
    CHECK_EQ(app.results, 1);
    CHECK_EQ(app.result, 'q');                              // not the pager's 0
    CHECK(!job(&sh, job_arg, true));
}

TEST(a_scan_running_keeps_the_keys_from_the_client) {
    reset();
    make_big_file(MSG, 20000);                              // 500 KB: a search takes many passes
    app.take = 'd';
    app.close_on_take = true;
    host = fshost_new();
    list_source_t src = {.count = app_count, .row = app_row, .ctx = &app};
    fslist_t *v = fslist_new(&app_client, &app, "inbox", src, "");
    CHECK(host && v);
    fslist_run(v, host, &sh);
    pass();
    key('\r');
    CHECK(app.opened);
    type("/zzz\r");                                         // not in the file: the whole of it
    CHECK(!strcmp(app.seen, "/"));                          // (the typed text and Enter: the prompt's)
    key('d');                                               // the scan is running: the pager's
    key('d');
    CHECK(!strcmp(app.seen, "/"));
    CHECK_EQ(fshost_depth(host), 2);
    key(0x03);                                              // Ctrl-C stops the scan
    CHECK(strstr(status(), "stopped") != NULL);
    CHECK(!strcmp(app.seen, "/"));
    key('d');                                               // the scan is over: the client's
    CHECK(!strcmp(app.seen, "/d"));
    CHECK_EQ(fshost_depth(host), 1);
    CHECK_EQ(app.result, 'd');
    CHECK(!job(&sh, job_arg, true));
}

TEST(no_window_for_the_pager_is_said_and_the_file_is_given_back) {
    open_list(&client);
    no_window = true;
    key('\r');
    CHECK(!app.opened);
    CHECK(strstr(status(), "not enough free memory for the pager") != NULL);
    CHECK_EQ(fshost_depth(host), 1);
    CHECK_EQ(holds, 0);                                     // the file closed, the card not held
    CHECK_EQ(app.closed, 0);                                // `arg` is still the caller's
    CHECK_EQ(eprinted[0], '\0');
    no_window = false;
    key('\r');
    CHECK(app.opened);
    CHECK_EQ(holds, 1);
    CHECK(!job(&sh, job_arg, true));
    CHECK_EQ(holds, 0);
}

TEST(closed_comes_after_the_view_is_gone_and_before_the_result) {
    open_pager(&client);
    CHECK(view_block != NULL);
    app.take = 'u';
    app.close_on_take = true;
    key('u');
    CHECK(!strcmp(events, "freed closed result "));
    CHECK_EQ(app.closed, 1);
    CHECK_EQ(app.holds_at_close, 0);                        // the file and the hold were given back
    CHECK(!app.cancelled);
    // The same when the pager's own q ends it.
    events[0] = '\0';
    app.closed = app.results = 0;
    key('\r');
    CHECK_EQ(fshost_depth(host), 2);
    key('q');
    CHECK(!strcmp(events, "freed closed result "));
    CHECK(!job(&sh, job_arg, true));
}

TEST(the_session_ending_with_the_view_open_closes_it_and_everything_under) {
    open_pager(&client);
    app.take = 'j';
    key('j');
    CHECK(!job(&sh, job_arg, true));                        // the session's cancel
    CHECK_EQ(app.closed, 1);
    CHECK(app.cancelled);
    CHECK_EQ(app.holds_at_close, 0);
    CHECK_EQ(app.results, 0);                               // nothing under it hears a result
    CHECK(!strcmp(events, "freed closed "));
    CHECK_EQ(holds, 0);
}

TEST(a_client_without_a_key_callback_leaves_every_key_to_the_pager) {
    open_pager(&no_key_client);
    key('d');
    CHECK(!strcmp(t_line(0), "line 12 of the message"));
    key('q');
    CHECK_EQ(app.closed, 1);
    CHECK_EQ(app.result, 0);
    CHECK(!job(&sh, job_arg, true));
}

TEST(a_client_with_no_callbacks_and_no_client_at_all_work) {
    open_pager(&bare_client);
    key('d');
    CHECK(!strcmp(t_line(0), "line 12 of the message"));
    key('q');
    CHECK_EQ(app.results, 1);
    app.client = NULL;
    key('\r');
    CHECK(app.opened);
    key('j');
    CHECK(!strcmp(t_line(0), "line 02 of the message"));
    key('q');
    CHECK_EQ(app.results, 2);
    CHECK(!job(&sh, job_arg, true));
}

TEST(a_search_being_typed_is_the_pagers) {
    open_pager(&client);
    app.take = 'd';
    app.close_on_take = true;
    key('/');                                               // the pager's search prompt
    key('d');                                               // text for it, not a key for the client
    CHECK_EQ(fshost_depth(host), 2);
    CHECK(strstr(status(), "Search: d") != NULL);
    key('\r');
    CHECK_EQ(fshost_depth(host), 2);
    key('d');                                               // the prompt is over: offered again
    CHECK_EQ(fshost_depth(host), 1);
    CHECK(!strcmp(app.seen, "/d"));                        // not the d typed into the prompt, nor its Enter
    CHECK(!job(&sh, job_arg, true));
}

TEST(a_file_that_cannot_be_opened_is_said_on_the_list_and_nothing_is_kept) {
    open_list(&client);
    app.path = "/nothing.txt";
    key('\r');
    CHECK(!app.opened);
    CHECK_EQ(fshost_depth(host), 1);
    CHECK(strstr(status(), "message 1: /nothing.txt: ") != NULL);
    CHECK_EQ(app.closed, 0);                                // `closed` only for a view that opened
    CHECK_EQ(holds, 0);
    CHECK_EQ(eprinted[0], '\0');                            // not on the shell's error output
    CHECK_EQ(failed, 0);

    CHECK_EQ(fs_mkdir(&FS_USER, "/dir"), FS_OK);
    app.path = "/dir";
    key('j');
    key('\r');
    CHECK(!app.opened);
    CHECK(strstr(status(), "/dir: is a directory") != NULL);
    CHECK_EQ(fshost_depth(host), 1);

    mounted = false;
    app.path = MSG;
    key('j');
    key('\r');
    CHECK(!app.opened);
    CHECK(strstr(status(), "the card isn't mounted") != NULL);
    CHECK_EQ(holds, 0);
    mounted = true;
    key('j');
    key('\r');
    CHECK(app.opened);                                      // the same list, now with a card
    CHECK(!job(&sh, job_arg, true));
}

TEST(no_memory_for_the_view_is_said_and_the_caller_keeps_its_state) {
    open_list(&client);
    no_block = true;
    key('\r');
    CHECK(!app.opened);
    CHECK(strstr(status(), "out of memory") != NULL);
    CHECK_EQ(fshost_depth(host), 1);
    CHECK_EQ(app.closed, 0);
    no_block = false;
    key('j');
    key('\r');
    CHECK(app.opened);
    CHECK(!job(&sh, job_arg, true));
}

TEST(a_full_stack_refuses_with_the_host_message_and_gives_everything_back) {
    open_pager(&client);
    app.open_again = 'o';
    key('o');                                               // pager 3
    CHECK(app.opened);
    CHECK_EQ(fshost_depth(host), 3);
    key('o');                                               // pager 4
    CHECK(app.opened);
    CHECK_EQ(fshost_depth(host), 4);
    CHECK_EQ(FSHOST_DEPTH, 4);
    int closed = app.closed;
    key('o');                                               // no room for a fifth
    CHECK(!app.opened);
    CHECK_EQ(fshost_depth(host), 4);
    CHECK(strstr(status(), "too many open") != NULL);
    CHECK_EQ(holds, 3);                                     // the refused one holds nothing
    CHECK_EQ(app.closed, closed);
    CHECK(!job(&sh, job_arg, true));
    CHECK_EQ(holds, 0);
}

// `more <file>`, the pager as a command's first view: no client, the same keys.
TEST(more_is_the_same_pager_with_no_client) {
    reset();
    char a0[] = "more", a1[] = MSG;
    char *argv[] = {a0, a1};
    view_command(&sh, 2, argv);
    CHECK(job != NULL);
    pass();
    CHECK(!strcmp(t_line(0), "line 01 of the message"));
    key('d');                                               // d scrolls: nothing takes it
    CHECK(!strcmp(t_line(0), "line 12 of the message"));
    CHECK(strstr(status(), MSG) != NULL);                   // `more` shows the path
    key('g');
    CHECK(!strcmp(t_line(0), "line 01 of the message"));
    key('G');
    CHECK(!strcmp(t_line(0), "line 38 of the message"));    // the last screenful
    CHECK_EQ(holds, 1);
    key('q');
    CHECK(!running);
    CHECK_EQ(holds, 0);
    CHECK_EQ(eprinted[0], '\0');

    reset();                                                // a file that isn't there, as before
    char b1[] = "/nothing.txt";
    char *bad[] = {a0, b1};
    view_command(&sh, 2, bad);
    CHECK(job == NULL);
    CHECK(!strcmp(eprinted, "more: /nothing.txt: no such file\n"));
    CHECK_EQ(failed, 1);
    CHECK_EQ(holds, 0);
}

#ifdef SOS_FSPAGER_PSRAM
// --- over a PSRAM pool, as on the Plus 2 W (test_fspager_psram; psram.md §5, #1162, #1167) -----

#define POOL (1u << 20)
static _Alignas(16) uint8_t region[POOL];
static void *fill[64];

// The window of a file source is the pool's; the view's own block (1.9 KB, hot) stays in SRAM.
TEST(more_reads_a_file_into_a_window_in_the_pool) {
    reset();
    psheap_reset_for_test();
    CHECK(psheap_init(region, POOL));
    size_t fb = heap_bulk_fallbacks();
    make_big_file("/big.txt", 2000);
    char a0[] = "more", a1[] = "/big.txt";
    char *argv[] = {a0, a1};
    view_command(&sh, 2, argv);
    CHECK(job != NULL);
    pass();
    const pager_t *pg = ((const fshost_t *)job_arg)->stack[0].self;    // view_t starts with it
    CHECK_EQ(heap_pool_of(pg), HEAP_POOL_SRAM);
    CHECK_EQ(heap_pool_of(pg->win), HEAP_POOL_PSRAM);
    CHECK_EQ(heap_bulk_fallbacks(), fb);
    CHECK(!strcmp(t_line(0), "line 00001 of the message"));
    key('G');
    CHECK(!strcmp(t_line(t_rows - 2), "line 02000 of the message"));
    key('g');
    CHECK(!strcmp(t_line(0), "line 00001 of the message"));
    key('q');
    CHECK(!running);
    CHECK_EQ(heap_tag_used_in(HEAP_EDIT, HEAP_POOL_PSRAM), 0);
    psheap_reset_for_test();
}

// A protected file's window stays in SRAM, whatever pool there is (psram.md §3.3): `more` as
// root on /var/conf and /sys, and the pager over a list on a /var/conf file. No bulk request, so
// no fallback counted.
TEST(a_protected_files_window_stays_in_sram) {
    reset();
    psheap_reset_for_test();
    CHECK(psheap_init(region, POOL));
    cred = &FS_ROOT;
    make_big_file("/var/conf/x.conf", 2000);
    make_big_file("/sys/x", 2000);
    size_t fb = heap_bulk_fallbacks();
    const char *paths[] = {"/var/conf/x.conf", "/sys/x"};
    for (int i = 0; i < 2; i++) {
        char a0[] = "more", a1[64];
        snprintf(a1, sizeof(a1), "%s", paths[i]);
        char *argv[] = {a0, a1};
        view_command(&sh, 2, argv);
        CHECK(job != NULL);
        pass();
        const pager_t *pg = ((const fshost_t *)job_arg)->stack[0].self;
        CHECK_EQ(heap_pool_of(pg->win), HEAP_POOL_SRAM);
        CHECK_EQ(heap_tag_used_in(HEAP_EDIT, HEAP_POOL_PSRAM), 0);
        key('G');
        CHECK(!strcmp(t_line(t_rows - 2), "line 02000 of the message"));
        key('q');
        CHECK(!running);
    }
    CHECK_EQ(heap_bulk_fallbacks(), fb);
    // Over a list (edit_view_file_show()): the same rule.
    open_list(&client);
    cred = &FS_ROOT;
    make_big_file("/var/conf/x.conf", 2000);
    app.path = "/var/conf/x.conf";
    key('\r');
    CHECK(app.opened);
    const pager_t *pg = ((const fshost_t *)job_arg)->stack[1].self;
    CHECK_EQ(heap_pool_of(pg->win), HEAP_POOL_SRAM);
    CHECK_EQ(heap_bulk_fallbacks(), fb);
    CHECK(!job(&sh, job_arg, true));
    // A path that isn't absolute: the layer refuses it before any window (view.c would keep one
    // in SRAM, never less).
    open_list(&client);
    app.path = "msg.txt";
    key('\r');
    CHECK(!app.opened);
    CHECK_EQ(heap_tag_used_in(HEAP_EDIT, HEAP_POOL_PSRAM), 0);
    CHECK(!job(&sh, job_arg, true));
    psheap_reset_for_test();
}

// A full pool: the window falls back to SRAM (counted), and the pager reads the same.
TEST(a_full_pool_puts_the_window_in_sram) {
    reset();
    psheap_reset_for_test();
    CHECK(psheap_init(region, POOL));
    for (int i = 0; i < 64 && psheap_largest_free(); i++)
        fill[i] = heap_alloc_from(HEAP_HEALTH, HEAP_POOL_PSRAM, psheap_largest_free());
    size_t fb = heap_bulk_fallbacks();
    make_big_file("/big.txt", 2000);
    char a0[] = "more", a1[] = "/big.txt";
    char *argv[] = {a0, a1};
    view_command(&sh, 2, argv);
    CHECK(job != NULL);
    pass();
    const pager_t *pg = ((const fshost_t *)job_arg)->stack[0].self;
    CHECK_EQ(heap_pool_of(pg->win), HEAP_POOL_SRAM);
    CHECK_EQ(heap_bulk_fallbacks(), fb + 1);
    key('G');
    CHECK(!strcmp(t_line(t_rows - 2), "line 02000 of the message"));
    key('q');
    for (int i = 0; i < 64; i++) {
        heap_release(HEAP_HEALTH, fill[i]);
        fill[i] = NULL;
    }
    psheap_reset_for_test();
}
#endif

TEST_MAIN(
    RUN(the_file_is_shown_on_top_of_the_list_and_q_goes_back);
    RUN(the_client_is_offered_each_key_before_the_pager);
    RUN(a_key_the_client_takes_never_reaches_the_pager);
    RUN(the_keys_the_pager_would_use_can_be_taken_to_close_with_a_result);
    RUN(the_client_can_take_left_which_the_pager_scrolls_with);
    RUN(a_client_that_closes_the_view_and_says_no_still_has_the_key);
    RUN(a_scan_running_keeps_the_keys_from_the_client);
    RUN(no_window_for_the_pager_is_said_and_the_file_is_given_back);
    RUN(closed_comes_after_the_view_is_gone_and_before_the_result);
    RUN(the_session_ending_with_the_view_open_closes_it_and_everything_under);
    RUN(a_client_without_a_key_callback_leaves_every_key_to_the_pager);
    RUN(a_client_with_no_callbacks_and_no_client_at_all_work);
    RUN(a_search_being_typed_is_the_pagers);
    RUN(a_file_that_cannot_be_opened_is_said_on_the_list_and_nothing_is_kept);
    RUN(no_memory_for_the_view_is_said_and_the_caller_keeps_its_state);
    RUN(a_full_stack_refuses_with_the_host_message_and_gives_everything_back);
    RUN(more_is_the_same_pager_with_no_client);
#ifdef SOS_FSPAGER_PSRAM
    RUN(more_reads_a_file_into_a_window_in_the_pool);
    RUN(a_full_pool_puts_the_window_in_sram);
    RUN(a_protected_files_window_stays_in_sram);
    // The pager's cases again with their windows in the pool.
    psheap_reset_for_test();
    CHECK(psheap_init(region, POOL));
    RUN(the_file_is_shown_on_top_of_the_list_and_q_goes_back);
    RUN(a_scan_running_keeps_the_keys_from_the_client);
    RUN(a_search_being_typed_is_the_pagers);
    RUN(more_is_the_same_pager_with_no_client);
    psheap_reset_for_test();
#endif
)
