// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `edit <file>` (src/edit/edit.c), its card side: opening, saving through <file>.~edit, what a
// leftover .~edit means, a file changed since it was opened, a size past what fits (#539). The
// editor itself (editor.c) is real; edit.c reaches the card through the file layer (src/fs) over
// tests/fs_stub_backend.c, whose FatFs calls (tests/stubs/ff.h) are a card of a few files in
// memory here, with sizes and dates the test sets; the terminal side (fsterm.c) does nothing.

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>

#include "ff.h"

#include "edit/edit.h"
#include "edit/editor.h"
#include "edit/fsterm.h"
#include "files/files.h"
#include "files/fresult.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "fs_stub_backend.h"
#include "core/heap.h"
#include "core/heaptag.h"
#include "test.h"

// --- the card ---------------------------------------------------------------------------------

#define CARD_FILES 8
static struct {
    bool used;
    char path[300];
    char data[4096];
    FSIZE_t size;                           // may say more than data holds (a huge file)
    uint16_t fdate, ftime;
} card[CARD_FILES];
static uint16_t clock_date = 0x5a21, clock_time = 0x6000;   // what a written file gets
static bool rename_fails;
static size_t write_room = SIZE_MAX;        // bytes the card takes before it is full

static int find(const char *path) {
    for (int i = 0; i < CARD_FILES; i++)
        if (card[i].used && !strcmp(card[i].path, path))
            return i;
    return -1;
}

static int put(const char *path, const char *text, uint16_t date, uint16_t time) {
    int i = find(path);
    for (int k = 0; i < 0 && k < CARD_FILES; k++)
        if (!card[k].used)
            i = k;
    if (i < 0)
        return -1;
    card[i].used = true;
    snprintf(card[i].path, sizeof(card[i].path), "%s", path);
    size_t n = strlen(text);
    memcpy(card[i].data, text, n);
    card[i].size = n;
    card[i].fdate = date;
    card[i].ftime = time;
    return i;
}

static const char *text_of(const char *path) {
    static char buf[4097];
    int i = find(path);
    if (i < 0)
        return "(missing)";
    memcpy(buf, card[i].data, (size_t)card[i].size);
    buf[card[i].size] = '\0';
    return buf;
}

FSIZE_t test_f_size(const FIL *fp) {
    return card[fp->slot].size;
}

FRESULT f_open(FIL *fp, const char *path, BYTE mode) {
    int i = find(path);
    if ((mode & FA_CREATE_NEW) && i >= 0)
        return FR_EXIST;
    if (i < 0 && !(mode & (FA_CREATE_NEW | FA_CREATE_ALWAYS | FA_OPEN_ALWAYS)))
        return FR_NO_FILE;
    if (i < 0 || (mode & FA_CREATE_ALWAYS))
        i = put(path, "", clock_date, clock_time);
    if (i < 0)
        return FR_DENIED;
    fp->slot = i;
    fp->pos = 0;
    fp->mode = mode;
    return FR_OK;
}

FRESULT f_close(FIL *fp) {
    (void)fp;
    return FR_OK;
}

FRESULT f_read(FIL *fp, void *buf, UINT btr, UINT *br) {
    FSIZE_t left = card[fp->slot].size - fp->pos;
    UINT n = left < btr ? (UINT)left : btr;
    memcpy(buf, card[fp->slot].data + fp->pos, n);
    fp->pos += n;
    *br = n;
    return FR_OK;
}

FRESULT f_write(FIL *fp, const void *buf, UINT btw, UINT *bw) {
    if (fp->pos + btw > sizeof(card[0].data))
        return FR_DENIED;
    if (btw > write_room)                   // full: FatFs writes what fits and says FR_OK
        btw = (UINT)write_room;
    write_room -= btw;
    memcpy(card[fp->slot].data + fp->pos, buf, btw);
    fp->pos += btw;
    if (fp->pos > card[fp->slot].size)
        card[fp->slot].size = fp->pos;
    card[fp->slot].fdate = clock_date;
    card[fp->slot].ftime = clock_time;
    *bw = btw;
    return FR_OK;
}

FRESULT f_lseek(FIL *fp, FSIZE_t ofs) {
    fp->pos = ofs;
    return FR_OK;
}

FRESULT f_sync(FIL *fp) {
    (void)fp;
    return FR_OK;
}

// The layer's backend links the directory calls; edit.c makes none.
FRESULT f_opendir(DIR *dp, const char *path) { (void)dp; (void)path; return FR_NO_PATH; }
FRESULT f_readdir(DIR *dp, FILINFO *fno) { (void)dp; fno->fname[0] = '\0'; return FR_OK; }
FRESULT f_closedir(DIR *dp) { (void)dp; return FR_OK; }
FRESULT f_mkdir(const char *path) { (void)path; return FR_DENIED; }

FRESULT f_stat(const char *path, FILINFO *fno) {
    int i = find(path);
    if (i < 0)
        return FR_NO_FILE;
    memset(fno, 0, sizeof(*fno));
    fno->fsize = card[i].size;
    fno->fdate = card[i].fdate;
    fno->ftime = card[i].ftime;
    return FR_OK;
}

FRESULT f_unlink(const char *path) {
    int i = find(path);
    if (i < 0)
        return FR_NO_FILE;
    card[i].used = false;
    return FR_OK;
}

FRESULT f_rename(const char *path_old, const char *path_new) {
    int i = find(path_old);
    if (i < 0)
        return FR_NO_FILE;
    if (find(path_new) >= 0)
        return FR_EXIST;
    if (rename_fails)
        return FR_DENIED;
    snprintf(card[i].path, sizeof(card[i].path), "%s", path_new);
    return FR_OK;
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
void fsterm_leave(shell_t *sh, const screen_t *scr, bool cancel) { (void)sh; (void)scr; (void)cancel; }

bool sdcard_mount(shell_t *sh) { (void)sh; return true; }
files_card_t files_card(void) { return 1; }
files_hold_t files_hold(void) { return 1; }
void files_release(files_hold_t hold) { (void)hold; }
bool files_write_allowed(const shell_t *sh, const char *path) { (void)sh; (void)path; return true; }
uint32_t sdcard_generation(void) { return 1; }  // the card never changes here
// Who the shell is to the layer: what the test sets, and which shell asked.
static const fs_cred_t *cred = &FS_USER;
static const shell_t *cred_asked_by;
const fs_cred_t *files_cred(const shell_t *s) {
    cred_asked_by = s;
    return cred;
}
const char *files_error(FRESULT fr) {
    if (fr == FILES_FULL)
        return "the card is full";
    if (fr == FR_INVALID_NAME)
        return "invalid name";
    return fr == FR_DENIED ? "denied" : "error";
}
const char *files_error_at(FRESULT fr, files_op_t op, const char *path) {
    (void)op;
    (void)path;
    return files_error(fr);
}
size_t heap_free(void) { return 512 * 1024; }

// --- helpers ----------------------------------------------------------------------------------

static shell_t sh;

static void reset(void) {
    memset(card, 0, sizeof(card));
    memset(&sh, 0, sizeof(sh));
    strcpy(sh.cwd, "/");
    out_len = 0;
    out[0] = '\0';
    job = NULL;
    rename_fails = false;
    write_room = SIZE_MAX;
    cred = &FS_USER;
    cred_asked_by = NULL;
    fs_init(&fs_stub_backend);
    clock_date = 0x5a21;
    clock_time = 0x6000;
}

// edit <path>; true if the editor started.
static bool edit(const char *path) {
    char a0[] = "edit", a1[300];
    snprintf(a1, sizeof(a1), "%s", path);
    char *argv[] = {a0, a1};
    out_len = 0;
    out[0] = '\0';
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
    put("/x", "old\n", 0x5a00, 0x1000);
    put("/x.~edit", "mine, not a leftover\n", 0x5900, 0x1000);    // older than x
    CHECK(edit("/x"));
    CHECK(strstr(message(), "saving needs it moved") != NULL);
    key('N');
    key(CTRL_S);
    CHECK(strstr(message(), "is in the way") != NULL);
    CHECK(!strcmp(text_of("/x.~edit"), "mine, not a leftover\n"));
    CHECK(!strcmp(text_of("/x"), "old\n"));
    int moved = find("/x.~edit");            // moved away: the save goes through
    if (moved >= 0)
        card[moved].used = false;
    key(CTRL_S);
    CHECK(strstr(message(), "saved") != NULL);
    CHECK(!strcmp(text_of("/x"), "Nold\n"));
    CHECK(find("/x.~edit") < 0);
    quit();
}

// A newer x.~edit beside x is a finished save cut before its rename: it is what opens, and
// Ctrl-S installs it (F183).
TEST(a_newer_tilde_edit_is_a_finished_save) {
    reset();
    put("/x", "old\n", 0x5a00, 0x1000);
    put("/x.~edit", "newer\n", 0x5a00, 0x2000);
    CHECK(edit("/x"));
    CHECK(strstr(message(), "finished save") != NULL);
    key(CTRL_S);
    CHECK(strstr(message(), "saved") != NULL);
    CHECK(!strcmp(text_of("/x"), "newer\n"));
    CHECK(find("/x.~edit") < 0);
    quit();
}

// x gone and only x.~edit there: the interrupted save is recovered, and saving replaces it.
TEST(only_a_tilde_edit_is_recovered) {
    reset();
    put("/x.~edit", "partial\n", 0x5a00, 0x2000);
    CHECK(edit("/x"));
    CHECK(strstr(message(), "recovered") != NULL);
    key(CTRL_S);
    CHECK(!strcmp(text_of("/x"), "partial\n"));
    CHECK(find("/x.~edit") < 0);
    quit();
}

// Changed on the card since it was opened (another size or time): the save asks first, and a
// second Ctrl-S saves over it (F188).
TEST(a_file_changed_since_open_is_not_overwritten_unasked) {
    reset();
    put("/x", "one\n", 0x5a00, 0x1000);
    CHECK(edit("/x"));
    key('A');
    put("/x", "one\nappended over SFTP\n", 0x5a00, 0x3000);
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
    quit();
}

// A failed rename leaves the text under x.~edit, which is then ours: the next Ctrl-S replaces it.
TEST(our_own_leftover_is_replaced) {
    reset();
    put("/x", "old\n", 0x5a00, 0x1000);
    CHECK(edit("/x"));
    key('Z');
    rename_fails = true;
    key(CTRL_S);
    CHECK(strstr(message(), "only saved as") != NULL);
    rename_fails = false;
    key(CTRL_S);
    CHECK(strstr(message(), "saved") != NULL);
    CHECK(!strcmp(text_of("/x"), "Zold\n"));
    quit();
}

// exFAT sizes are 64-bit: 4 GB + 5 bytes is too big, not 5 bytes (F189).
TEST(a_size_past_four_gigabytes_is_too_big) {
    reset();
    int i = put("/big", "12345", 0x5a00, 0x1000);
    card[i].size = (FSIZE_t)4 * 1024 * 1024 * 1024 + 5;
    CHECK(!edit("/big"));
    CHECK(strstr(out, "too big to edit") != NULL);
    CHECK(strstr(out, "changed while opening") == NULL);
}

static const char *message(void) {
    // The editor's status message lives in its editor_t, first in edit_t (edit.c).
    const editor_t *ed = job_arg;
    return ed->msg;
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
        size_t n = malloc_usable_size(p), m = strlen(release_mark);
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
    put("/s", "line one\nTextMark-5521 here\nline three\n", 0x5a00, 0x1000);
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
    put("/x", "old\n", 0x5a00, 0x1000);
    CHECK(edit("/x"));
    nresized = 0;
    key(KEY_RESIZED);
    CHECK_EQ(nresized, 1);
    key('N');
    key(CTRL_S);
    CHECK(!strcmp(text_of("/x"), "Nold\n"));
    quit();
}

// A short write is the card full: the save says so in those words, the old file stays and the
// partial .~edit goes.
TEST(a_short_write_says_the_card_is_full) {
    reset();
    put("/x", "old\n", 0x5a00, 0x1000);
    CHECK(edit("/x"));
    key('N');
    write_room = 2;
    key(CTRL_S);
    CHECK(!strcmp(message(), "not saved: the card is full"));
    CHECK(!strcmp(text_of("/x"), "old\n"));
    CHECK(find("/x.~edit") < 0);
    write_room = SIZE_MAX;
    key(CTRL_S);
    CHECK(strstr(message(), "saved") != NULL);
    CHECK(!strcmp(text_of("/x"), "Nold\n"));
    quit();
}

// The layer is asked as the shell's cred (files_cred(sh)): a protected path that only the
// console may change is saved with FS_CONSOLE and refused by the layer itself with FS_USER, even
// where files_write_allowed() (stubbed here to allow everything) would let it through.
TEST(the_card_is_reached_as_the_shells_cred) {
    reset();
    put("/sys/x", "old\n", 0x5a00, 0x1000);
    cred = &FS_USER;
    CHECK(edit("/sys/x"));
    CHECK(cred_asked_by == &sh);
    key('U');
    key(CTRL_S);
    CHECK(!strcmp(message(), "not saved: denied"));
    CHECK(!strcmp(text_of("/sys/x"), "old\n"));
    CHECK(find("/sys/x.~edit") < 0);
    cred = &FS_CONSOLE;
    key(CTRL_S);
    CHECK(strstr(message(), "saved") != NULL);
    CHECK(!strcmp(text_of("/sys/x"), "Uold\n"));
    quit();
}

// The root is no file to edit, in f_stat()'s words (FR_INVALID_NAME), as before the layer.
TEST(the_root_is_an_invalid_name) {
    reset();
    CHECK(!edit("/"));
    CHECK(strstr(out, "edit: /: invalid name") != NULL);
}

TEST_MAIN(
    RUN(someone_elses_tilde_edit_survives_a_save);
    RUN(a_newer_tilde_edit_is_a_finished_save);
    RUN(only_a_tilde_edit_is_recovered);
    RUN(a_file_changed_since_open_is_not_overwritten_unasked);
    RUN(our_own_leftover_is_replaced);
    RUN(a_size_past_four_gigabytes_is_too_big);
    RUN(a_window_change_goes_to_the_terminal_side);
    RUN(nothing_of_the_text_is_left_in_what_is_given_back);
    RUN(a_short_write_says_the_card_is_full);
    RUN(the_card_is_reached_as_the_shells_cred);
    RUN(the_root_is_an_invalid_name);
)
