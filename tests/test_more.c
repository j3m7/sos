// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `more <file>` (src/edit/view.c): the pager as a view of the full-screen host. The pager and the
// host are real, the file is on the card in memory (src/fs/fs_mem.c) and the terminal side
// (fsterm.c) is the tiny terminal in termemu.h, so the tests see what is shown.

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/heap.h"
#include "core/heaptag.h"
#include "edit/edit.h"
#include "edit/fshost.h"
#include "edit/pager.h"
#include "edit/fsterm.h"
#include "files/files.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "shell/keys.h"
#include "termemu.h"
#ifdef SOS_MORE_PSRAM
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
static bool pass_full;                      // shell_raw_pass_full(), until the step
void shell_raw_pass_full(shell_t *sh) { (void)sh; pass_full = true; }
void shell_input_drop(shell_t *sh, uint32_t n) { (void)sh; (void)n; }
void shell_input_lost(shell_t *sh, uint32_t n) { (void)sh; (void)n; }
void shell_raw_end_key(shell_t *sh, char c) { (void)sh; (void)c; }
static bool ctrl_c_first;                   // shell_raw_ctrl_c_first()
void shell_raw_ctrl_c_first(shell_t *sh, bool on) { (void)sh; ctrl_c_first = on; }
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
static int size_rows;                       // the size KEY_CURSOR_POS answers (0: no answer)
bool fsterm_size_key(shell_t *sh, fsterm_t *t, int key, int *rows, int *cols) {
    (void)sh; (void)t;
    if (key != KEY_CURSOR_POS || !size_rows)
        return false;
    *rows = size_rows;
    *cols = 80;
    return true;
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
        if (!n && scr->pause)
            return;                         // the view's share of the pass is drawn
        CHECK(n > 0);
        if (!n)
            return;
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

// Memory can be refused (heap_zalloc_in() is wrapped at link time, tests/CMakeLists.txt).
static bool no_block, no_window;
void *__real_heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *__wrap_heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *__wrap_heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n) {
    return no_block ? NULL : __real_heap_zalloc_in(tag, cls, n);
}
// The pager's window comes from here: refused, the view is made but the pager can't start.
void *__real_heap_alloc_or_reclaim_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *__wrap_heap_alloc_or_reclaim_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *__wrap_heap_alloc_or_reclaim_in(heap_tag_t tag, heap_class_t cls, size_t n) {
    return no_window ? NULL : __real_heap_alloc_or_reclaim_in(tag, cls, n);
}

static shell_t sh;
static bool running;

// Bytes read from the file (fs_read() is wrapped at link time, tests/CMakeLists.txt).
static size_t read_bytes;
fs_err_t __real_fs_read(fs_file_t *f, void *buf, size_t len, size_t *got);
fs_err_t __wrap_fs_read(fs_file_t *f, void *buf, size_t len, size_t *got);
fs_err_t __wrap_fs_read(fs_file_t *f, void *buf, size_t len, size_t *got) {
    read_bytes += len;
    return __real_fs_read(f, buf, len, got);
}

// --- helpers -----------------------------------------------------------------------------------

#define LINES 60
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
    eprinted[0] = '\0';
    failed = 0;
    job = NULL;
    running = false;
    mounted = true;
    holds = 0;
    no_block = no_window = false;
    pass_full = false;
    size_rows = 0;
    cred = &FS_USER;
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

static void more(void) {
    char a0[] = "more", a1[] = MSG;
    char *argv[] = {a0, a1};
    view_command(&sh, 2, argv);
}

// `more` on the file, its first frame out.
static void open_more(void) {
    reset();
    more();
    CHECK(job != NULL);
    pass();
}

static const char *status(void) {
    return t_line(t_rows - 1);
}

// --- tests -------------------------------------------------------------------------------------

TEST(more_shows_the_file_and_q_leaves) {
    open_more();
    CHECK(!strcmp(t_line(0), "line 01 of the message"));
    key('d');                                               // d scrolls
    CHECK(!strcmp(t_line(0), "line 12 of the message"));
    key(KEY_SHIFT_DOWN);                                    // the same as Down here
    CHECK(!strcmp(t_line(0), "line 13 of the message"));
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
    char a0[] = "more", *bad[] = {a0, b1};
    view_command(&sh, 2, bad);
    CHECK(job == NULL);
    CHECK(!strcmp(eprinted, "more: /nothing.txt: no such file\n"));
    CHECK_EQ(failed, 1);
    CHECK_EQ(holds, 0);
}

TEST(a_file_that_cannot_be_opened_is_said_and_nothing_is_kept) {
    reset();
    CHECK_EQ(fs_mkdir(&FS_USER, "/dir"), FS_OK);
    size_t used = heap_tag_used(HEAP_EDIT);
    char a0[] = "more", a1[] = "/dir";
    char *argv[] = {a0, a1};
    view_command(&sh, 2, argv);
    CHECK(job == NULL);
    CHECK(!strcmp(eprinted, "more: /dir: is a directory\n"));
    CHECK_EQ(failed, 1);
    mounted = false;                                        // (sdcard_mount() says why itself)
    more();
    CHECK(job == NULL);
    CHECK_EQ(holds, 0);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), used);
}

TEST(no_memory_is_said_and_everything_is_given_back) {
    reset();
    size_t used = heap_tag_used(HEAP_EDIT);
    no_block = true;                                        // none for the view
    more();
    CHECK(job == NULL);
    CHECK(strstr(eprinted, "out of memory") != NULL);
    CHECK_EQ(failed, 1);
    no_block = false;
    eprinted[0] = '\0';
    no_window = true;                                       // the view, but no window for the pager
    more();
    CHECK(job == NULL);
    CHECK(strstr(eprinted, "not enough free memory for the pager") != NULL);
    CHECK_EQ(failed, 2);
    CHECK_EQ(holds, 0);                                     // the file closed, the card not held
    CHECK_EQ(heap_tag_used(HEAP_EDIT), used);
    no_window = false;
    more();
    CHECK(job != NULL);
    pass();
    CHECK_EQ(holds, 1);
    CHECK(!job(&sh, job_arg, true));
}

TEST(the_session_ending_gives_everything_back) {
    reset();
    size_t used = heap_tag_used(HEAP_EDIT);
    more();
    pass();
    CHECK_EQ(holds, 1);
    CHECK(!job(&sh, job_arg, true));                        // the session's cancel
    CHECK_EQ(holds, 0);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), used);
}

TEST(a_search_takes_the_keys_and_ctrl_c_stops_it) {
    reset();
    make_big_file(MSG, 20000);                              // 500 KB: a search takes many passes
    more();
    pass();
    key('/');
    key('q');                                               // text for the prompt, not the quit key
    CHECK(running);
    CHECK(strstr(status(), "Search: q") != NULL);
    type("zz\r");                                           // not in the file: the whole of it
    key('d');                                               // the scan runs: d doesn't scroll
    CHECK(!strcmp(t_line(0), "line 00001 of the message"));
    key(0x03);
    CHECK(running);
    CHECK(strstr(status(), "stopped") != NULL);
    key('d');
    CHECK(!strcmp(t_line(0), "line 00012 of the message"));
    CHECK(!job(&sh, job_arg, true));
}

// 256 page keys at once on a long run without '\n': each pass of the main loop takes what its share
// of reading allows, and they all arrive in order.
TEST(page_keys_on_a_long_run_are_taken_over_passes) {
    enum { SIZE = 900 * 1024, LINES_IN = SIZE / PAGER_LINE_MAX + 1, ROWS = 23, KEYS = 256 };
    reset();
    char *text = malloc(SIZE);
    CHECK(text != NULL);
    memset(text, 'A', SIZE);
    CHECK_EQ(fs_mem_put(MSG, text, SIZE), FS_OK);
    free(text);
    more();
    pass();
    CHECK(ctrl_c_first);                        // Ctrl-C leaves: it overtakes keys that wait
    static int in[KEYS];
    long want = 0;                              // the top line the keys lead to
    const long stop = LINES_IN - ROWS;
    for (int i = 0; i < KEYS; i++) {
        in[i] = "  b j k b"[(i * 7 + i / 9) % 9];
        if (in[i] == ' ' || in[i] == 'b' || in[i] == 'j' || in[i] == 'k') {
            want += in[i] == ' ' ? ROWS : in[i] == 'b' ? -ROWS : in[i] == 'j' ? 1 : -1;
            want = want < 0 ? 0 : want > stop ? stop : want;
        }
    }
    const pager_t *pg = ((const fshost_t *)job_arg)->stack[0].self;    // view_t starts with it
    size_t at = 0, most = 0;
    int passes = 0;
    pass_full = false;
    while (running && passes++ < 20000 && (at < KEYS || pager_keys_wait(pg))) {
        size_t before = read_bytes;
        while (!pass_full && at < KEYS)         // as poll_raw(): keys, then the step
            job_key(&sh, in[at++], job_arg);
        pass_full = false;
        pass();
        if (read_bytes - before > most)
            most = read_bytes - before;
    }
    CHECK_EQ(at, KEYS);
    CHECK(!pager_keys_wait(pg));
    CHECK(most <= 2 * (PAGER_PASS_READ + 2 * PAGER_WINDOW));
    CHECK_EQ(pg->top_line, want);
    CHECK_EQ(pg->top, (size_t)want * PAGER_LINE_MAX);
    CHECK(!job(&sh, job_arg, true));
}

// A size answer that leaves the pager work to do (a taller terminal, the view past the new end):
// the key behind it in the same pass waits for that, and isn't lost.
TEST(a_key_behind_a_size_answer_waits_for_the_resize) {
    enum { SIZE = 900 * 1024, LINES_IN = SIZE / PAGER_LINE_MAX + 1 };
    reset();
    char *text = malloc(SIZE);
    CHECK(text != NULL);
    memset(text, 'A', SIZE);
    CHECK_EQ(fs_mem_put(MSG, text, SIZE), FS_OK);
    free(text);
    more();
    pass();
    const pager_t *pg = ((const fshost_t *)job_arg)->stack[0].self;
    for (int i = 0; i < 100 && (i < 2 || pager_keys_wait(pg)); i++) {
        if (i == 0)
            job_key(&sh, 'G', job_arg);
        pass_full = false;
        pass();
    }
    for (int i = 0; i < 100 && (pager_busy(pg) || pager_keys_wait(pg)); i++)
        pass();
    CHECK_EQ(pg->top_line, LINES_IN - 23);
    size_rows = 50;
    t_reset(50, 80);
    pass_full = false;
    job_key(&sh, KEY_CURSOR_POS, job_arg);
    CHECK(pass_full);                       // so poll_raw() keeps what follows
    for (int i = 0; i < 100 && (i < 1 || pager_keys_wait(pg)); i++) {
        pass_full = false;
        pass();
    }
    CHECK_EQ(pg->top_line, LINES_IN - 49);
    key('k');
    CHECK_EQ(pg->top_line, LINES_IN - 50);
    CHECK(!job(&sh, job_arg, true));
}

#ifdef SOS_MORE_PSRAM
// --- over a PSRAM pool, as on the Plus 2 W (test_more_psram; psram.md §5, #1162, #1167) -----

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
// root on /var/conf and /sys. No bulk request, so no fallback counted.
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
    RUN(more_shows_the_file_and_q_leaves);
    RUN(a_file_that_cannot_be_opened_is_said_and_nothing_is_kept);
    RUN(no_memory_is_said_and_everything_is_given_back);
    RUN(the_session_ending_gives_everything_back);
    RUN(a_search_takes_the_keys_and_ctrl_c_stops_it);
    RUN(page_keys_on_a_long_run_are_taken_over_passes);
    RUN(a_key_behind_a_size_answer_waits_for_the_resize);
#ifdef SOS_MORE_PSRAM
    RUN(more_reads_a_file_into_a_window_in_the_pool);
    RUN(a_full_pool_puts_the_window_in_sram);
    RUN(a_protected_files_window_stays_in_sram);
    // The pager's cases again with their windows in the pool.
    psheap_reset_for_test();
    CHECK(psheap_init(region, POOL));
    RUN(more_shows_the_file_and_q_leaves);
    RUN(a_search_takes_the_keys_and_ctrl_c_stops_it);
    RUN(page_keys_on_a_long_run_are_taken_over_passes);
    RUN(a_key_behind_a_size_answer_waits_for_the_resize);
    psheap_reset_for_test();
#endif
)
