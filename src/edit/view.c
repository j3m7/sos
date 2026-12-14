// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `more <file>` and edit_view(): the pager (pager.c) on a shell, over a file on the card (read
// through a window, so the file can be larger than RAM) or over a text in RAM (a copy, for the
// manual pages). A raw-mode shell job, like the editor; the terminal side is fsterm.c.
//
// `<command> | more` with a command that still runs (edit_view_growing()): the text is the
// shell's capture, and each pass steps the command once through shell_pipe_feed() before
// drawing, so its output grows the text while the pager shows it.

#include "edit/edit.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "core/heaptag.h"
#include "edit/fsterm.h"
#include "edit/pager.h"
#include "shell/keys.h"
#if SOS_HAVE_FILES                  // `more <file>`: with no card, only the texts in RAM
#include "files/files.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "fs/fs_fresult.h"
#endif

#define PATH_LEN 256
#define VIEW_IDLE_US 1000000u           // the longest wait between idle steps (view_step())

typedef struct {
    pager_t pg;
    fsterm_t term;
#if SOS_HAVE_FILES
    fs_file_t file;
    bool file_open;                 // reading the card: files_hold() until it's closed
    files_hold_t hold;              // the files hold (files.h), given back at the end
#endif
    char *text;                     // or a copy of a text in RAM (ours to free)
    bool quit;
    bool live;                      // the command under the pager still runs: the text is the
                                    // shell's capture until shell_pipe_feed() hands it over
    bool stop;                      // Ctrl-C: end that command, keep the text
} view_t;

#if SOS_HAVE_FILES
static size_t read_file(void *ctx, size_t off, char *buf, size_t n) {
    view_t *v = ctx;
    size_t got = 0;
    if (fs_seek(&v->file, off) != FS_OK || fs_read(&v->file, buf, n, &got) != FS_OK)
        return 0;
    return got;
}

// Whether `path` is a directory as `who` sees it, or why it can't be looked at, as the FRESULT
// FatFs gave (fs/fs_fresult.h), so the words stay files_error()'s. The root is FR_INVALID_NAME,
// as f_stat() answered it ("more: /: invalid name"). Not inlined: the fs_stat_t (288 bytes) is
// in this frame only, not in edit_view_file()'s under the pager's start.
static __attribute__((noinline)) FRESULT dir_at(const fs_cred_t *who, const char *path,
                                                bool *dir) {
    if (!strcmp(path, "/"))
        return FR_INVALID_NAME;
    fs_stat_t st;
    fs_err_t err = fs_stat(who, path, &st);
    *dir = err == FS_OK && st.kind == FS_KIND_DIR;
    return fs_to_fresult(err);
}
#endif

static void view_key(shell_t *sh, int key, void *arg) {
    view_t *v = arg;
    int rows, cols;
    if (v->quit)
        return;
    if (fsterm_attached(sh, &v->term, &v->pg.scr, key))
        return;
    if (fsterm_resized(&v->term, key))
        return;
    if (fsterm_size_key(sh, &v->term, key, &rows, &cols)) {
        if (rows)
            pager_resize(&v->pg, rows, cols);
        return;
    }
    // Ctrl-C stops the command, not the pager; during a scan (a search, the line count) it stops
    // the scan (pager_key()).
    if (v->live && key == 0x03 && !v->pg.finding && !pager_busy(&v->pg)) {
        v->stop = true;
        return;
    }
    switch (pager_key(&v->pg, keys_unshift(key))) {   // Shift+Up is Up here (#748)
    case PAGER_QUIT:
        v->quit = true;
        break;
    case PAGER_RESIZE:
        fsterm_ask_size(&v->term);
        break;
    case PAGER_NONE:
        break;
    }
}

// The free part of leaving.
static void view_free(view_t *v) {
#if SOS_HAVE_FILES
    if (v->file_open) {
        fs_close(&v->file);
        files_release(v->hold);
    }
#endif
    pager_free(&v->pg);
    heap_release(HEAP_EDIT, v->text);
    heap_release(HEAP_EDIT, v);
}

// The command under the pager, once a pass: a step (or its end), then the pager follows the text,
// which may have moved (the shell's block is reallocated as it grows). False when the pager must
// leave at once (the command asked a question: the shell shows the text and asks it).
static bool view_feed(shell_t *sh, view_t *v) {
    char *text;
    size_t len;
    bool stop = v->stop;
    shell_fed_t r = shell_pipe_feed(sh, stop ? SHELL_FEED_STOP : SHELL_FEED_STEP, &text, &len);
    if (r == SHELL_FED_GONE) {
        v->live = false;
        return false;
    }
    v->pg.src.ctx = text;           // first: pager_grow() reads the text's last byte
    if (len > v->pg.src.size)
        pager_grow(&v->pg, len);
    if (r == SHELL_FED_DONE) {
        v->live = false;
        v->text = text;             // ours from here on
        pager_set_growing(&v->pg, false);
        if (stop)
            pager_message(&v->pg, "stopped");
    }
    return true;
}

static bool view_step(shell_t *sh, void *arg, bool cancel) {
    view_t *v = arg;
    if (v->live && (cancel || v->quit)) {   // the command goes first, silently, with its text
        char *text;
        size_t len;
        shell_pipe_feed(sh, cancel ? SHELL_FEED_CANCEL : SHELL_FEED_QUIT, &text, &len);
        v->live = false;
    }
    if (!cancel && !v->quit && v->live && !view_feed(sh, v))
        v->quit = true;
    if (cancel || v->quit) {
        fsterm_leave(sh, &v->pg.scr, cancel);
        view_free(v);
        return false;
    }
    if (pager_busy(&v->pg))                 // a scan of the text: a step of it a pass (#540)
        pager_step(&v->pg, shell_now_us());
    int waiting = v->pg.log_waiting;
    bool draw = fsterm_step(sh, &v->term, &waiting);
    pager_set_log_waiting(&v->pg, waiting);
    if (draw)
        fsterm_send(sh, &v->term, &v->pg.scr);
    // Idle, the frame out: nothing to do before a key or the terminal's own time
    // (wake-on-event.md §3.4); VIEW_IDLE_US at most, as any wait without a time of its own.
    // Not over a command that still runs (fed each step), nor during a scan.
    if (draw && !v->live && !pager_busy(&v->pg) && screen_drawn(&v->pg.scr)) {
        uint64_t at = shell_now_us() + VIEW_IDLE_US;
        uint64_t term = fsterm_due(sh, &v->term);
        shell_job_wait_until(sh, term < at ? term : at);
    }
    return true;
}

// Start the job on a source that is ready. Frees `v` (and its text, not the shell's) and says so
// if the pager can't start.
static bool run(shell_t *sh, view_t *v, const char *name, pager_source_t src) {
    if (!pager_init(&v->pg, name, src, 0)) {    // its window leaves HEAP_RESERVE free (#541)
        shell_eprintf(sh, "%s: not enough free memory for the pager (closing an SSH session "
                          "may help)\n", name);

        shell_job_failed(sh);
        view_free(v);
        return false;
    }
    fsterm_enter(sh, &v->term);
    shell_run_raw(sh, view_step, view_key, v);
    return true;
}

#if SOS_HAVE_FILES
void edit_view_file(shell_t *sh, const char *path, const char *name) {
    // `name` heads the error messages and the status row (the path itself for `more`).
    // DMA target: embeds an fs_file_t, whose store holds FatFs's FIL (psram.md §3.2)
    view_t *v = heap_zalloc_in(HEAP_EDIT, HEAP_INTERNAL, sizeof(*v));
    if (!v) {
        shell_eprintf(sh, "%s: out of memory\n", name);

        shell_job_failed(sh);
        return;
    }
    if (!sdcard_mount(sh)) {
        heap_release(HEAP_EDIT, v);
        return;
    }
    // The shell's cred: `more`, `man` and `mail read` read as the shell that asked.
    const fs_cred_t *who = files_cred(sh);
    bool dir;
    FRESULT fr = dir_at(who, path, &dir);
    if (fr == FR_OK && dir) {
        shell_eprintf(sh, "%s: %s: is a directory\n", name, path);

        shell_job_failed(sh);
        heap_release(HEAP_EDIT, v);
        return;
    }
    if (fr == FR_OK)
        fr = fs_to_fresult(fs_open(&v->file, who, path, FS_O_READ));
    if (fr != FR_OK) {
        shell_eprintf(sh, "%s: %s: %s\n", name, path, files_error(fr));

        shell_job_failed(sh);
        heap_release(HEAP_EDIT, v);
        return;
    }
    if (fs_size(&v->file) > (uint64_t)SIZE_MAX) {   // exFAT: 64-bit sizes, a 32-bit size_t (#539)
        fs_close(&v->file);
        shell_eprintf(sh, "%s: %s: too big for the pager\n", name, path);
        shell_job_failed(sh);
        heap_release(HEAP_EDIT, v);
        return;
    }
    v->file_open = true;
    v->hold = files_hold();
    pager_source_t src = { .read = read_file, .ctx = v, .size = (size_t)fs_size(&v->file) };
    run(sh, v, !strcmp(name, "more") ? path : name, src);
}

void view_command(shell_t *sh, int argc, char **argv) {
    if (argc != 2 || !*argv[1]) {           // the file is one word (quoted, it may hold spaces)
        shell_eprintf(sh, "usage: more <file>\n");

        shell_job_failed(sh);
        return;
    }
    const char *file = argv[1];
    char path[PATH_LEN];
    if (!path_resolve(sh->cwd, file, path, sizeof(path))) {
        shell_eprintf(sh, "path too long\n");

        shell_job_failed(sh);
        return;
    }
    if (shell_output_piped(sh)) {           // `more <file> | tail 5`: the text, not the pager
        files_cat(sh, "more", file);
        return;
    }
    edit_view_file(sh, path, "more");
}
#endif

void edit_view_take(shell_t *sh, const char *name, char *text, size_t len) {
    // DMA target: embeds an fs_file_t, whose store holds FatFs's FIL (psram.md §3.2)
    view_t *v = heap_zalloc_in(HEAP_EDIT, HEAP_INTERNAL, sizeof(*v));
    if (!v) {
        shell_eprintf(sh, "%s: out of memory\n", name);

        shell_job_failed(sh);
        heap_release(HEAP_EDIT, text);
        return;
    }
    v->text = text;
    pager_source_t src = { .read = pager_read_mem, .ctx = text, .size = len };
    run(sh, v, name, src);
}

bool edit_view_growing(shell_t *sh, const char *name, char *text, size_t len) {
    // DMA target: embeds an fs_file_t, whose store holds FatFs's FIL (psram.md §3.2)
    view_t *v = heap_zalloc_in(HEAP_EDIT, HEAP_INTERNAL, sizeof(*v));
    if (!v) {
        shell_eprintf(sh, "%s: out of memory\n", name);

        shell_job_failed(sh);
        return false;
    }
    v->live = true;
    // Growing: the window is allocated whole now, as the size says nothing about the end.
    pager_source_t src = { .read = pager_read_mem, .ctx = text, .size = len,
                           .growing = true };
    return run(sh, v, name, src);
}

void edit_view(shell_t *sh, const char *name, const char *text, size_t len) {
    char *copy = heap_alloc(HEAP_EDIT, len ? len : 1);
    if (!copy) {
        shell_eprintf(sh, "%s: out of memory\n", name);

        shell_job_failed(sh);
        return;
    }
    memcpy(copy, text, len);
    edit_view_take(sh, name, copy, len);
}
