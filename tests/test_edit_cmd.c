// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `edit <file>` (src/edit/edit.c), its card side: opening, saving through <file>.~edit, what a
// leftover .~edit means, a file changed since it was opened, a size past what fits (#539). The
// editor itself (editor.c) is real; edit.c reaches the card through the file layer (src/fs) over
// its card in memory (src/fs/fs_mem.c, an ext4 card as the ext4 backend shows it), with sizes
// and dates the test sets; the terminal side (fsterm.c) does nothing.

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>

#include "edit/edit.h"
#include "edit/editor.h"
#include "edit/fshost.h"
#include "edit/fsterm.h"
#include "files/files.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "core/heap.h"
#include "core/heaptag.h"
#include "core/memlimit.h"
#ifdef SOS_EDIT_PSRAM
#include "core/psheap.h"
#endif
#include "test.h"

// --- the card: the layer's in memory (src/fs/fs_mem.c) ------------------------------------------

// Times (UTC seconds): the day the test's files were put, and the clock
// that stamps a file the editor writes, at noon the next day.
#define DAY ((int64_t)1735603200)                   // 2024-12-31 00:00
#define HOUR 3600
#define CLOCK (DAY + 36 * HOUR)

// `text` put at `path`, stamped `t`.

// What is put on the card is nobody's (FS_USER's own: the editor's shell here), with the
// directories on its way; a test of root's file puts it with put_root().
static void own(const char *path, uint16_t uid) {
    char p[128];
    size_t len = strlen(path);
    for (size_t i = 1; i <= len && i < sizeof p; i++) {
        if (path[i] != '/' && path[i] != '\0')
            continue;
        memcpy(p, path, i);
        p[i] = '\0';
        (void)fs_set_owner(&FS_SYSTEM, p, uid, uid);
    }
}

static void put(const char *path, const char *text, int64_t t) {
    fs_mem_set_time(t);
    CHECK_EQ(fs_mem_put(path, text, strlen(text)), FS_OK);
    fs_mem_set_time(CLOCK);
    own(path, FS_UID_NOBODY);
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

// The card takes `n` more bytes of files, then it is full.
static void card_room(uint64_t n) {
    uint64_t total, free_bytes;
    CHECK_EQ(fs_space(&total, &free_bytes), FS_OK);
    fs_mem_set_capacity(total - free_bytes + n);
}

// --- the rest of the board ---------------------------------------------------------------------

static char out[8192];
static size_t out_len;
static shell_job_fn job;
static shell_key_fn job_key;
static void *job_arg;

void shell_printf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out + out_len, sizeof(out) - out_len, fmt, ap);
    va_end(ap);
    if (n > 0 && out_len + (size_t)n < sizeof(out))
        out_len += (size_t)n;
}

void shell_raw_pass_full(shell_t *sh) { (void)sh; }
void shell_input_drop(shell_t *sh, uint32_t n) { (void)sh; (void)n; }
void shell_input_lost(shell_t *sh, uint32_t n) { (void)sh; (void)n; }
void shell_raw_end_key(shell_t *sh, char c) { (void)sh; (void)c; }
void shell_raw_ctrl_c_first(shell_t *sh, bool on) { (void)sh; (void)on; }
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
static int nresized;                        // KEY_RESIZED handed to fsterm (#670)
bool fsterm_resized(fsterm_t *t, int key) {
    (void)t;
    if (key != KEY_RESIZED)
        return false;
    nresized++;
    return true;
}
bool fsterm_size_key(shell_t *sh, fsterm_t *t, int key, int *rows, int *cols) {
    (void)sh; (void)t; (void)key; (void)rows; (void)cols;
    return false;
}
bool fsterm_step(shell_t *sh, fsterm_t *t, int *log_waiting) {
    (void)sh; (void)t; (void)log_waiting;
    return false;
}
void fsterm_send(shell_t *sh, fsterm_t *t, screen_t *scr) { (void)sh; (void)t; (void)scr; }
void fsterm_leave(shell_t *sh, screen_t *scr, bool cancel) { (void)sh; (void)scr; (void)cancel; }
void fsterm_finish_row(shell_t *sh, screen_t *scr) { (void)sh; (void)scr; }
uint64_t fsterm_due(const shell_t *sh, const fsterm_t *t) { (void)sh; (void)t; return UINT64_MAX; }
// The host (fshost.c) besides: never waits here (fsterm_step() above says no frame), and has
// nothing to say for the editor.
uint64_t shell_now_us(void) { return 0; }
void shell_job_wait_until(shell_t *sh, uint64_t at_us) { (void)sh; (void)at_us; }
void shell_job_wait_event(shell_t *sh, uint32_t on, uint64_t at_us) {
    (void)on;
    shell_job_wait_until(sh, at_us);
}
static char said[512];              // the messages, since the last edit()
void shell_eprintf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    size_t n = strlen(said);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(said + n, sizeof(said) - n, fmt, ap);
    va_end(ap);
}
static int job_fails;
void shell_job_failed(shell_t *sh) { (void)sh; job_fails++; }
static bool output_piped;
bool shell_errors_kept(shell_t *s) { (void)s; return false; }
bool shell_output_piped(const shell_t *sh) { (void)sh; return output_piped; }

static bool mounted;
bool sdcard_mount(shell_t *sh) { (void)sh; return mounted; }
static files_card_t card_now = 1;
files_card_t files_card(void) { return card_now; }
files_hold_t files_hold(void) { return 1; }
void files_release(files_hold_t hold) { (void)hold; }
void files_note_change(shell_t *sh, const char *path) { (void)sh; (void)path; }
// Who the shell is to the layer: what the test sets, and which shell asked.
static const fs_cred_t *cred = &FS_USER;
static const shell_t *cred_asked_by;
const fs_cred_t *files_cred(const shell_t *s) {
    cred_asked_by = s;
    return cred;
}
static size_t heap_free_now;                // what heap_free() says: reset() sets 512 KB
size_t heap_free(void) { return heap_free_now; }
// The editor's file side and its view come from heap_zalloc_in(), wrapped at link time
// (tests/CMakeLists.txt): the `no_block`th one from now is refused (0: none).
static int no_block;
void *__real_heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *__wrap_heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *__wrap_heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n) {
    return no_block && !--no_block ? NULL : __real_heap_zalloc_in(tag, cls, n);
}

// --- helpers ----------------------------------------------------------------------------------

static shell_t sh;

static void reset(void) {
    memset(&sh, 0, sizeof(sh));
    strcpy(sh.cwd, "/");
    out_len = 0;
    out[0] = '\0';
    job = NULL;
    cred = &FS_USER;
    cred_asked_by = NULL;
    heap_free_now = 512 * 1024;
    mounted = true;
    no_block = 0;
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    fs_mem_set_time(CLOCK);
}

// edit <path>; true if the editor started.
static bool edit(const char *path) {
    char a0[] = "edit", a1[300];
    snprintf(a1, sizeof(a1), "%s", path);
    char *argv[] = {a0, a1};
    out_len = 0;
    out[0] = '\0';
    said[0] = '\0';
    job = NULL;
    edit_command(&sh, 2, argv);
    return job != NULL;
}

static void key(int k) {
    job_key(&sh, k, job_arg);
    job(&sh, job_arg, false);
}

// The editor's status message (the last thing it said).
static const char *message(void);

static void quit(void) {
    job(&sh, job_arg, true);                // cancel: frees it
    job = NULL;
}

#define CTRL_S 0x13

// --- tests ------------------------------------------------------------------------------------

// A file of the user's named x.~edit is not a leftover: a save of x leaves it alone (F183).
TEST(someone_elses_tilde_edit_survives_a_save) {
    reset();
    put("/x", "old\n", DAY + 2 * HOUR);
    put("/x.~edit", "mine, not a leftover\n", DAY - 30 * 24 * HOUR);    // older than x
    CHECK(edit("/x"));
    CHECK(strstr(message(), "saving needs it moved") != NULL);
    key('N');
    key(CTRL_S);
    CHECK(strstr(message(), "is in the way") != NULL);
    CHECK(!strcmp(text_of("/x.~edit"), "mine, not a leftover\n"));
    CHECK(!strcmp(text_of("/x"), "old\n"));
    CHECK_EQ(fs_remove(&FS_ROOT, "/x.~edit"), FS_OK);   // moved away: the save goes through
    key(CTRL_S);
    CHECK(strstr(message(), "saved") != NULL);
    CHECK(!strcmp(text_of("/x"), "Nold\n"));
    CHECK(!there("/x.~edit"));
    quit();
}

// A save keeps the file's mode: the temporary is private while written, then takes x's mode
// before its rename (permissions.md §5).
TEST(a_save_keeps_the_files_mode) {
    reset();
    put("/x", "old\n", DAY + 2 * HOUR);
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/x", 0750), FS_OK);
    CHECK(edit("/x"));
    key('N');
    key(CTRL_S);
    CHECK(strstr(message(), "saved") != NULL);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_ROOT, "/x", &st), FS_OK);
    CHECK_EQ(st.mode, 0750);
    CHECK(!strcmp(text_of("/x"), "Nold\n"));
    quit();
}

// Root's save of a user's file leaves it that user's, private or not.
TEST(roots_save_keeps_the_files_owner) {
    reset();
    cred = &FS_ROOT;
    put("/x", "old\n", DAY + 2 * HOUR);
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/x", 0600), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/x", 1000, 1001), FS_OK);
    CHECK(edit("/x"));
    key('N');
    key(CTRL_S);
    CHECK(strstr(message(), "saved") != NULL);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_ROOT, "/x", &st), FS_OK);
    CHECK_EQ(st.uid, 1000);
    CHECK_EQ(st.gid, 1001);
    CHECK_EQ(st.mode, 0600);
    CHECK(!strcmp(text_of("/x"), "Nold\n"));
    key('M');                                   // and the next save finds it as it was left
    key(CTRL_S);
    CHECK(strstr(message(), "saved") != NULL);
    CHECK_EQ(fs_stat(&FS_ROOT, "/x", &st), FS_OK);
    CHECK_EQ(st.uid, 1000);
    quit();
}

// A newer x.~edit beside x is a finished save cut before its rename: it is what opens, and
// Ctrl-S installs it (F183).
TEST(a_newer_tilde_edit_is_a_finished_save) {
    reset();
    put("/x", "old\n", DAY + 2 * HOUR);
    put("/x.~edit", "newer\n", DAY + 4 * HOUR);
    CHECK(edit("/x"));
    CHECK(strstr(message(), "finished save") != NULL);
    key(CTRL_S);
    CHECK(strstr(message(), "saved") != NULL);
    CHECK(!strcmp(text_of("/x"), "newer\n"));
    CHECK(!there("/x.~edit"));
    quit();
}

// x gone and only x.~edit there: the interrupted save is recovered, and saving replaces it.
TEST(only_a_tilde_edit_is_recovered) {
    reset();
    put("/x.~edit", "partial\n", DAY + 4 * HOUR);
    CHECK(edit("/x"));
    CHECK(strstr(message(), "recovered") != NULL);
    key(CTRL_S);
    CHECK(!strcmp(text_of("/x"), "partial\n"));
    CHECK(!there("/x.~edit"));
    quit();
}

// Changed on the card since it was opened (another size or time): the save asks first, and a
// second Ctrl-S saves over it (F188).
TEST(a_file_changed_since_open_is_not_overwritten_unasked) {
    reset();
    put("/x", "one\n", DAY + 2 * HOUR);
    CHECK(edit("/x"));
    key('A');
    put("/x", "one\nappended over SFTP\n", DAY + 6 * HOUR);
    key(CTRL_S);
    CHECK(strstr(message(), "changed on the card") != NULL);
    CHECK(!strcmp(text_of("/x"), "one\nappended over SFTP\n"));
    key(CTRL_S);                            // asked: now it saves
    CHECK(strstr(message(), "saved") != NULL);
    CHECK(!strcmp(text_of("/x"), "Aone\n"));
    // After a save, the comparison is with what was saved: no question for the next one.
    key('B');
    key(CTRL_S);
    CHECK(strstr(message(), "saved") != NULL);
    CHECK(!strcmp(text_of("/x"), "ABone\n"));      // typed after the A
    // The same size, within the same second: the time's fraction tells.
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_SYSTEM, "/x", &st), FS_OK);
    st.mtime.nsec += 1000;
    CHECK_EQ(fs_set_times(&FS_SYSTEM, "/x", st.mtime), FS_OK);
    key('C');
    key(CTRL_S);
    CHECK(strstr(message(), "changed on the card") != NULL);
    key(CTRL_S);
    CHECK(strstr(message(), "saved") != NULL);
    quit();
}

// A file that isn't there is made by the first save, in the shell's directory if the path is
// relative; opening it makes nothing.
TEST(a_new_file_is_made_by_the_first_save) {
    reset();
    CHECK_EQ(fs_mkdir(&FS_USER, "/notes"), FS_OK);
    strcpy(sh.cwd, "/notes");
    CHECK(edit("new.txt"));
    CHECK(strstr(message(), "new file") != NULL);
    CHECK(!there("/notes/new.txt"));
    key('h');
    key('i');
    key(CTRL_S);
    CHECK(strstr(message(), "saved") != NULL);
    CHECK(!strcmp(text_of("/notes/new.txt"), "hi"));
    CHECK(!there("/notes/new.txt.~edit"));
    quit();
}

// What can't be opened is said, the editor doesn't start, and nothing stays allocated.
static void refused(const char *path, const char *words) {
    size_t used = heap_tag_used(HEAP_EDIT);
    int fails = job_fails;
    CHECK(!edit(path));
    CHECK(strstr(said, words) != NULL);
    CHECK_EQ(job_fails, fails + 1);             // `edit x && y` runs no y
    CHECK_EQ(heap_tag_used(HEAP_EDIT), used);
}

TEST(what_cannot_be_opened_is_refused) {
    reset();
    CHECK_EQ(fs_mkdir(&FS_USER, "/dir"), FS_OK);
    refused("/dir", "edit: /dir: is a directory\n");
    refused("/none/x", "edit: /none/x: no such directory\n");  // a missing directory on the way
    CHECK(!there("/none/x"));
    char path[300];
    memset(path, 'a', sizeof(path));
    path[0] = '/';
    path[280] = '\0';                                   // past what a path may be
    refused(path, "path too long\n");
    path[252] = '\0';                                   // a path, but .~edit doesn't fit after it
    refused(path, "edit: path too long\n");
    mounted = false;                                    // (sdcard_mount() says why itself)
    refused("/x", "");
}

TEST(a_failed_read_or_no_memory_leaves_the_file_alone) {
    reset();
    put("/x", "old\n", DAY + 2 * HOUR);
    fs_mem_fail(FS_MEM_OPEN, 1, FS_IO);
    refused("/x", "edit: /x: ");
    fs_mem_fail(FS_MEM_READ, 1, FS_IO);
    refused("/x", "edit: /x: ");
    // The host, its row scratch, the file side, the view: each refused in turn.
    for (int i = 1; i <= 4; i++) {
        no_block = i;
        refused("/x", "edit: out of memory\n");
        CHECK_EQ(no_block, 0);
    }
    CHECK(!strcmp(text_of("/x"), "old\n"));
    no_block = 5;                                       // there are no more than those four
    CHECK(edit("/x"));
    CHECK_EQ(no_block, 1);
    no_block = 0;
    quit();
}

// The last rename failing leaves the text under x.~edit, which is then ours: the next Ctrl-S replaces it.
TEST(our_own_leftover_is_replaced) {
    reset();
    put("/x", "old\n", DAY + 2 * HOUR);
    CHECK(edit("/x"));
    key('Z');
    // A rename that fails (no room for the new name, FS_NOSPC, has its own way: below)
    fs_mem_fail(FS_MEM_RENAME, 2, FS_IO);
    key(CTRL_S);
    CHECK(strstr(message(), "only saved as x.~edit") != NULL);
    key(CTRL_S);
    CHECK(strstr(message(), "saved") != NULL);
    CHECK(!strcmp(text_of("/x"), "Zold\n"));
    quit();
}

// The old file goes only when its mode was read and given to the new one: a look that fails
// leaves it as it was, and the text under x.~save. The next Ctrl-S saves.
TEST(a_save_keeps_the_old_file_when_its_mode_cant_be_taken) {
    reset();
    put("/x", "old\n", DAY + 2 * HOUR);
    CHECK(edit("/x"));
    key('Z');
    unsigned removes = fs_mem_calls(FS_MEM_REMOVE), renames = fs_mem_calls(FS_MEM_RENAME);
    fs_mem_fail(FS_MEM_SET_MODE, 1, FS_IO);
    key(CTRL_S);
    CHECK(strstr(message(), "only saved as") != NULL);
    CHECK(!strcmp(text_of("/x"), "old\n"));
    CHECK(!strcmp(text_of("/x.~save"), "Zold\n"));
    CHECK_EQ(fs_mem_calls(FS_MEM_REMOVE), removes);
    CHECK_EQ(fs_mem_calls(FS_MEM_RENAME), renames);
    key(CTRL_S);
    CHECK(strstr(message(), "saved") != NULL && !strstr(message(), "only"));
    CHECK(!strcmp(text_of("/x"), "Zold\n"));
    quit();
}

// Sizes are 64-bit: 4 GB + 5 bytes is too big, not 5 bytes (F189).
TEST(a_size_past_four_gigabytes_is_too_big) {
    reset();
    put("/big", "12345", DAY + 2 * HOUR);
    CHECK_EQ(fs_mem_set_size("/big", (uint64_t)4 * 1024 * 1024 * 1024 + 5), FS_OK);
    CHECK(!edit("/big"));
    CHECK(strstr(said, "too big to edit") != NULL);
    CHECK(strstr(said, "changed while opening") == NULL);
}

static const char *message(void) {
    // The editor's status message lives in its editor_t, first in the editor's view (fsedit.c):
    // the host's first view (fshost.c).
    const editor_t *ed = ((const fshost_t *)job_arg)->stack[0].self;
    return ed->prompt.msg;
}

// An SSH window change (#670) goes to fsterm, which asks the size again; it is not a key for the
// text.
// Blocks the editor gives back (heap_release() wrapped at link time, tests/CMakeLists.txt):
// how many still held `release_mark` when they went.
static const char *release_mark;
static int released_marked;
void __real_heap_release(heap_tag_t tag, void *p);
void __wrap_heap_release(heap_tag_t tag, void *p);
void __wrap_heap_release(heap_tag_t tag, void *p) {
    if (p && release_mark) {
#ifdef SOS_EDIT_PSRAM
        size_t n = heap_pool_of(p) == HEAP_POOL_PSRAM ? psheap_usable(p) : malloc_usable_size(p);
#else
        size_t n = malloc_usable_size(p);
#endif
        size_t m = strlen(release_mark);
        for (size_t i = 0; i + m <= n; i++)
            if (!memcmp((char *)p + i, release_mark, m)) {
                released_marked++;
                break;
            }
    }
    __real_heap_release(tag, p);
}

// What the editor held of the file goes back to the heap zeroed: the text, and the buffers the
// save and the screen went through.
TEST(nothing_of_the_text_is_left_in_what_is_given_back) {
    reset();
    put("/s", "line one\nTextMark-5521 here\nline three\n", DAY + 2 * HOUR);
    release_mark = "TextMark-5521";
    released_marked = 0;
    CHECK(edit("/s"));
    key('x');
    key(CTRL_S);
    CHECK(strstr(message(), "saved") != NULL);
    quit();
    CHECK_EQ(released_marked, 0);
    release_mark = NULL;
}

TEST(a_window_change_goes_to_the_terminal_side) {
    reset();
    put("/x", "old\n", DAY + 2 * HOUR);
    CHECK(edit("/x"));
    nresized = 0;
    key(KEY_RESIZED);
    CHECK_EQ(nresized, 1);
    key('N');
    key(CTRL_S);
    CHECK(!strcmp(text_of("/x"), "Nold\n"));
    quit();
}

// --- the last saved text survives a save (failures and power cuts) ------------------------------

// While `guard_old` is set, one of x, x.~edit, x.~save and x.~save2 holds it or `guard_new`, whole, after
// every call a save makes that changes the card: the card as a power cut there would leave it.
static const char *guard_old, *guard_new;
static void guard(const char *after) {
    if (!guard_old)
        return;
    // A .~edit is never part of a text (open_file() takes a newer one for a finished save).
    if (there("/x.~edit") && strcmp(text_of("/x.~edit"), guard_old) &&
        strcmp(text_of("/x.~edit"), guard_new)) {
        fprintf(stderr, "x.~edit is not whole after %s\n", after);
        CHECK(!"x.~edit whole");
    }
    static const char *const names[] = {"/x", "/x.~edit", "/x.~save", "/x.~save2"};
    for (int i = 0; i < 4; i++)
        if (there(names[i]) && (!strcmp(text_of(names[i]), guard_old) ||
                                !strcmp(text_of(names[i]), guard_new)))
            return;
    fprintf(stderr, "no whole copy after %s\n", after);
    CHECK(!"a whole copy of the text");
}

fs_err_t __real_fs_open(fs_file_t *f, const fs_cred_t *who, const char *path, unsigned flags);
fs_err_t __wrap_fs_open(fs_file_t *f, const fs_cred_t *who, const char *path, unsigned flags);
fs_err_t __wrap_fs_open(fs_file_t *f, const fs_cred_t *who, const char *path, unsigned flags) {
    fs_err_t err = __real_fs_open(f, who, path, flags);
    guard("open");
    return err;
}
fs_err_t __real_fs_write(fs_file_t *f, const void *buf, size_t n, size_t *put_n);
fs_err_t __wrap_fs_write(fs_file_t *f, const void *buf, size_t n, size_t *put_n);
fs_err_t __wrap_fs_write(fs_file_t *f, const void *buf, size_t n, size_t *put_n) {
    fs_err_t err = __real_fs_write(f, buf, n, put_n);
    guard("write");
    return err;
}
static bool removes_fail;                   // as when power goes: what was written stays
fs_err_t __real_fs_remove(const fs_cred_t *who, const char *path);
fs_err_t __wrap_fs_remove(const fs_cred_t *who, const char *path);
fs_err_t __wrap_fs_remove(const fs_cred_t *who, const char *path) {
    if (removes_fail)
        return FS_IO;
    fs_err_t err = __real_fs_remove(who, path);
    guard("remove");
    return err;
}
fs_err_t __real_fs_rename(const fs_cred_t *who, const char *from, const char *to, unsigned flags);
fs_err_t __wrap_fs_rename(const fs_cred_t *who, const char *from, const char *to, unsigned flags);
fs_err_t __wrap_fs_rename(const fs_cred_t *who, const char *from, const char *to, unsigned flags) {
    fs_err_t err = __real_fs_rename(who, from, to, flags);
    guard("rename");
    return err;
}

// How the editor comes to hold text: x as saved; the text only in x.~edit after a failed rename;
// only x.~edit there (recovered); a newer x.~edit beside x (a finished save).
enum { PLAIN, ONLY_SAVED_AS, RECOVERED, FINISHED, STARTS };

static void save_start(int how) {
    reset();
    if (how != RECOVERED)
        put("/x", "old\n", DAY + 2 * HOUR);
    if (how == RECOVERED)
        put("/x.~edit", "old\n", DAY + 4 * HOUR);
    if (how == FINISHED) {
        put("/x", "older\n", DAY + 2 * HOUR);
        put("/x.~edit", "old\n", DAY + 4 * HOUR);
    }
    CHECK(edit("/x"));
    if (how == ONLY_SAVED_AS) {
        key('S');
        fs_mem_fail(FS_MEM_RENAME, 2, FS_IO);
        key(CTRL_S);
        CHECK(!strcmp(text_of("/x.~edit"), "Sold\n"));
    }
    key('N');
    guard_old = how == ONLY_SAVED_AS ? "Sold\n" : "old\n";
    guard_new = how == ONLY_SAVED_AS ? "SNold\n" : "Nold\n";
    guard("the start");
}

// After a save with whatever failed: a copy is there. `reopen`: the editor is left, and what a
// new one shows, or says is beside it, has the text. Otherwise a save with nothing failing puts
// the text in place and leaves no temporary file.
static void save_end(bool reopen) {
    guard("the save");
    if (reopen) {
        quit();
        CHECK(edit("/x"));
        const editor_t *ed = ((const fshost_t *)job_arg)->stack[0].self;
        char now[16] = {0};
        for (size_t i = 0; i < editor_len(ed) && i < sizeof(now) - 1; i++)
            now[i] = editor_at(ed, i);
        CHECK(!strcmp(now, guard_old) || !strcmp(now, guard_new) ||
              strstr(message(), "may hold more") != NULL);
        guard("reopening");
        guard_old = guard_new = NULL;
        quit();
        return;
    }
    key(CTRL_S);
    if (strstr(message(), "changed on the card"))   // the look after a save failed: it asks
        key(CTRL_S);
    CHECK(!strncmp(message(), "saved", 5));
    CHECK(!strcmp(text_of("/x"), guard_new));
    CHECK(!there("/x.~edit"));
    CHECK(!there("/x.~save"));
    CHECK(!there("/x.~save2"));
    guard_old = guard_new = NULL;
    quit();
}

// The card in memory runs them all; over ext4 (slow there) one failure at each call's first two.
#ifdef SOS_EXT4_TWIN_TEST
enum { NTHS = 2, WAYS = 1, TWICE = 0 };
#else
enum { NTHS = 4, WAYS = 4, TWICE = 1 };
#endif

TEST(a_save_that_fails_anywhere_keeps_a_whole_copy) {
    static const fs_mem_op_t ops[] = {FS_MEM_OPEN, FS_MEM_WRITE, FS_MEM_CLOSE, FS_MEM_STAT,
                                      FS_MEM_REMOVE, FS_MEM_RENAME, FS_MEM_SET_MODE};
    for (int how = 0; how < STARTS; how++)
        for (size_t i = 0; i < sizeof(ops) / sizeof(*ops); i++)
            for (unsigned nth = 1; nth <= NTHS; nth++)
                for (int from = 0; from < WAYS; from++) {      // once or from then on; reopened
                    save_start(how);
                    if (from & 1)
                        fs_mem_fail_from(ops[i], nth, FS_IO);
                    else
                        fs_mem_fail(ops[i], nth, FS_IO);
                    key(CTRL_S);
                    guard("the failed save");
                    fs_mem_fail(ops[i], 0, FS_OK);
                    save_end(from & 2);
                }
}

// Two failed saves in a row, whatever each fails at.
TEST(two_failed_saves_keep_a_whole_copy) {
    static const fs_mem_op_t ops[] = {FS_MEM_OPEN, FS_MEM_WRITE, FS_MEM_RENAME, FS_MEM_REMOVE};
    for (int how = 0; how < STARTS * TWICE; how++)
        for (size_t i = 0; i < 4; i++)
            for (size_t j = 0; j < 4; j++)
                for (unsigned n = 1; n <= 2; n++)
                    for (unsigned m = 1; m <= 2; m++) {
                        save_start(how);
                        fs_mem_fail_from(ops[i], n, FS_IO);
                        key(CTRL_S);
                        fs_mem_fail(ops[i], 0, FS_OK);
                        fs_mem_fail_from(ops[j], m, FS_IO);
                        key(CTRL_S);
                        fs_mem_fail(ops[j], 0, FS_OK);
                        save_end(false);
                    }
}

// A save stopped while its copy is being written, the copy left behind (a power cut leaves a
// prefix of it: test_fs_ext4_cuts.c): it isn't under the name that is taken for a finished save.
TEST(a_save_cut_while_writing_is_not_taken_for_a_finished_one) {
    reset();
    put("/x", "old\n", DAY + 2 * HOUR);
    CHECK(edit("/x"));
    key('N');
    fs_mem_fail(FS_MEM_WRITE, 1, FS_IO);
    removes_fail = true;
    key(CTRL_S);
    removes_fail = false;
    CHECK(!there("/x.~edit"));
    CHECK(there("/x.~save"));
    quit();
    CHECK(edit("/x"));
    CHECK(strstr(message(), "finished save") == NULL);
    CHECK(strstr(message(), "may hold more") != NULL);
    const editor_t *ed = ((const fshost_t *)job_arg)->stack[0].self;
    CHECK_EQ(editor_len(ed), 4);
    CHECK_EQ(editor_at(ed, 0), 'o');
    quit();
}

// A full card: the recovered text stays where it is.
TEST(a_full_card_keeps_the_recovered_text) {
    reset();
    put("/x.~edit", "old\n", DAY + 4 * HOUR);
    CHECK(edit("/x"));
    key('N');
    card_room(2);
    key(CTRL_S);
    CHECK(!strcmp(message(), "not saved: the card is full"));
    CHECK(!strcmp(text_of("/x.~edit"), "old\n"));
    CHECK(!there("/x.~save"));
    fs_mem_set_capacity(FS_MEM_CAPACITY);
    key(CTRL_S);
    CHECK(!strcmp(text_of("/x"), "Nold\n"));
    quit();
}

// A x.~save that isn't ours stays, newer or older: the save goes round it.
TEST(someone_elses_tilde_save_is_left_alone) {
    reset();
    put("/x.~edit", "old\n", DAY + 4 * HOUR);
    put("/x.~save", "mine\n", DAY);
    CHECK(edit("/x"));
    CHECK(strstr(message(), "recovered") != NULL);
    key(CTRL_S);
    CHECK(!strncmp(message(), "saved", 5));
    CHECK(!strcmp(text_of("/x.~save"), "mine\n"));
    CHECK(!strcmp(text_of("/x"), "old\n"));
    CHECK(!there("/x.~edit"));
    CHECK(!there("/x.~save2"));
    quit();

    put("/x.~save", "newer\n", DAY + 40 * HOUR);
    CHECK(edit("/x"));
    CHECK(strstr(message(), "x.~save is newer") != NULL);
    quit();
}

// A x.~save left by a failed save, removed since: the next failed save uses the name again, and
// its text stays there.
TEST(a_tilde_save_name_used_again_keeps_its_text) {
    reset();
    put("/x.~edit", "old\n", DAY + 4 * HOUR);
    CHECK(edit("/x"));
    key('N');
    fs_mem_fail_from(FS_MEM_RENAME, 1, FS_IO);
    key(CTRL_S);
    CHECK(strstr(message(), "only saved as x.~save:") != NULL);
    CHECK_EQ(fs_remove(&FS_ROOT, "/x.~save"), FS_OK);
    key('M');
    key(CTRL_S);
    CHECK(strstr(message(), "only saved as x.~save:") != NULL);
    CHECK(!strcmp(text_of("/x.~save"), "NMold\n"));
    fs_mem_fail(FS_MEM_RENAME, 0, FS_OK);
    quit();
}

// Another card put in: what a failed save leaves there is the editor's own on the next one.
TEST(a_failed_save_on_another_card_can_be_tried_again) {
    reset();
    put("/x", "old\n", DAY + 2 * HOUR);
    CHECK(edit("/x"));
    key('N');
    card_now++;
    key(CTRL_S);
    CHECK(strstr(message(), "not saved") != NULL);
    fs_mem_fail(FS_MEM_RENAME, 2, FS_IO);
    key(CTRL_S);
    CHECK(strstr(message(), "only saved as x.~edit") != NULL);
    key(CTRL_S);
    CHECK(!strncmp(message(), "saved", 5));
    CHECK(!strcmp(text_of("/x"), "Nold\n"));
    CHECK(!there("/x.~edit"));
    quit();
    card_now = 1;
}

// The old name removed for room and the rename failing too: the next save still has its mode.
TEST(a_file_removed_for_room_keeps_its_mode) {
    reset();
    put("/x", "old\n", DAY + 2 * HOUR);
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/x", 0600), FS_OK);
    CHECK(edit("/x"));
    key('N');
    fs_mem_fail_from(FS_MEM_RENAME, 2, FS_NOSPC);
    key(CTRL_S);
    CHECK(strstr(message(), "only saved as x.~edit") != NULL);
    CHECK(!there("/x"));
    fs_mem_fail(FS_MEM_RENAME, 0, FS_OK);
    key(CTRL_S);
    if (strstr(message(), "changed on the card"))
        key(CTRL_S);
    CHECK(!strncmp(message(), "saved", 5));
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_ROOT, "/x", &st), FS_OK);
    CHECK_EQ(st.mode, 0600);
    quit();
}

// The saved file has the mode and owner it had, by whatever road the text got to it: a retry after
// a failed rename, a recovery, two renames refused for want of room, the card mounted again; the
// user's own file, and another user's saved by root.
enum { RETRY, FROM_COPY, TWO_FULL, AGAIN_RECOVERED, AGAIN_RETRY, AGAIN_NO_FILE, AGAIN_TWO_FULL,
       ROADS };

#ifdef SOS_EXT4_TWIN_TEST
enum { LOOKS = 0 };                         // slow there
#else
enum { LOOKS = 12 };
#endif

static void save_again(void) {
    key(CTRL_S);
    if (strstr(message(), "card changed") || strstr(message(), "changed on the card"))
        key(CTRL_S);
}

// And with a look at the card failing at any one place of the last save.
TEST(the_mode_and_owner_stay_by_every_road) {
    for (int root = 0; root < 2; root++)
        for (int road = 0; road < ROADS; road++)
        for (unsigned look = 0; look <= LOOKS; look++) {
            reset();
            const char *first = road == FROM_COPY || road == AGAIN_RECOVERED ? "/x.~edit" : "/x";
            put(first, "old\n", DAY + 2 * HOUR);
            CHECK_EQ(fs_set_mode(&FS_ROOT, first, 0600), FS_OK);
            if (root) {
                cred = &FS_ROOT;
                CHECK_EQ(fs_set_owner(&FS_ROOT, first, 1000, 1001), FS_OK);
            }
            fs_stat_t was, st;
            CHECK_EQ(fs_stat(&FS_ROOT, first, &was), FS_OK);
            CHECK(edit("/x"));
            key('N');
            if (road == RETRY || road == AGAIN_RETRY) {
                fs_mem_fail(FS_MEM_RENAME, 2, FS_IO);
                key(CTRL_S);
                CHECK(strstr(message(), "only saved as x.~edit") != NULL);
            } else if (road == TWO_FULL || road == AGAIN_NO_FILE || road == AGAIN_TWO_FULL) {
                fs_mem_fail_from(FS_MEM_RENAME, 2, FS_NOSPC);
                key(CTRL_S);
                CHECK(!there("/x"));
                if (road == TWO_FULL || road == AGAIN_TWO_FULL) {
                    fs_mem_fail_from(FS_MEM_RENAME, 1, FS_NOSPC);
                    key(CTRL_S);
                    CHECK(!there("/x.~edit"));
                }
                fs_mem_fail(FS_MEM_RENAME, 0, FS_OK);
            }
            if (road >= AGAIN_RECOVERED)
                card_now++;
            if (look) {
                if (road >= AGAIN_RECOVERED)
                    key(CTRL_S);            // the card's warning
                fs_mem_fail(FS_MEM_STAT, look, FS_IO);
                save_again();
                fs_mem_fail(FS_MEM_STAT, 0, FS_OK);
                if (there("/x")) {
                    CHECK_EQ(fs_stat(&FS_ROOT, "/x", &st), FS_OK);
                    CHECK_EQ(st.mode, 0600);
                    CHECK_EQ(st.uid, was.uid);
                }
                key('M');
                key(0x7f);                  // something to save again
            }
            save_again();
            CHECK(!strncmp(message(), "saved", 5));
            CHECK(!strcmp(text_of("/x"), "Nold\n"));
            CHECK_EQ(fs_stat(&FS_ROOT, "/x", &st), FS_OK);
            CHECK_EQ(st.mode, 0600);
            CHECK_EQ(st.uid, was.uid);
            CHECK_EQ(st.gid, was.gid);
            CHECK(!there("/x.~edit"));
            quit();
            card_now = 1;
        }
}

// The file gone from under the editor, or a card without it put in: the next save makes it as
// it was.
TEST(a_file_that_went_comes_back_with_its_mode_and_owner) {
    reset();
    put("/x", "old\n", DAY + 2 * HOUR);
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/x", 0600), FS_OK);
    cred = &FS_ROOT;
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/x", 1000, 1001), FS_OK);
    CHECK(edit("/x"));
    key('N');
    CHECK_EQ(fs_remove(&FS_ROOT, "/x"), FS_OK);
    card_now++;
    save_again();
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_ROOT, "/x", &st), FS_OK);
    CHECK_EQ(st.mode, 0600);
    CHECK_EQ(st.uid, 1000);
    CHECK_EQ(st.gid, 1001);
    quit();
    card_now = 1;
}

// A directory where the file was gives nothing: not to the file, not to a copy of the text.
TEST(a_directory_in_the_files_place_gives_no_mode) {
    reset();
    put("/x", "old\n", DAY + 2 * HOUR);
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/x", 0600), FS_OK);
    cred = &FS_ROOT;
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/x", 1000, 1001), FS_OK);
    CHECK(edit("/x"));
    key('N');
    CHECK_EQ(fs_remove(&FS_ROOT, "/x"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_ROOT, "/x"), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/x", 0777), FS_OK);
    key(CTRL_S);
    CHECK(strstr(message(), "only saved as x.~save") != NULL);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_ROOT, "/x.~save", &st), FS_OK);
    CHECK_EQ(st.mode, 0600);
    CHECK(!there("/x.~edit"));
    CHECK_EQ(fs_remove(&FS_ROOT, "/x"), FS_OK);
    save_again();
    CHECK_EQ(fs_stat(&FS_ROOT, "/x", &st), FS_OK);
    CHECK_EQ(st.mode, 0600);
    CHECK_EQ(st.uid, 1000);
    quit();
}

// The file on another card is not the one that was opened: its mode isn't remembered.
TEST(another_cards_file_leaves_the_remembered_mode) {
    reset();
    put("/x", "old\n", DAY + 2 * HOUR);
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/x", 0600), FS_OK);
    CHECK(edit("/x"));
    key('N');
    card_now++;
    put("/x", "other\n", DAY + 6 * HOUR);
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/x", 0666), FS_OK);
    key(CTRL_S);                            // the card's warning
    key(CTRL_S);                            // and the file's
    fs_mem_fail_from(FS_MEM_RENAME, 1, FS_IO);
    key(CTRL_S);
    fs_mem_fail(FS_MEM_RENAME, 0, FS_OK);
    CHECK_EQ(fs_remove(&FS_ROOT, "/x"), FS_OK);
    save_again();
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_ROOT, "/x", &st), FS_OK);
    CHECK_EQ(st.mode, 0600);
    quit();
    card_now = 1;
}

// A mode that couldn't be looked at when the file was opened: private, not the default.
TEST(a_mode_not_seen_at_the_open_is_private) {
    for (unsigned look = 1; look <= 12; look++) {
        reset();
        put("/x", "old\n", DAY + 2 * HOUR);
        CHECK_EQ(fs_set_mode(&FS_ROOT, "/x", 0600), FS_OK);
        fs_mem_fail(FS_MEM_STAT, look, FS_IO);
        bool opened = edit("/x");
        fs_mem_fail(FS_MEM_STAT, 0, FS_OK);
        if (!opened)
            continue;
        key('N');
        CHECK_EQ(fs_remove(&FS_ROOT, "/x"), FS_OK);
        save_again();
        fs_stat_t st;
        if (there("/x")) {
            CHECK_EQ(fs_stat(&FS_ROOT, "/x", &st), FS_OK);
            CHECK_EQ(st.mode, 0600);
        }
        quit();
    }
}

// A .~save put where ours was is someone's: not removed, not moved, the card mounted again or not.
TEST(another_tilde_save_in_ours_place_is_left_alone) {
    for (int again = 0; again < 2; again++)
        for (int gone = 0; gone < 2; gone++) {
            reset();
            put("/x", "old\n", DAY + 2 * HOUR);
            CHECK(edit("/x"));
            key('N');
            fs_mem_fail_from(FS_MEM_RENAME, 1, FS_IO);
            key(CTRL_S);
            CHECK(strstr(message(), "only saved as x.~save:") != NULL);
            fs_mem_fail(FS_MEM_RENAME, 0, FS_OK);
            CHECK_EQ(fs_remove(&FS_ROOT, "/x.~save"), FS_OK);
            put("/x.~save", "Mold\n", DAY + 6 * HOUR);   // our size, another time
            if (gone)
                CHECK_EQ(fs_remove(&FS_ROOT, "/x"), FS_OK);
            card_now += (unsigned)again;
            save_again();
            CHECK(!strncmp(message(), "saved", 5));
            CHECK(!strcmp(text_of("/x.~save"), "Mold\n"));
            CHECK(!strcmp(text_of("/x"), "Nold\n"));
            quit();
            card_now = 1;
        }
}

// Mounted again with another file of that name there: it is someone's, and stays.
TEST(another_tilde_edit_on_the_card_put_in_again_is_left_alone) {
    reset();
    put("/x.~edit", "old\n", DAY + 4 * HOUR);
    CHECK(edit("/x"));
    CHECK_EQ(fs_remove(&FS_ROOT, "/x.~edit"), FS_OK);
    put("/x.~edit", "new\n", DAY + 6 * HOUR);      // the same size
    card_now++;
    save_again();
    CHECK(strstr(message(), "in the way") != NULL);
    CHECK(!strcmp(text_of("/x.~edit"), "new\n"));
    quit();
    card_now = 1;
}

// A x.~edit that was ours and has gone: a file put there later is someone's.
TEST(a_tilde_edit_made_after_ours_went_is_left_alone) {
    reset();
    put("/x.~edit", "old\n", DAY + 4 * HOUR);
    CHECK(edit("/x"));
    CHECK_EQ(fs_remove(&FS_ROOT, "/x.~edit"), FS_OK);
    key(CTRL_S);
    CHECK(!strncmp(message(), "saved", 5));
    put("/x.~edit", "mine\n", DAY);
    key('N');
    key(CTRL_S);
    CHECK(strstr(message(), "in the way") != NULL);
    CHECK(!strcmp(text_of("/x.~edit"), "mine\n"));
    quit();
}

// A card too full for a replacing rename: the old name goes first.
TEST(a_card_with_no_room_for_a_replace_still_saves) {
    reset();
    put("/x", "old\n", DAY + 2 * HOUR);
    CHECK(edit("/x"));
    key('N');
    fs_mem_fail(FS_MEM_RENAME, 2, FS_NOSPC);
    key(CTRL_S);
    CHECK(!strncmp(message(), "saved", 5));
    CHECK(!strcmp(text_of("/x"), "Nold\n"));
    CHECK(!there("/x.~edit"));
    quit();
}

// A CRLF file typed up to the limit saves to a file that opens again.
TEST(a_crlf_file_saved_at_the_limit_opens_again) {
    reset();
    static char t[120001];
    size_t n = 0;
    while (n + 30 <= sizeof(t) - 1) {
        memset(t + n, 'a', 28);
        memcpy(t + n + 28, "\r\n", 2);
        n += 30;
    }
    put("/c", t, DAY + 2 * HOUR);
    CHECK(edit("/c"));
    for (unsigned typed = 0; typed < 40000 && !strstr(message(), "can't grow"); typed++)
        key(typed % 80 == 79 ? '\r' : 'z');
    CHECK(strstr(message(), "can't grow") != NULL);
    key(CTRL_S);
    CHECK(strstr(message(), "saved") != NULL);
    quit();
    CHECK(edit("/c"));
    quit();
}

// A short write is the card full: the save says so in those words, the old file stays and the
// partial .~edit goes.
TEST(a_short_write_says_the_card_is_full) {
    reset();
    put("/x", "old\n", DAY + 2 * HOUR);
    CHECK(edit("/x"));
    key('N');
    card_room(2);
    key(CTRL_S);
    CHECK(!strcmp(message(), "not saved: the card is full"));
    CHECK(!strcmp(text_of("/x"), "old\n"));
    CHECK(!there("/x.~edit"));
    fs_mem_set_capacity(FS_MEM_CAPACITY);
    key(CTRL_S);
    CHECK(strstr(message(), "saved") != NULL);
    CHECK(!strcmp(text_of("/x"), "Nold\n"));
    quit();
}

// The layer is asked as the shell's cred (files_cred(sh)): a protected path that only the
// console may change is saved with FS_ROOT and refused by the layer itself with FS_USER (root's
// 0755 directory and file).
TEST(the_card_is_reached_as_the_shells_cred) {
    reset();
    put("/sys/x", "old\n", DAY + 2 * HOUR);
    own("/sys/x", 0);                       // root's
    cred = &FS_USER;
    CHECK(edit("/sys/x"));
    CHECK(cred_asked_by == &sh);
    key('U');
    key(CTRL_S);
    CHECK(!strcmp(message(), "not saved: permission denied"));
    CHECK(!strcmp(text_of("/sys/x"), "old\n"));
    CHECK(!there("/sys/x.~edit"));
    cred = &FS_ROOT;
    key(CTRL_S);
    CHECK(strstr(message(), "saved") != NULL);
    CHECK(!strcmp(text_of("/sys/x"), "Uold\n"));
    quit();
}

// The root is no file to edit, in the words FatFs's f_stat() gave ("invalid name"), kept.
TEST(the_root_is_an_invalid_name) {
    reset();
    CHECK(!edit("/"));
    CHECK(strstr(said, "edit: /: invalid name") != NULL);
}

// The open editor's text block.
static const char *text_block(void) {
    const editor_t *ed = ((const fshost_t *)job_arg)->stack[0].self;
    return ed->buf;
}

#ifndef SOS_EDIT_PSRAM
// A board without a pool (the Pico 2 W): the text is SRAM, asked for as before (no bulk request,
// so no fallback is counted).
TEST(with_no_pool_the_text_is_sram_as_before) {
    reset();
    put("/notes.txt", "plain\n", DAY + 2 * HOUR);
    size_t fb = heap_bulk_fallbacks();
    CHECK(edit("/notes.txt"));
    CHECK_EQ(heap_pool_of(text_block()), HEAP_POOL_SRAM);
    CHECK_EQ(heap_bulk_fallbacks(), fb);
    quit();
}
#else
// --- over a PSRAM pool, as on the Plus 2 W (test_edit_cmd_psram; psram.md §3.3, #1167) ---------

#define POOL (1u << 20)
static _Alignas(16) uint8_t region[POOL];
static void *fill[64];

static void pool_up(void) {
    psheap_reset_for_test();
    CHECK(psheap_init(region, POOL));
}

static void pool_fill(void) {
    for (int i = 0; i < 64 && psheap_largest_free(); i++)
        fill[i] = heap_alloc_from(HEAP_HEALTH, HEAP_POOL_PSRAM, psheap_largest_free());
}

static void pool_empty(void) {
    for (int i = 0; i < 64; i++) {
        heap_release(HEAP_HEALTH, fill[i]);
        fill[i] = NULL;
    }
}

// A file outside /sys and /var/conf: its text in the pool, saved and wiped as in SRAM.
TEST(a_plain_files_text_is_in_the_pool) {
    reset();
    pool_up();
    put("/notes.txt", "plain\n", DAY + 2 * HOUR);
    size_t fb = heap_bulk_fallbacks();
    CHECK(edit("/notes.txt"));
    CHECK_EQ(heap_pool_of(text_block()), HEAP_POOL_PSRAM);
    CHECK(heap_tag_used_in(HEAP_EDIT, HEAP_POOL_PSRAM) >= 32 * 1024);  // the text and its room
    CHECK_EQ(heap_bulk_fallbacks(), fb);
    key('N');
    key(CTRL_S);
    CHECK(strstr(message(), "saved") != NULL);
    CHECK(!strcmp(text_of("/notes.txt"), "Nplain\n"));
    quit();
    CHECK_EQ(heap_tag_used_in(HEAP_EDIT, HEAP_POOL_PSRAM), 0);
    psheap_reset_for_test();
}

// /var/conf and /sys: SRAM, whatever the spelling typed (it is resolved first: "//var/./conf",
// a cwd inside it). path_is_protected()'s doubt counts as protected too (test_path).
TEST(a_protected_files_text_stays_in_sram) {
    reset();
    pool_up();
    cred = &FS_ROOT;
    put("/var/conf/wifi.conf", "ssid=x\n", DAY + 2 * HOUR);
    put("/sys/motd", "hi\n", DAY + 2 * HOUR);
    const char *spellings[] = {"/var/conf/wifi.conf", "//var/./conf/../conf/wifi.conf",
                               "/sys/motd", "conf/wifi.conf"};
    for (size_t i = 0; i < sizeof(spellings) / sizeof(spellings[0]); i++) {
        strcpy(sh.cwd, i == 3 ? "/var" : "/");
        CHECK(edit(spellings[i]));
        CHECK_EQ(heap_pool_of(text_block()), HEAP_POOL_SRAM);
        CHECK_EQ(heap_tag_used_in(HEAP_EDIT, HEAP_POOL_PSRAM), 0);
        quit();
    }
    psheap_reset_for_test();
}

// A protected file recovered from its leftover (only /var/conf/x.~edit there): the text is read
// from the .~edit but saved to the protected path, and the choice goes by that path: SRAM.
TEST(a_recovered_protected_file_stays_in_sram) {
    reset();
    pool_up();
    cred = &FS_ROOT;
    put("/var/conf/x.~edit", "partial\n", DAY + 4 * HOUR);
    CHECK(edit("/var/conf/x"));
    CHECK(strstr(message(), "recovered") != NULL);
    CHECK_EQ(heap_pool_of(text_block()), HEAP_POOL_SRAM);
    CHECK_EQ(heap_tag_used_in(HEAP_EDIT, HEAP_POOL_PSRAM), 0);
    key(CTRL_S);
    CHECK(!strcmp(text_of("/var/conf/x"), "partial\n"));
    quit();
    psheap_reset_for_test();
}

// The room is sized from the pool: a plain file opens with SRAM short of its reserve, where a
// protected one is refused for memory, as both were before.
TEST(the_room_is_the_pools_for_a_plain_file) {
    reset();
    pool_up();
    cred = &FS_ROOT;
    put("/notes.txt", "plain\n", DAY + 2 * HOUR);
    put("/var/conf/a.conf", "k=v\n", DAY + 2 * HOUR);
    heap_free_now = heap_reserve() + 512;   // under MIN_ROOM above the reserve
    CHECK(edit("/notes.txt"));
    CHECK_EQ(heap_pool_of(text_block()), HEAP_POOL_PSRAM);
    quit();
    CHECK(!edit("/var/conf/a.conf"));
    CHECK(strstr(said, "not enough free memory to edit it") != NULL);
    psheap_reset_for_test();
}

// A full pool: the text falls back to SRAM (counted), within SRAM's room above the reserve, and
// the save and the wipe are as ever.
TEST(a_full_pool_falls_back_to_sram) {
    reset();
    pool_up();
    pool_fill();
    put("/notes.txt", "line\nMark-7731\n", DAY + 2 * HOUR);
    size_t fb = heap_bulk_fallbacks();
    release_mark = "Mark-7731";
    released_marked = 0;
    CHECK(edit("/notes.txt"));
    CHECK_EQ(heap_pool_of(text_block()), HEAP_POOL_SRAM);
    CHECK_EQ(heap_bulk_fallbacks(), fb + 1);
    key('x');
    key(CTRL_S);
    CHECK(strstr(message(), "saved") != NULL);
    quit();
    CHECK_EQ(released_marked, 0);
    release_mark = NULL;
    // And with SRAM short too: refused, in the same words as without a pool.
    heap_free_now = heap_reserve() + 512;
    CHECK(!edit("/notes.txt"));
    CHECK(strstr(said, "not enough free memory to edit it") != NULL);
    pool_empty();
    psheap_reset_for_test();
}
#endif

#ifdef SOS_TEST_COMMANDS
// `mem limit edit` (a test build, psram.md phase 5): raised to 512 KB, a 200 KB file opens, with
// its text in the pool, the file's size and the room only (not the limit); a file over it is
// refused with the limit's figure. The default is back at the end.
TEST(the_mem_limit_raises_the_largest_file) {
    reset();
    pool_up();
    static char text[200 * 1024];
    memset(text, 'a', sizeof(text));
    for (size_t i = 99; i < sizeof(text); i += 100)
        text[i] = '\n';
    fs_mem_set_time(DAY + 2 * HOUR);
    CHECK_EQ(fs_mem_put("/big.txt", text, sizeof(text)), FS_OK);
    fs_mem_set_time(CLOCK);
    CHECK(!edit("/big.txt"));                               // over 128 KB by default
    CHECK(strstr(said, "too big to edit (200 KB, 128 KB at most)") != NULL);
    const char *why = NULL;
    CHECK(memlimit_set("edit", 512 * 1024, NULL, &why));
    CHECK(edit("/big.txt"));
    CHECK_EQ(heap_pool_of(text_block()), HEAP_POOL_PSRAM);
    size_t used = heap_tag_used_in(HEAP_EDIT, HEAP_POOL_PSRAM);
    CHECK(used >= sizeof(text) + 32 * 1024);                // the text and its room...
    CHECK(used < 300 * 1024);                               // ...not the 512 KB limit
    quit();
    CHECK_EQ(fs_mem_set_size("/big.txt", 512 * 1024 + 1), FS_OK);
    CHECK(!edit("/big.txt"));
    CHECK(strstr(said, "too big to edit (512 KB, 512 KB at most)") != NULL);
    memlimit_reset();
    psheap_reset_for_test();
}
#endif

// In a pipe it is refused before anything is sent to the terminal: the pipe would end it there.
TEST(in_a_pipe_it_never_starts) {
    output_piped = true;
    job_fails = 0;
    CHECK(!edit("/piped"));
    CHECK_EQ(job_fails, 1);
    CHECK_EQ(out_len, 0);
    output_piped = false;
}

TEST_MAIN(
    RUN(in_a_pipe_it_never_starts);
    RUN(a_new_file_is_made_by_the_first_save);
    RUN(what_cannot_be_opened_is_refused);
    RUN(a_failed_read_or_no_memory_leaves_the_file_alone);
    RUN(someone_elses_tilde_edit_survives_a_save);
    RUN(a_newer_tilde_edit_is_a_finished_save);
    RUN(a_save_keeps_the_files_mode);
    RUN(roots_save_keeps_the_files_owner);
    RUN(only_a_tilde_edit_is_recovered);
    RUN(a_file_changed_since_open_is_not_overwritten_unasked);
    RUN(our_own_leftover_is_replaced);
    RUN(a_save_keeps_the_old_file_when_its_mode_cant_be_taken);
    RUN(a_size_past_four_gigabytes_is_too_big);
    RUN(a_window_change_goes_to_the_terminal_side);
    RUN(nothing_of_the_text_is_left_in_what_is_given_back);
    RUN(a_short_write_says_the_card_is_full);
    RUN(a_crlf_file_saved_at_the_limit_opens_again);
    RUN(a_save_that_fails_anywhere_keeps_a_whole_copy);
    RUN(two_failed_saves_keep_a_whole_copy);
    RUN(a_save_cut_while_writing_is_not_taken_for_a_finished_one);
    RUN(a_full_card_keeps_the_recovered_text);
    RUN(someone_elses_tilde_save_is_left_alone);
    RUN(the_mode_and_owner_stay_by_every_road);
    RUN(a_file_that_went_comes_back_with_its_mode_and_owner);
    RUN(another_tilde_save_in_ours_place_is_left_alone);
    RUN(a_directory_in_the_files_place_gives_no_mode);
    RUN(another_cards_file_leaves_the_remembered_mode);
    RUN(a_mode_not_seen_at_the_open_is_private);
    RUN(another_tilde_edit_on_the_card_put_in_again_is_left_alone);
    RUN(a_tilde_edit_made_after_ours_went_is_left_alone);
    RUN(a_card_with_no_room_for_a_replace_still_saves);
    RUN(a_tilde_save_name_used_again_keeps_its_text);
    RUN(a_failed_save_on_another_card_can_be_tried_again);
    RUN(a_file_removed_for_room_keeps_its_mode);
    RUN(the_card_is_reached_as_the_shells_cred);
    RUN(the_root_is_an_invalid_name);
#ifndef SOS_EDIT_PSRAM
    RUN(with_no_pool_the_text_is_sram_as_before);
#else
    RUN(a_plain_files_text_is_in_the_pool);
    RUN(a_protected_files_text_stays_in_sram);
    RUN(a_recovered_protected_file_stays_in_sram);
    RUN(the_room_is_the_pools_for_a_plain_file);
    RUN(a_full_pool_falls_back_to_sram);
#ifdef SOS_TEST_COMMANDS
    RUN(the_mem_limit_raises_the_largest_file);
#endif
    // And the cases above, which ran first over a pool that wasn't set up, again over one.
    pool_up();
    RUN(nothing_of_the_text_is_left_in_what_is_given_back);
    RUN(someone_elses_tilde_edit_survives_a_save);
    RUN(a_short_write_says_the_card_is_full);
    RUN(a_crlf_file_saved_at_the_limit_opens_again);
    RUN(a_save_that_fails_anywhere_keeps_a_whole_copy);
    RUN(two_failed_saves_keep_a_whole_copy);
    RUN(a_full_card_keeps_the_recovered_text);
    RUN(someone_elses_tilde_save_is_left_alone);
    RUN(the_mode_and_owner_stay_by_every_road);
    RUN(a_file_that_went_comes_back_with_its_mode_and_owner);
    RUN(another_tilde_save_in_ours_place_is_left_alone);
    RUN(a_directory_in_the_files_place_gives_no_mode);
    RUN(another_cards_file_leaves_the_remembered_mode);
    RUN(a_mode_not_seen_at_the_open_is_private);
    RUN(another_tilde_edit_on_the_card_put_in_again_is_left_alone);
    RUN(a_tilde_edit_made_after_ours_went_is_left_alone);
    RUN(a_card_with_no_room_for_a_replace_still_saves);
    RUN(a_tilde_save_name_used_again_keeps_its_text);
    RUN(a_failed_save_on_another_card_can_be_tried_again);
    RUN(a_file_removed_for_room_keeps_its_mode);
    psheap_reset_for_test();
#endif
)
