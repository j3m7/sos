// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The file editor opened on top of another view (edit_file_show(), src/edit/edit.c): a list in the
// full-screen host, a key on its row that opens a file of the card, and what comes back: the
// file as saved, how the editor ended as the list's result, a refusal to open as words for the
// list's own bottom line, and nothing left over when the session ends with the editor open. The
// list (list.c), the host (fshost.c), the editor (editor.c) and edit.c are real, over the file
// layer's card in memory (src/fs/fs_mem.c); the terminal (fsterm.c) is the tiny one in
// termemu.h. `edit <file>` itself has its tests in test_edit_cmd.c.

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/heap.h"
#include "core/heaptag.h"
#include "edit/edit.h"
#include "edit/editor.h"
#include "edit/fsedit.h"
#include "edit/fshost.h"
#include "edit/fslist.h"
#include "edit/fsterm.h"
#include "files/files.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "shell/keys.h"
#include "termemu.h"
#include "test.h"

// --- the card: the layer's in memory ------------------------------------------------------------

#define DAY ((int64_t)1735603200)                   // 2024-12-31 00:00
#define HOUR 3600
#define CLOCK (DAY + 36 * HOUR)

static void put(const char *path, const char *text) {
    fs_mem_set_time(DAY + 2 * HOUR);
    CHECK_EQ(fs_mem_put(path, text, strlen(text)), FS_OK);
    fs_mem_set_time(CLOCK);
}

static bool there(const char *path) {
    char c;
    size_t n;
    return fs_mem_get(path, &c, 0, &n) == FS_OK;
}

static const char *text_of(const char *path) {
    static char buf[4097];
    size_t n;
    if (fs_mem_get(path, buf, sizeof(buf) - 1, &n) != FS_OK)
        return "(missing)";
    buf[n < sizeof(buf) - 1 ? n : sizeof(buf) - 1] = '\0';
    return buf;
}

// --- the rest of the board ---------------------------------------------------------------------

static int printed;                         // lines edit.c printed to the shell: none is right
static shell_job_fn job;
static shell_key_fn job_key;
static void *job_arg;

void shell_printf(shell_t *sh, const char *fmt, ...) { (void)sh; (void)fmt; printed++; }
void shell_run_raw(shell_t *sh, shell_job_fn step, shell_key_fn key, void *arg) {
    (void)sh;
    job = step;
    job_key = key;
    job_arg = arg;
}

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
    (void)sh; (void)t; (void)log_waiting;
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
static int left_cancelled;                  // the terminal given back by a session that went away
void fsterm_leave(shell_t *sh, screen_t *scr, bool cancel) {
    (void)sh; (void)scr;
    left_cancelled += cancel;
}
void fsterm_finish_row(shell_t *sh, screen_t *scr) { (void)sh; (void)scr; }
uint64_t fsterm_due(const shell_t *sh, const fsterm_t *t) { (void)sh; (void)t; return UINT64_MAX; }
uint64_t shell_now_us(void) { return 0; }
void shell_job_wait_until(shell_t *sh, uint64_t at_us) { (void)sh; (void)at_us; }
void shell_eprintf(shell_t *sh, const char *fmt, ...) { (void)sh; (void)fmt; printed++; }
void shell_job_failed(shell_t *sh) { (void)sh; }

static bool card_mounts = true;
static int mounted_for_shell;               // a mount that was given the shell to print to
bool sdcard_mount(shell_t *sh) {
    if (sh)
        mounted_for_shell++;
    return card_mounts;
}
files_card_t files_card(void) { return 1; }
files_hold_t files_hold(void) { return 1; }
void files_release(files_hold_t hold) { (void)hold; }
static bool writes_allowed = true;
bool files_write_allowed(const shell_t *sh, const char *path) {
    (void)sh; (void)path;
    return writes_allowed;
}
// files.c's, which also logs the change (not linked here): the same rule.
bool files_change_allowed(shell_t *sh, const char *path) {
    return files_write_allowed(sh, path);
}
static const fs_cred_t *cred = &FS_USER;
const fs_cred_t *files_cred(const shell_t *s) { (void)s; return cred; }

static size_t heap_spare;
size_t heap_free(void) { return heap_spare; }
void dirtable_reclaim(void);
void dirtable_reclaim(void) {}
// A small block can be refused (heap_zalloc_in() wrapped at link time, tests/CMakeLists.txt: the
// editor's file side and its view come from it).
static bool no_block;
void *__real_heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *__wrap_heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *__wrap_heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n) {
    return no_block ? NULL : __real_heap_zalloc_in(tag, cls, n);
}

// --- a program with a list: a folder of drafts --------------------------------------------------

typedef struct {
    const char *path;                       // what `w` opens
    int results, closed;
    int result;                             // the last one the editor gave back
    bool cancelled;
    bool opened;                            // what edit_file_show() answered
    char why[160];                          // ... and its words
    size_t why_cap;
} drafts_t;

static drafts_t drafts;
static shell_t sh;
static fshost_t *host;
static fslist_t *view;
static char events[64];

static size_t drafts_count(void *ctx) { (void)ctx; return 3; }
static void drafts_row(void *ctx, size_t i, char *out, size_t cap, size_t cols) {
    (void)ctx; (void)cols;
    snprintf(out, cap, "draft %zu", i + 1);
}

// A view of the test's own, to fill the host's stack.
typedef struct {
    screen_t scr;
    prompt_t prompt;
} filler_t;
static filler_t filler[FSHOST_DEPTH];
static int fillers;
static void no_begin(void *ctx) { (void)ctx; }
static size_t filler_row(void *ctx, int r, char *out) { (void)ctx; return screen_row_start(r, out); }
static void no_cursor(void *ctx, int *row, int *col, bool *shown) {
    (void)ctx;
    *row = *col = 1;
    *shown = false;
}
static void filler_key(fshost_t *h, void *self, int k) { (void)self; if (k == 'q') fshost_close(h, 0); }
static void filler_resize(void *self, int rows, int cols) {
    screen_resize(&((filler_t *)self)->scr, rows, cols);
}
static void filler_free(void *self) { (void)self; }
static const fsview_ops_t filler_ops = {
    .key = filler_key, .resize = filler_resize, .free = filler_free,
};

static void open_filler(fshost_t *h) {
    filler_t *f = &filler[fillers++];
    screen_init(&f->scr, no_begin, filler_row, no_cursor, f);
    prompt_init(&f->prompt);
    CHECK(fshost_open(h, &filler_ops, f, &f->scr, &f->prompt));
}

// Keys: w opens the editor on `path` over the list, v opens a view of nothing.
static void drafts_key(fshost_t *h, fslist_t *v, void *arg, int key, size_t i, bool tagged) {
    drafts_t *d = arg;
    (void)i; (void)tagged;
    if (key == 'w') {
        d->why[0] = '\0';
        d->opened = edit_file_show(h, d->path, d->why, d->why_cap);
        if (!d->opened)
            list_message(fslist_list(v), d->why);
    } else if (key == 'v') {
        open_filler(h);
    }
}

static void drafts_result(fshost_t *h, fslist_t *v, void *arg, int result) {
    drafts_t *d = arg;
    (void)h; (void)v;
    d->results++;
    d->result = result;
    strcat(events, "result ");
}

static void drafts_closed(void *arg, bool cancelled) {
    drafts_t *d = arg;
    d->closed++;
    d->cancelled = cancelled;
    strcat(events, "closed ");
}

static const fslist_client_t drafts_client = {
    .key = drafts_key, .result = drafts_result, .closed = drafts_closed,
};

// --- helpers -----------------------------------------------------------------------------------

#define CTRL_Q 0x11
#define CTRL_S 0x13

static bool running;

static bool pass(void) {
    return running = job(&sh, job_arg, false);
}

static void key(int k) {
    job_key(&sh, k, job_arg);
    pass();
}

static void reset(void) {
    memset(&sh, 0, sizeof(sh));
    strcpy(sh.cwd, "/");
    memset(&drafts, 0, sizeof(drafts));
    drafts.why_cap = sizeof(drafts.why);
    events[0] = '\0';
    job = NULL;
    fillers = 0;
    printed = 0;
    left_cancelled = 0;
    mounted_for_shell = 0;
    card_mounts = true;
    writes_allowed = true;
    no_block = false;
    heap_spare = (size_t)512 * 1024;
    cred = &FS_USER;
    fs_mem_reset();
    fs_init(fs_mem_own_lock(false));
    fs_mem_set_time(CLOCK);
    t_reset(24, 80);
}

// The list of drafts as a command's first view, its first frame out; `w` will open `path`.
static void open_list(const char *path) {
    reset();
    drafts.path = path;
    host = fshost_new();
    list_source_t src = {.count = drafts_count, .row = drafts_row, .ctx = &drafts};
    view = fslist_new(&drafts_client, &drafts, "drafts", src, "wv");
    CHECK(host && view);
    fslist_run(view, host, &sh);
    CHECK(job != NULL);
    pass();
}

// The editor's state, on top of the host's stack while it is open.
static editor_t *editor(void) {
    const fshost_t *h = job_arg;
    return h->stack[h->depth - 1].self;     // the fsedit_t starts with its editor_t (fsedit.c)
}

static const char *message(void) {
    return editor()->prompt.msg;
}

static void type(const char *s) {
    for (; *s; s++)
        key((unsigned char)*s);
}

static const char *list_message_now(void) {
    return fslist_list(view)->prompt.msg;
}

// The session ends from outside while views are open; false: it ended.
static void end_session(void) {
    CHECK(!job(&sh, job_arg, true));
    job = NULL;
}

// --- tests -------------------------------------------------------------------------------------

// Open, type, save, quit: the file is as saved, the list's result says saved, and the list is
// the top view again with the editor's memory gone.
TEST(a_saved_edit_comes_back_to_the_list) {
    open_list("/drafts/a.txt");
    put("/drafts/a.txt", "old\n");
    key('w');
    CHECK(drafts.opened);
    CHECK_EQ(fshost_depth(host), 2);
    CHECK(!strcmp(t_line(0), "old"));       // the editor is the screen now
    type("N");
    key(CTRL_S);
    CHECK(strstr(message(), "saved") != NULL);
    CHECK(!strcmp(text_of("/drafts/a.txt"), "Nold\n"));
    key(CTRL_Q);
    CHECK_EQ(fshost_depth(host), 1);
    CHECK_EQ(drafts.results, 1);
    CHECK_EQ(drafts.result, FSEDIT_SAVED);
    pass();                                 // the next pass draws the list
    CHECK(!strcmp(events, "result "));
    CHECK(!strcmp(t_line(0), "draft 1"));
    CHECK(!there("/drafts/a.txt.~edit"));
    CHECK_EQ(printed, 0);
    key('q');
    CHECK(!running);
    CHECK_EQ(drafts.closed, 1);
    CHECK(!strcmp(events, "result closed "));
}

// A file that isn't there is made on the first save, as `edit` does.
TEST(a_new_file_is_made_by_the_first_save) {
    open_list("/new.txt");
    key('w');
    CHECK(drafts.opened);
    CHECK(strstr(message(), "new file") != NULL);
    type("hello\r");
    key(CTRL_S);
    CHECK(!strcmp(text_of("/new.txt"), "hello\n"));
    key(CTRL_Q);
    CHECK_EQ(drafts.result, FSEDIT_SAVED);
    end_session();
}

// Quit with nothing changed: result 0, the file untouched.
TEST(an_untouched_file_gives_result_zero) {
    open_list("/x");
    put("/x", "same\n");
    key('w');
    key(CTRL_Q);
    CHECK_EQ(fshost_depth(host), 1);
    CHECK_EQ(drafts.results, 1);
    CHECK_EQ(drafts.result, 0);
    CHECK(!strcmp(text_of("/x"), "same\n"));
    end_session();
}

// Unsaved changes: the editor asks (Ctrl-Q again); quitting anyway drops them and says so.
TEST(quitting_with_unsaved_changes_drops_them) {
    open_list("/x");
    put("/x", "same\n");
    key('w');
    type("Z");
    key(CTRL_Q);                            // the editor's own question
    CHECK(strstr(message(), "unsaved changes") != NULL);
    CHECK_EQ(fshost_depth(host), 2);
    CHECK_EQ(drafts.results, 0);
    key(CTRL_Q);                            // yes
    CHECK_EQ(fshost_depth(host), 1);
    CHECK_EQ(drafts.result, FSEDIT_DISCARDED);
    CHECK(!strcmp(text_of("/x"), "same\n"));
    end_session();
}

// ... and the other way: answered by saving, then quitting.
TEST(saving_after_the_question_keeps_them) {
    open_list("/x");
    put("/x", "same\n");
    key('w');
    type("Z");
    key(CTRL_Q);
    key(CTRL_S);
    key(CTRL_Q);
    CHECK_EQ(fshost_depth(host), 1);
    CHECK_EQ(drafts.result, FSEDIT_SAVED);
    CHECK(!strcmp(text_of("/x"), "Zsame\n"));
    end_session();
}

// Saved, then changed again and dropped: both flags.
TEST(saved_then_changed_and_dropped_says_both) {
    open_list("/x");
    put("/x", "same\n");
    key('w');
    type("A");
    key(CTRL_S);
    type("B");
    key(CTRL_Q);
    key(CTRL_Q);
    CHECK_EQ(drafts.result, FSEDIT_SAVED | FSEDIT_DISCARDED);
    CHECK(!strcmp(text_of("/x"), "Asame\n"));
    end_session();
}

// The editor can be opened again from the list, on the same file, after it closed.
TEST(the_editor_opens_again_after_it_closed) {
    open_list("/x");
    put("/x", "one\n");
    key('w');
    type("1");
    key(CTRL_S);
    key(CTRL_Q);
    key('w');
    CHECK(!strcmp(t_line(0), "1one"));
    type("2");
    key(CTRL_S);
    key(CTRL_Q);
    CHECK_EQ(drafts.results, 2);
    CHECK(!strcmp(text_of("/x"), "21one\n"));
    end_session();
}

// A file over the editor's limit: words for the list's bottom line, nothing opened, nothing printed
// on the shell, and the list goes on.
TEST(a_file_too_big_is_refused_in_words) {
    open_list("/big");
    put("/big", "12345");
    CHECK_EQ(fs_mem_set_size("/big", EDITOR_MAX_TEXT + 1), FS_OK);
    key('w');
    CHECK(!drafts.opened);
    CHECK(!strcmp(drafts.why, "edit: /big: too big to edit (128 KB, 128 KB at most)"));
    CHECK_EQ(fshost_depth(host), 1);
    CHECK_EQ(drafts.results, 0);
    CHECK(strstr(list_message_now(), "too big to edit") != NULL);
    CHECK(strstr(t_line(t_rows - 1), "too big to edit") != NULL);
    CHECK_EQ(printed, 0);
    key('j');                               // the list still takes keys
    end_session();
}

TEST(a_directory_a_missing_card_and_the_root_are_refused) {
    open_list("/dir");
    CHECK_EQ(fs_mkdir(&FS_ROOT, "/dir"), FS_OK);
    key('w');
    CHECK(!strcmp(drafts.why, "edit: /dir: is a directory"));
    drafts.path = "/";
    key('w');
    CHECK(!strcmp(drafts.why, "edit: /: invalid name"));
    drafts.path = "/x";
    card_mounts = false;
    key('w');
    CHECK(!strcmp(drafts.why, "edit: no card"));
    CHECK_EQ(mounted_for_shell, 0);         // the shell's output is not the place to say it
    CHECK_EQ(fshost_depth(host), 1);
    CHECK_EQ(printed, 0);
    end_session();
}

TEST(a_path_too_long_is_refused_in_words) {
    char path[400];
    memset(path, 'a', sizeof(path));
    path[0] = '/';
    path[300] = '\0';
    open_list(path);
    key('w');
    CHECK(!drafts.opened);
    CHECK(strstr(drafts.why, "path too long") != NULL);
    CHECK_EQ(fshost_depth(host), 1);
    end_session();
}

// A relative path is the shell's: from its directory.
TEST(a_relative_path_starts_in_the_shells_directory) {
    open_list("note");
    CHECK_EQ(fs_mkdir(&FS_ROOT, "/d"), FS_OK);
    put("/d/note", "in d\n");
    strcpy(sh.cwd, "/d");
    key('w');
    CHECK(drafts.opened);
    CHECK(!strcmp(t_line(0), "in d"));
    end_session();
}

// No memory: for the editor's text (the heap has none to spare) and for its own blocks.
TEST(no_memory_is_refused_in_words) {
    open_list("/x");
    put("/x", "same\n");
    heap_spare = 1024;
    key('w');
    CHECK(!drafts.opened);
    CHECK(strstr(drafts.why, "edit: /x: not enough free memory") == drafts.why);
    CHECK_EQ(fshost_depth(host), 1);
    heap_spare = (size_t)512 * 1024;
    no_block = true;
    key('w');
    CHECK(!strcmp(drafts.why, "edit: out of memory"));
    no_block = false;
    key('w');                               // all given back: it opens now
    CHECK(drafts.opened);
    CHECK_EQ(printed, 0);
    end_session();
}

// A full stack: the words say so (and the host's own message is on the view under it), nothing
// of the editor stays, and a closed view makes room again.
TEST(a_full_view_stack_is_refused_in_words) {
    open_list("/x");
    put("/x", "same\n");
    while (fshost_depth(host) < FSHOST_DEPTH)
        open_filler(host);
    char why[96];
    unsigned opens = fs_mem_calls(FS_MEM_OPEN);
    CHECK(!edit_file_show(host, "/x", why, sizeof(why)));
    CHECK(!strcmp(why, "edit: can't open another view: too many open"));
    CHECK_EQ(fs_mem_calls(FS_MEM_OPEN), opens);     // refused before the file was read
    CHECK_EQ(fshost_depth(host), FSHOST_DEPTH);
    key('q');                               // one filler goes
    CHECK(edit_file_show(host, "/x", why, sizeof(why)));
    CHECK_EQ(fshost_depth(host), FSHOST_DEPTH);
    end_session();
}

// A path that can't be changed: it opens read only, a save says so, the file stays, and quitting
// after a change says it was dropped.
TEST(a_protected_path_opens_and_will_not_save) {
    open_list("/sys/x");
    put("/sys/x", "old\n");
    writes_allowed = false;
    key('w');
    CHECK(drafts.opened);
    CHECK(strstr(message(), "read only") != NULL);
    type("U");
    key(CTRL_S);
    CHECK(strstr(message(), "can only be changed by root") != NULL);
    key(CTRL_Q);
    key(CTRL_Q);
    CHECK_EQ(drafts.result, FSEDIT_DISCARDED);
    CHECK(!strcmp(text_of("/sys/x"), "old\n"));
    end_session();
}

// The layer's own refusal (the shell's cred may not write there): not saved, the temporary file
// gone, and the editor stays open for another try.
TEST(a_layer_refusal_leaves_the_file_alone) {
    open_list("/sys/x");
    put("/sys/x", "old\n");
    key('w');
    type("U");
    key(CTRL_S);
    CHECK(!strcmp(message(), "not saved: read-only"));
    CHECK(!there("/sys/x.~edit"));
    CHECK_EQ(fshost_depth(host), 2);
    cred = &FS_ROOT;
    key(CTRL_S);
    CHECK(strstr(message(), "saved") != NULL);
    key(CTRL_Q);
    CHECK_EQ(drafts.result, FSEDIT_SAVED);
    CHECK(!strcmp(text_of("/sys/x"), "Uold\n"));
    end_session();
}

// The session ends with the editor open (the SSH connection drops): the editor's file side and
// text are freed with the list's, the list is told it was cancelled, nothing is stored, and the
// leak check at exit (ASan) finds nothing.
TEST(a_session_ending_with_the_editor_open_frees_it) {
    open_list("/x");
    put("/x", "same\n");
    key('w');
    type("lost");
    CHECK_EQ(fshost_depth(host), 2);
    end_session();
    CHECK_EQ(left_cancelled, 1);
    CHECK_EQ(drafts.closed, 1);
    CHECK(drafts.cancelled);
    CHECK_EQ(drafts.results, 0);
    CHECK(!strcmp(text_of("/x"), "same\n"));
    CHECK(!strcmp(events, "closed "));      // no result, and nothing else
}

// A refusal after the editor's buffer was taken (the file can't be opened or read now): the
// buffer goes back with the view, nothing stays open, and the editor opens once the card is well.
TEST(a_read_failure_gives_everything_back) {
    open_list("/x");
    put("/x", "same\n");
    fs_mem_fail(FS_MEM_OPEN, 1, FS_IO);
    key('w');
    CHECK(!drafts.opened);
    CHECK(!strcmp(drafts.why, "edit: /x: the card failed a read or write (sd shows the counts)"));
    CHECK_EQ(fshost_depth(host), 1);
    fs_mem_fail(FS_MEM_READ, 1, FS_IO);
    key('w');
    CHECK(!drafts.opened);
    CHECK(!strcmp(drafts.why, "edit: /x: the card failed a read or write (sd shows the counts)"));
    CHECK_EQ(fshost_depth(host), 1);
    CHECK(strstr(list_message_now(), "the card failed") != NULL);
    CHECK_EQ(printed, 0);
    key('w');
    CHECK(drafts.opened);
    CHECK(!strcmp(t_line(0), "same"));
    end_session();
}

// A directory on the way that isn't there: the refusal for a path with no place to be, unlike a
// missing file, which is a new one.
TEST(a_missing_directory_on_the_way_is_refused) {
    open_list("/nodir/x");
    key('w');
    CHECK(!drafts.opened);
    CHECK(!strcmp(drafts.why, "edit: /nodir/x: no such directory"));
    CHECK_EQ(fshost_depth(host), 1);
    CHECK_EQ(printed, 0);
    end_session();
}

// Whether a text that can't be written (cap 0, or nowhere to put the words) is told is the
// caller's: nothing breaks.
TEST(a_caller_without_a_buffer_is_refused_quietly) {
    open_list("/dir");
    CHECK_EQ(fs_mkdir(&FS_ROOT, "/dir"), FS_OK);
    CHECK(!edit_file_show(host, "/dir", NULL, 0));
    char why[4] = "ab";
    CHECK(!edit_file_show(host, "/dir", why, 0));
    CHECK(!strcmp(why, "ab"));
    CHECK(!edit_file_show(host, "/dir", why, sizeof(why)));
    CHECK(!strcmp(why, "edi"));             // cut, still a string
    CHECK_EQ(fshost_depth(host), 1);
    end_session();
}

TEST_MAIN(
    RUN(a_saved_edit_comes_back_to_the_list);
    RUN(a_new_file_is_made_by_the_first_save);
    RUN(an_untouched_file_gives_result_zero);
    RUN(quitting_with_unsaved_changes_drops_them);
    RUN(saving_after_the_question_keeps_them);
    RUN(saved_then_changed_and_dropped_says_both);
    RUN(the_editor_opens_again_after_it_closed);
    RUN(a_file_too_big_is_refused_in_words);
    RUN(a_directory_a_missing_card_and_the_root_are_refused);
    RUN(a_path_too_long_is_refused_in_words);
    RUN(a_relative_path_starts_in_the_shells_directory);
    RUN(no_memory_is_refused_in_words);
    RUN(a_full_view_stack_is_refused_in_words);
    RUN(a_protected_path_opens_and_will_not_save);
    RUN(a_layer_refusal_leaves_the_file_alone);
    RUN(a_session_ending_with_the_editor_open_frees_it);
    RUN(a_read_failure_gives_everything_back);
    RUN(a_missing_directory_on_the_way_is_refused);
    RUN(a_caller_without_a_buffer_is_refused_quietly);
)
