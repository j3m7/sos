// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `more` (src/shell/more.c) on a model of a terminal that wraps long lines and scrolls: what it shows, where
// it stops, its keys, and text that is hostile. The file is on the card in memory (src/fs/fs_mem.c); the
// shell's output goes through the real terminal filter, as in shell_core.c.

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/heap.h"
#include "core/heaptag.h"
#include "files/files.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "shell/keys.h"
#include "shell/more.h"
#include "shell/termtext.h"
#include "test.h"

// --- a terminal: rows without end, of which the last t_rows are on screen ----------------------

#define MAX_ROWS 6000
#define MAX_COLS 100
typedef struct {
    int cols, row, col;                     // col == cols: after the last column, the next one wraps
    char cell[MAX_ROWS][MAX_COLS][5];
} term_t;
static term_t term, plain;                  // what more showed, and the same text with no stop in it

// Its own idea of widths, not charwidth.c's: for the characters these tests use.
static int width_of(uint32_t cp) {
    if (cp >= 0x300 && cp <= 0x36F)
        return 0;
    return (cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0x1F600 && cp <= 0x1F64F) ? 2 : 1;
}

static void term_reset(term_t *t, int cols) {
    memset(t, 0, sizeof(*t));
    t->cols = cols;
}

static void term_text(term_t *t, const char *s, size_t n) {
    for (size_t i = 0; i < n;) {
        unsigned char c = (unsigned char)s[i];
        size_t l = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
        CHECK(i + l <= n);                  // whole characters
        CHECK(c == '\n' || c == '\t' || (c >= 0x20 && c != 0x7F));
        if (i + l > n || t->row + 1 >= MAX_ROWS)
            return;
        uint32_t cp = l == 1 ? c : c & (0x7Fu >> l);
        for (size_t k = 1; k < l; k++)
            cp = cp << 6 | ((unsigned char)s[i + k] & 0x3F);
        if (c == '\n') {
            t->row++;
            t->col = 0;
        } else if (c == '\t') {
            int stop = (t->col / 8 + 1) * 8;
            t->col = stop < t->cols ? stop : t->cols - 1;
        } else if (width_of(cp)) {
            int w = width_of(cp);
            if (t->col + w > t->cols) {
                t->row++;
                t->col = 0;
            }
            memcpy(t->cell[t->row][t->col], s + i, l);
            t->cell[t->row][t->col][l] = '\0';
            t->col += w;
        }
        i += l;
    }
}

static const char *row_text(const term_t *t, int row) {
    static char line[MAX_COLS * 5];
    line[0] = '\0';
    for (int c = 0; c < t->cols; c++)
        strcat(line, t->cell[row][c]);
    return line;
}

// --- the rest of the board ---------------------------------------------------------------------

static shell_t sh;
static shell_job_fn job;
static shell_key_fn job_key;
static void *job_arg;
static bool running;
static char eprinted[256];
static int failed, size_asked, rows, room;
static bool piped, no_terminal, catted, mounted, no_block;
static int holds;
static uint64_t now;
static termtext_t tt;

static int io_rows(void *ctx) { (void)ctx; return rows; }
static int io_columns(void *ctx) { (void)ctx; return no_terminal ? -1 : term.cols; }
static const shell_io_t ssh_io = {.rows = io_rows, .columns = io_columns};
static const shell_io_t console_io = {.console = true};

void shell_write(shell_t *s, const char *buf, size_t len) {
    char out[512];
    CHECK(len + 3 <= sizeof(out));
    size_t n = termtext_filter(&tt, (const uint8_t *)buf, len, out);
    CHECK(n == len && !memcmp(out, buf, n));        // it was filtered before it was counted
    CHECK_EQ(tt.n, 0);
    room -= (int)len;
    term_text(&term, out, n);
    if (n)
        s->term.at_line_start = out[n - 1] == '\n';
}
void shell_printf(shell_t *s, const char *fmt, ...) {
    char b[128];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    shell_write(s, b, (size_t)n);
}
void shell_eprintf(shell_t *s, const char *fmt, ...) {
    (void)s;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(eprinted + strlen(eprinted), sizeof(eprinted) - strlen(eprinted), fmt, ap);
    va_end(ap);
}
// The only sequences it may send.
void shell_term_ctl(shell_t *s, const char *seq) {
    (void)s;
    if (!strcmp(seq, "\r\x1b[K")) {
        memset(term.cell[term.row], 0, sizeof(term.cell[0]));
        term.col = 0;
    } else {
        CHECK(!strcmp(seq, "\x1b" "7\x1b[999;999H\x1b[6n\x1b" "8"));
        size_asked++;
    }
}
int shell_write_space(shell_t *s) { (void)s; return room; }
unsigned shell_width(shell_t *s) { (void)s; return (unsigned)term.cols; }
bool shell_session_terminal(shell_t *s) { (void)s; return !no_terminal; }
bool shell_output_piped(const shell_t *s) { (void)s; return piped; }
void shell_job_failed(shell_t *s) { (void)s; failed++; }
uint64_t shell_now_us(void) { return now; }
void shell_job_wait_until(shell_t *s, uint64_t at) { (void)s; (void)at; }
void shell_job_wait_room(shell_t *s, uint64_t at) { (void)s; (void)at; }
void shell_job_ready(shell_t *s) { (void)s; }
void shell_run_raw(shell_t *s, shell_job_fn step, shell_key_fn key, void *arg) {
    (void)s;
    job = step;
    job_key = key;
    job_arg = arg;
    running = true;
}
void files_cat(shell_t *s, const char *who, const char *arg) { (void)s; (void)who; (void)arg; catted = true; }
bool sdcard_mount(shell_t *s) { (void)s; return mounted; }
files_hold_t files_hold(void) { holds++; return 1; }
void files_release(files_hold_t h) { (void)h; holds--; }
const fs_cred_t *files_cred(const shell_t *s) { (void)s; return &FS_USER; }
size_t heap_free(void) { return (size_t)512 * 1024; }

void *__real_heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *__wrap_heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *__wrap_heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n) {
    return no_block ? NULL : __real_heap_zalloc_in(tag, cls, n);
}
static int reads_left;                      // then the card fails; -1: never
fs_err_t __real_fs_read(fs_file_t *f, void *buf, size_t len, size_t *got);
fs_err_t __wrap_fs_read(fs_file_t *f, void *buf, size_t len, size_t *got);
fs_err_t __wrap_fs_read(fs_file_t *f, void *buf, size_t len, size_t *got) {
    if (!reads_left)
        return FS_IO;
    reads_left -= reads_left > 0;
    return __real_fs_read(f, buf, len, got);
}

// A command that still runs: `live_step` bytes more of live_text a step, in a block that moves.
static const char *live_text;
static size_t live_len, live_at, live_step;
static char *live_buf;
static bool live_asks;
static int fed[4];
shell_fed_t shell_pipe_feed(shell_t *s, shell_feed_t how, char **text, size_t *len) {
    (void)s;
    fed[how]++;
    *text = NULL;
    *len = 0;
    if (how == SHELL_FEED_CANCEL || how == SHELL_FEED_QUIT || live_asks) {
        heap_release(HEAP_EDIT, live_buf);
        live_buf = NULL;
        return SHELL_FED_GONE;
    }
    if (how == SHELL_FEED_STEP)
        live_at = live_at + live_step < live_len ? live_at + live_step : live_len;
    char *moved = heap_alloc(HEAP_EDIT, live_at + 1);
    memcpy(moved, live_text, live_at);
    heap_release(HEAP_EDIT, live_buf);
    live_buf = moved;
    *text = moved;
    *len = live_at;
    if (how == SHELL_FEED_STEP && live_at < live_len)
        return SHELL_FED_MORE;
    live_buf = NULL;                        // more's now
    return SHELL_FED_DONE;
}

// --- helpers -----------------------------------------------------------------------------------

static size_t used;

static void reset(int r, int cols) {
    memset(&sh, 0, sizeof(sh));
    strcpy(sh.cwd, "/");
    sh.io = &ssh_io;
    sh.term.at_line_start = true;
    tt = (termtext_t)TERMTEXT_INIT;
    eprinted[0] = '\0';
    job = NULL;
    running = piped = no_terminal = catted = no_block = live_asks = false;
    mounted = true;
    failed = holds = size_asked = 0;
    memset(fed, 0, sizeof(fed));
    reads_left = -1;
    now = 0;
    rows = r;
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    term_reset(&term, cols);
    used = heap_tag_used(HEAP_EDIT);
}

static void pass(void) {
    room = 4096;
    if (running)
        running = job(&sh, job_arg, false);
}

static bool at_prompt(void) {
    size_t n = term.cols > 8 ? 8 : (size_t)term.cols - 1;
    return n == 8 ? !strncmp(row_text(&term, term.row), "--More--", 8)
                  : !strncmp(row_text(&term, term.row), "--More--", n) && term.col == (int)n;
}

// Passes until it waits for a key or has ended.
static void settle(void) {
    for (int i = 0; i < 5000 && running && !at_prompt(); i++)
        pass();
}

static void key(int k) {
    if (running)
        job_key(&sh, k, job_arg);
    pass();
    settle();
}

static void more(const char *file) {
    char a0[] = "more", a1[64];
    snprintf(a1, sizeof(a1), "%s", file);
    char *argv[] = {a0, a1};
    more_command(&sh, 2, argv);
}

static void more_file(const char *text, size_t len) {
    CHECK_EQ(fs_mem_put("/f", text, len), FS_OK);
    more("/f");
    settle();
}

static void more_live(const char *text, size_t len, size_t step) {
    live_text = text;
    live_len = len;
    live_step = step;
    live_at = 1;
    live_buf = heap_alloc(HEAP_EDIT, 1);
    live_buf[0] = text[0];
    CHECK(more_growing(&sh, "x", live_buf, 1));
    settle();
}

static void all_given_back(void) {
    CHECK(!running);
    CHECK_EQ(holds, 0);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), used);
}

static char *lines(int n) {
    static char text[40000];
    size_t at = 0;
    for (int i = 1; i <= n; i++)
        at += (size_t)sprintf(text + at, "line %d\n", i);
    return text;
}

// --- tests -------------------------------------------------------------------------------------

TEST(a_page_then_a_line_then_the_end) {
    reset(5, 40);
    char *t = lines(12);
    more_file(t, strlen(t));
    CHECK(at_prompt());
    CHECK_EQ(term.row, 4);                          // four lines, and the prompt on the fifth
    CHECK(!strcmp(row_text(&term, 0), "line 1"));
    CHECK(!strcmp(row_text(&term, 4), "--More--(32%)"));
    CHECK_EQ(holds, 1);
    key('\r');
    CHECK_EQ(term.row, 5);
    CHECK(!strcmp(row_text(&term, 4), "line 5"));   // where the prompt was
    key(' ');
    CHECK_EQ(term.row, 9);
    CHECK(!strcmp(row_text(&term, 8), "line 9"));
    key(' ');                                       // the last three: it ends by itself
    CHECK_EQ(term.row, 12);
    CHECK(!strcmp(row_text(&term, 11), "line 12"));
    CHECK(!strcmp(row_text(&term, 12), ""));
    CHECK(sh.term.at_line_start);
    CHECK_EQ(failed, 0);
    all_given_back();
}

TEST(a_text_that_fits_has_no_prompt) {
    for (int n = 1; n <= 4; n++) {                  // four fill the screen but for one row
        reset(5, 40);
        char *t = lines(n);
        more_file(t, strlen(t));
        CHECK_EQ(term.row, n);
        all_given_back();
    }
    reset(5, 40);
    more_file("", 0);
    CHECK_EQ(term.row, 0);
    all_given_back();
    reset(5, 40);
    more_file("no end of line", 14);
    CHECK(!strcmp(row_text(&term, 0), "no end of line"));
    CHECK(!sh.term.at_line_start);                  // the shell ends the line
    all_given_back();
}

TEST(q_and_ctrl_c_end_it_and_other_keys_do_nothing) {
    const int ends[] = {'q', 0x03};
    for (int i = 0; i < 2; i++) {
        reset(5, 40);
        char *t = lines(50);
        more_file(t, strlen(t));
        const int others[] = {'b', 'j', 'G', '/', 'h', 'Q', 0x1b, '\t', KEY_UP, KEY_DOWN, KEY_RESIZED, 0xff, 0};
        for (size_t k = 0; k < sizeof(others) / sizeof(others[0]); k++) {
            key(others[k]);
            CHECK(running && at_prompt());
            CHECK_EQ(term.row, 4);
        }
        key(ends[i]);
        CHECK_EQ(term.row, 4);
        CHECK(!strcmp(row_text(&term, 4), ""));     // the prompt is gone, the text stays
        CHECK(!strcmp(row_text(&term, 3), "line 4"));
        CHECK(sh.term.at_line_start);
        all_given_back();
    }
}

TEST(keys_typed_ahead_count_for_the_next_page) {
    reset(5, 40);
    char *t = lines(50);
    CHECK_EQ(fs_mem_put("/f", t, strlen(t)), FS_OK);
    more("/f");
    job_key(&sh, ' ', job_arg);
    job_key(&sh, '\r', job_arg);
    settle();
    CHECK_EQ(term.row, 9);                          // 4 + 4 + 1
    for (int i = 0; i < 1000; i++)                  // a key held down: no more than ten pages and one
        job_key(&sh, ' ', job_arg);
    pass();
    settle();
    CHECK(term.row <= 9 + 44);
    key('q');
    all_given_back();
}

TEST(wrapped_lines_count_as_the_rows_they_take) {
    reset(5, 10);
    char t[200] = "";
    memset(t, 'a', 35);                             // four rows
    strcpy(t + 35, "\nb\n");
    more_file(t, strlen(t));
    CHECK(at_prompt());
    CHECK_EQ(term.row, 4);
    CHECK(!strcmp(row_text(&term, 3), "aaaaa"));
    key(' ');
    CHECK(!strcmp(row_text(&term, 4), "b"));
    all_given_back();

    reset(5, 10);                                   // a line that goes on below the prompt
    memset(t, 'a', 45);
    strcpy(t + 45, "\n");
    more_file(t, strlen(t));
    CHECK_EQ(term.row, 4);
    CHECK(at_prompt());
    key('\r');
    CHECK(!strcmp(row_text(&term, 4), "aaaaa"));
    all_given_back();

    reset(5, 10);                                   // rows that are just full: no empty ones between
    for (int i = 0; i < 4; i++)
        memcpy(t + (ptrdiff_t)i * 11, "0123456789\n", 11);
    more_file(t, 44);
    CHECK_EQ(term.row, 4);
    all_given_back();
}

TEST(wide_characters_marks_and_tabs_are_counted) {
    reset(3, 9);                                    // four wide ones and a free column a row: two rows
    const char *wide = "\xe4\xb8\x80\xe4\xb8\x81\xe4\xb8\x82\xe4\xb8\x83\xe4\xb8\x84\xe4\xb8\x85\n";
    char t[200];
    snprintf(t, sizeof(t), "%sx\n", wide);
    more_file(t, strlen(t));
    CHECK_EQ(term.row, 2);
    CHECK(at_prompt());
    key('q');

    reset(3, 9);                                    // nine letters with marks: one row
    size_t n = 0;
    for (int i = 0; i < 9; i++)
        n += (size_t)sprintf(t + n, "e\xcc\x81");
    strcpy(t + n, "\nx\ny\n");
    more_file(t, strlen(t));
    CHECK_EQ(term.row, 2);
    CHECK(!strcmp(row_text(&term, 1), "x"));
    key('q');

    reset(3, 20);                                   // tabs stop at the last column
    strcpy(t, "a\tb\tc\t\t\td\nx\ny\n");
    more_file(t, strlen(t));
    CHECK_EQ(term.row, 2);
    CHECK(!strcmp(row_text(&term, 1), "x"));
    key('q');
    all_given_back();
}

// Every byte, alone and behind half a character; and sequences cut at the file buffer's end.
TEST(no_byte_of_the_text_reaches_the_terminal_as_control) {
    static char t[4096];
    reset(50, 80);
    size_t n = 0;
    for (int c = 0; c < 256; c++) {
        t[n++] = (char)c;
        t[n++] = (char)0xe4;
        t[n++] = (char)0xb8;
        t[n++] = (char)c;
    }
    more_file(t, n);                                // term_text() and shell_write() check
    while (running)
        key(' ');
    all_given_back();
    for (size_t at = 505; at <= 513; at++) {
        reset(50, 80);
        memset(t, 'a', 600);
        memcpy(t + at, "\x1b[2J\xf0\x9f\x98\x80\xe2\x80\xae\xc2\x9b", 14);
        more_file(t, 600);
        while (running)
            key(' ');
        int r = (int)at / 80, c = (int)at % 80;
        CHECK(!strcmp(term.cell[r][c], "."));       // ESC
        CHECK(!strcmp(term.cell[r][c + 4], "\xf0\x9f\x98\x80"));
        CHECK(!strcmp(term.cell[r][c + 6], "."));   // a bidi control
        CHECK(!strcmp(term.cell[r][c + 7], "."));   // CSI as one character
        all_given_back();
    }
}

static uint32_t seed = 1;
static unsigned rnd(unsigned n) {
    seed = seed * 1103515245u + 12345u;
    return (seed >> 16) % n;
}

// Any text, any screen: the rows are those of the text printed without a stop, and between two prompts
// there is exactly what the key asked for.
TEST(stops_change_nothing_of_what_is_shown) {
    static const char *const bits[] = {"\n", "\n", "\t", "a", "word ", "\xe4\xb8\x80", "\xe4\xb8\x80\xe4\xb8\x81",
                                       "\xcc\x81", "\xf0\x9f\x98\x80", "\x1b[2J", "\r", "\xc2\x9b", "\xff", "\xe4\xb8",
                                       "\xe2\x80\xae", "0123456789"};
    static char t[3000], f[3003];
    for (int round = 0; round < 3000; round++) {
        int r = 2 + (int)rnd(9), cols = 2 + (int)rnd(40);
        reset(r, cols);
        size_t n = 0, want = rnd(1500);
        while (n < want) {
            const char *b = bits[rnd(sizeof(bits) / sizeof(bits[0]))];
            memcpy(t + n, b, strlen(b));
            n += strlen(b);
        }
        if (!n)
            continue;
        termtext_t ft = TERMTEXT_INIT;
        size_t fn = termtext_filter(&ft, (const uint8_t *)t, n, f);
        fn += termtext_flush(&ft, f + fn);
        term_reset(&plain, cols);
        term_text(&plain, f, fn);
        if (round & 1)
            more_file(t, n);
        else
            more_live(t, n, 1 + rnd(300));
        int from = 0;
        unsigned asked = (unsigned)r - 1;
        for (int i = 0; i < 5000 && running; i++) {
            CHECK_EQ(term.row - from, (int)asked);
            from = term.row;
            bool page = rnd(2);
            asked = page ? (unsigned)r - 1 : 1;
            key(page ? ' ' : '\r');
        }
        CHECK_EQ(term.row, plain.row);
        CHECK(!memcmp(term.cell, plain.cell, sizeof(term.cell[0]) * (size_t)(plain.row + 1)));
        all_given_back();
        if (test_failures)
            return;
    }
}

TEST(a_running_command_is_shown_as_it_prints) {
    reset(5, 40);
    char *t = lines(6);
    live_text = t;
    live_len = strlen(t);
    live_step = 7;
    live_at = 7;
    live_buf = heap_alloc(HEAP_EDIT, 7);
    memcpy(live_buf, t, 7);
    CHECK(more_growing(&sh, "x", live_buf, 7));
    pass();
    CHECK(!strcmp(row_text(&term, 0), "line 1"));   // it doesn't wait for a whole page
    CHECK(running);
    settle();
    CHECK(!strcmp(row_text(&term, 4), "--More--")); // no percentage: nobody knows the end
    key(' ');
    CHECK(!strcmp(row_text(&term, 5), "line 6"));
    all_given_back();

    reset(5, 40);                                   // just a page: the prompt goes when the command ends
    t = lines(4);
    more_live(t, strlen(t), 7);
    for (int i = 0; i < 50; i++)
        pass();
    CHECK_EQ(term.row, 4);
    CHECK(!strcmp(row_text(&term, 4), ""));
    all_given_back();
}

TEST(the_keys_end_a_running_command_in_their_own_ways) {
    char *t = lines(500);
    reset(5, 40);
    more_live(t, strlen(t), 20);
    key('q');                                       // with a tee it runs on: the shell's matter
    CHECK_EQ(fed[SHELL_FEED_QUIT], 1);
    CHECK_EQ(fed[SHELL_FEED_STOP], 0);
    all_given_back();
    reset(5, 40);
    more_live(t, strlen(t), 20);
    key(0x03);
    CHECK_EQ(fed[SHELL_FEED_STOP], 1);
    all_given_back();
    reset(5, 40);
    more_live(t, strlen(t), 20);
    running = job(&sh, job_arg, true);              // the session has ended
    CHECK_EQ(fed[SHELL_FEED_CANCEL], 1);
    all_given_back();
    reset(5, 40);
    more_live(t, strlen(t), 20);
    live_asks = true;                               // it asked a question: the screen is the shell's
    pass();
    CHECK(!strcmp(row_text(&term, 4), ""));
    all_given_back();
}

TEST(the_console_is_asked_for_its_size) {
    reset(5, 40);
    sh.io = &console_io;
    char *t = lines(100);
    CHECK_EQ(fs_mem_put("/f", t, strlen(t)), FS_OK);
    more("/f");
    pass();
    CHECK_EQ(size_asked, 1);
    CHECK_EQ(term.row, 0);                          // nothing before the answer
    sh.in.keys.param[0] = 10;
    sh.in.keys.param[1] = 40;
    key(KEY_CURSOR_POS);
    CHECK_EQ(term.row, 9);
    key(KEY_ATTACHED);                              // after the console's password: the prompt again
    CHECK(at_prompt());
    key('q');
    all_given_back();

    reset(5, 80);                                   // no answer: 24 rows of 80
    sh.io = &console_io;
    CHECK_EQ(fs_mem_put("/f", t, strlen(t)), FS_OK);
    more("/f");
    pass();
    CHECK_EQ(term.row, 0);
    now = 500000;
    settle();
    CHECK_EQ(term.row, 23);
    CHECK_EQ(size_asked, 1);
    key('q');
    all_given_back();
}

TEST(a_slow_channel_loses_nothing) {
    reset(5, 40);
    char *t = lines(20);
    CHECK_EQ(fs_mem_put("/f", t, strlen(t)), FS_OK);
    more("/f");
    for (int i = 0; i < 500 && !at_prompt(); i++) {
        room = i % 3 ? i % 11 : 40;
        running = job(&sh, job_arg, false);
        CHECK(room >= 0);
    }
    CHECK_EQ(term.row, 4);
    CHECK(!strcmp(row_text(&term, 3), "line 4"));
    key('q');
    all_given_back();
}

TEST(without_a_terminal_it_prints_the_text) {
    char *t = lines(300);
    reset(5, 40);
    no_terminal = true;
    more_file(t, strlen(t));
    CHECK_EQ(term.row, 300);
    all_given_back();
    reset(5, 40);
    piped = true;
    more_file(t, strlen(t));
    CHECK(catted && !job);
}

TEST(what_cannot_be_read_is_said) {
    reset(5, 40);
    CHECK_EQ(fs_mkdir(&FS_USER, "/dir"), FS_OK);
    more("/dir");
    CHECK(!strcmp(eprinted, "more: /dir: is a directory\n"));
    eprinted[0] = '\0';
    more("/nothing");
    CHECK(!strcmp(eprinted, "more: /nothing: no such file\n"));
    CHECK_EQ(failed, 2);
    eprinted[0] = '\0';
    no_block = true;
    CHECK_EQ(fs_mem_put("/f", "x\n", 2), FS_OK);
    more("/f");
    CHECK(!strcmp(eprinted, "more: out of memory\n"));
    more_text(&sh, "x", heap_alloc(HEAP_EDIT, 4), 4);   // the block is given back all the same
    no_block = false;
    mounted = false;
    more("/f");
    CHECK(job == NULL);
    all_given_back();

    reset(5, 40);                                   // the card fails on the way
    char *t = lines(300);
    reads_left = 1;
    more_file(t, strlen(t));
    while (running)
        key(' ');
    CHECK(!strncmp(eprinted, "\nmore: ", 7));       // a line was cut there
    CHECK_EQ(failed, 1);
    all_given_back();
}

TEST_MAIN(
    RUN(a_page_then_a_line_then_the_end);
    RUN(a_text_that_fits_has_no_prompt);
    RUN(q_and_ctrl_c_end_it_and_other_keys_do_nothing);
    RUN(keys_typed_ahead_count_for_the_next_page);
    RUN(wrapped_lines_count_as_the_rows_they_take);
    RUN(wide_characters_marks_and_tabs_are_counted);
    RUN(no_byte_of_the_text_reaches_the_terminal_as_control);
    RUN(stops_change_nothing_of_what_is_shown);
    RUN(a_running_command_is_shown_as_it_prints);
    RUN(the_keys_end_a_running_command_in_their_own_ways);
    RUN(the_console_is_asked_for_its_size);
    RUN(a_slow_channel_loses_nothing);
    RUN(without_a_terminal_it_prints_the_text);
    RUN(what_cannot_be_read_is_said);
)
