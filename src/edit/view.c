// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `more <file>` and edit_view(): the pager (pager.c) on a shell, over a file on the card (read
// through a window, so the file can be larger than RAM) or over a text in RAM (a copy, for the
// manual pages). A view of the full-screen host (fshost.c), like the editor. A program with a
// host of its own opens it on a file over its current view (edit_view_file_show(), fspager.h).
//
// `<command> | more` with a command that still runs (edit_view_growing()): the text is the
// shell's capture, and each pass the view's step steps the command once through
// shell_pipe_feed() before the host draws, so its output grows the text while the pager shows it.

#include "edit/edit.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "core/heaptag.h"
#include "edit/fshost.h"
#include "edit/fspager.h"
#include "edit/pager.h"
#include "shell/keys.h"
#if SOS_HAVE_FILES                  // `more <file>`: with no card, only the texts in RAM
#include "files/files.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#endif

#define PATH_LEN 256

typedef struct {
    pager_t pg;
#if SOS_HAVE_FILES
    fs_file_t file;
    bool file_open;                 // reading the card: files_hold() until it's closed
    files_hold_t hold;              // the files hold (files.h), given back at the end
    bool internal;                  // a protected file: its window stays in SRAM (file_open())
#endif
    char *text;                     // or a copy of a text in RAM (ours to free)
    bool live;                      // the command under the pager still runs: the text is the
                                    // shell's capture until shell_pipe_feed() hands it over
    bool stop;                      // Ctrl-C: end that command, keep the text
    const fspager_client_t *client; // the program that opened it over its own view (or NULL)
    void *arg;                      // ... and its state
    bool cancelled;                 // the session went away under it
} view_t;

#if SOS_HAVE_FILES
static size_t read_file(void *ctx, size_t off, char *buf, size_t n) {
    view_t *v = ctx;
    size_t got = 0;
    if (fs_seek(&v->file, off) != FS_OK || fs_read(&v->file, buf, n, &got) != FS_OK)
        return 0;
    return got;
}

// Whether `path` is a directory as `who` sees it, or why it can't be looked at. The root is
// FS_INVAL, as FatFs's f_stat() answered it ("more: /: invalid name"). Not inlined: the
// fs_stat_t (296 bytes) is in this frame only, not in edit_view_file()'s under the pager's start.
static __attribute__((noinline)) fs_err_t dir_at(const fs_cred_t *who, const char *path,
                                                 bool *dir) {
    if (!strcmp(path, "/"))
        return FS_INVAL;
    fs_stat_t st;
    fs_err_t err = fs_stat(who, path, &st);
    *dir = err == FS_OK && st.kind == FS_KIND_DIR;
    return err;
}
#endif

static void view_key(fshost_t *h, void *self, int key) {
    view_t *v = self;
    // Ctrl-C stops the command, not the pager; during a scan (a search, the line count) it stops
    // the scan (pager_key()).
    if (v->live && key == 0x03 && !v->pg.finding && !pager_busy(&v->pg)) {
        v->stop = true;
        return;
    }
    key = keys_unshift(key);                // Shift+Up is Up here (#748)
    // The program's keys come first, so it can take one the pager has a use for (d, u, g, F).
    // Not while the pager has the keyboard for its own: a search being typed, or a scan that
    // only Ctrl-C and q mean anything to. A client that closed the view has taken the key.
    if (v->client && v->client->key && !v->pg.finding && !pager_busy(&v->pg) &&
        (v->client->key(h, v->arg, key) || h->closing))
        return;
    switch (pager_key(&v->pg, key)) {
    case PAGER_QUIT:
        fshost_close(h, 0);
        break;
    case PAGER_RESIZE:
        fshost_ask_size(h);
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

// Once a pass while on top: the command under the pager, a scan of the text (a step of it a
// pass, #540). Work now while either goes on; otherwise nothing before a key.
static uint64_t view_step(fshost_t *h, void *self) {
    view_t *v = self;
    if (v->live && !view_feed(fshost_shell(h), v)) {
        fshost_close(h, 0);
        return FSHOST_NOW;
    }
    if (pager_busy(&v->pg))
        pager_step(&v->pg, shell_now_us());
    return v->live || pager_busy(&v->pg) ? FSHOST_NOW : FSHOST_NONE;
}

// Closing: the command goes first, silently, with its text, while the pager is still on screen.
static void view_stop(fshost_t *h, void *self, bool cancel) {
    view_t *v = self;
    v->cancelled = cancel;
    if (v->live) {
        char *text;
        size_t len;
        shell_pipe_feed(fshost_shell(h), cancel ? SHELL_FEED_CANCEL : SHELL_FEED_QUIT, &text,
                        &len);
        v->live = false;
    }
}

static void view_resize(void *self, int rows, int cols) {
    pager_resize(&((view_t *)self)->pg, rows, cols);
}

static void view_log_waiting(void *self, int n) {
    pager_set_log_waiting(&((view_t *)self)->pg, n);
}

// The view and its memory first, then the program that opened it (it may free what `arg`
// holds, and the view under this one hears of the result after).
static void view_release(void *self) {
    view_t *v = self;
    const fspager_client_t *client = v->client;
    void *arg = v->arg;
    bool cancelled = v->cancelled;
    view_free(v);
    if (client && client->closed)
        client->closed(arg, cancelled);
}

static const fsview_ops_t view_ops = {
    .key = view_key,
    .step = view_step,
    .resize = view_resize,
    .log_waiting = view_log_waiting,
    .stop = view_stop,
    .free = view_release,
};

// Start the job on a source that is ready. Frees `v` (and its text, not the shell's) and says so
// if the pager can't start.
static bool run(shell_t *sh, view_t *v, const char *name, pager_source_t src) {
    // The host first, so the window is sized with its memory gone.
    fshost_t *h = fshost_new();
    if (!h) {
        shell_eprintf(sh, "%s: out of memory\n", name);
        shell_job_failed(sh);
        view_free(v);
        return false;
    }
    if (!pager_init(&v->pg, name, src, 0)) {    // its window leaves HEAP_RESERVE free (#541)
        shell_eprintf(sh, "%s: not enough free memory for the pager (closing an SSH session "
                          "may help)\n", name);

        shell_job_failed(sh);
        view_free(v);
        fshost_discard(h);
        return false;
    }
    fshost_run(h, sh, &view_ops, v, &v->pg.scr, &v->pg.prompt);
    return true;
}

#if SOS_HAVE_FILES
typedef enum { OPENED, IS_DIR, NOT_OPENED, TOO_BIG } opened_t;

// `v` over `path`, read as `who`. On a failure `v` holds no file, and open_why() says why.
static opened_t file_open(view_t *v, const fs_cred_t *who, const char *path, fs_err_t *err) {
    bool dir;
    *err = dir_at(who, path, &dir);
    if (*err == FS_OK && dir)
        return IS_DIR;
    if (*err == FS_OK)
        *err = fs_open(&v->file, who, path, FS_O_READ);
    if (*err != FS_OK)
        return NOT_OPENED;
    if (fs_size(&v->file) > (uint64_t)SIZE_MAX) {   // 64-bit sizes, a 32-bit size_t (#539)
        fs_close(&v->file);
        return TOO_BIG;
    }
    v->file_open = true;
    v->hold = files_hold();
    // A protected file's window stays in SRAM (psram.md §3.3), as the editor's text does. By the
    // path, not the name shown (`mail read` names a message). path_is_protected() resolves from
    // "/", so a path that isn't absolute counts as protected: SRAM, never less.
    v->internal = path[0] != '/' || path_is_protected(path);
    return OPENED;
}

static const char *open_why(opened_t r, fs_err_t err) {
    return r == IS_DIR ? "is a directory" : r == TOO_BIG ? "too big for the pager"
                                                         : fs_strerror(err);
}

// The pager's source: the file `v` has open.
static pager_source_t file_source(view_t *v) {
    return (pager_source_t){ .read = read_file, .ctx = v, .size = (size_t)fs_size(&v->file),
                             .internal = v->internal };
}

void edit_view_file_need(size_t *state, size_t *window) {
    *state = sizeof(view_t) + fshost_size();
    *window = heap_bulk_sram(PAGER_WINDOW);
}

void edit_view_file(shell_t *sh, const char *path, const char *name) {
    // `name` heads the error messages and the status row (the path itself for `more`).
    // SRAM: small (1.9 KB) and read on every key and redraw (the pager's screen state; psram.md
    // §3.4, §5). The window it pages from is the pool's (pager.c), but for a protected file's.
    view_t *v = heap_zalloc_in(HEAP_EDIT, HEAP_FAST, sizeof(*v));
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
    fs_err_t err;
    opened_t r = file_open(v, files_cred(sh), path, &err);
    if (r != OPENED) {
        shell_eprintf(sh, "%s: %s: %s\n", name, path, open_why(r, err));

        shell_job_failed(sh);
        heap_release(HEAP_EDIT, v);
        return;
    }
    run(sh, v, !strcmp(name, "more") ? path : name, file_source(v));
}

bool edit_view_file_show(fshost_t *h, shell_t *sh, const char *path, const char *name,
                         const fspager_client_t *client, void *arg) {
    // A message on the view under, not the shell's error output: the screen is the host's.
    char msg[PROMPT_MSG_MAX];
    view_t *v = heap_zalloc_in(HEAP_EDIT, HEAP_FAST, sizeof(*v));      // SRAM, as above
    if (!v) {
        snprintf(msg, sizeof(msg), "%s: out of memory", name);
        fshost_message(h, msg);
        return false;
    }
    // The card is the program's to have mounted: a pager mounting it would say why it can't on
    // the shell, under the full screen.
    if (!sdcard_mounted()) {
        heap_release(HEAP_EDIT, v);
        fshost_message(h, "the card isn't mounted (sd mount)");
        return false;
    }
    fs_err_t err;
    opened_t r = file_open(v, files_cred(sh), path, &err);
    if (r != OPENED) {
        snprintf(msg, sizeof(msg), "%s: %s: %s", name, path, open_why(r, err));
        fshost_message(h, msg);
        heap_release(HEAP_EDIT, v);
        return false;
    }
    v->client = client;
    v->arg = arg;
    if (!pager_init(&v->pg, name, file_source(v), 0)) {     // its window leaves HEAP_RESERVE free
        snprintf(msg, sizeof(msg), "%s: not enough free memory for the pager (closing an SSH "
                 "session may help)", name);
        fshost_message(h, msg);
        view_free(v);
        return false;
    }
    if (!fshost_open(h, &view_ops, v, &v->pg.scr, &v->pg.prompt)) {  // (a full stack: said)
        view_free(v);
        return false;
    }
    return true;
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
    // SRAM: small (1.9 KB) and read on every key and redraw (the pager's screen state; psram.md
    // §3.4, §5). The window it pages from is the pool's (pager.c).
    view_t *v = heap_zalloc_in(HEAP_EDIT, HEAP_FAST, sizeof(*v));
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
    // SRAM: small (1.9 KB) and read on every key and redraw (the pager's screen state; psram.md
    // §3.4, §5). The window it pages from is the pool's (pager.c).
    view_t *v = heap_zalloc_in(HEAP_EDIT, HEAP_FAST, sizeof(*v));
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
    // Only copied from (into the pager's window): the pool on a board with one, whatever the
    // text, with no reserve kept on a fallback, as before (psram.md §5). A caller with protected
    // text (a /sys or /var/conf file's, a secret) must not page it through here.
    char *copy = heap_alloc_bulk_unreserved(HEAP_EDIT, len ? len : 1);
    if (!copy) {
        shell_eprintf(sh, "%s: out of memory\n", name);

        shell_job_failed(sh);
        return;
    }
    memcpy(copy, text, len);
    edit_view_take(sh, name, copy, len);
}
