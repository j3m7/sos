// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The card's side of `make` (make.h), through the file layer, and its command.

#include "make/make_fs.h"

#include "core/heaptag.h"
#include "core/log.h"
#include "files/files.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "make/make.h"
#include "native/native.h"
#include "time/timesync.h"

#include <stdio.h>
#include <string.h>

static bool card_mount(shell_t *sh) {
    return sdcard_mount(sh);
}

static const void *card_who(const shell_t *sh) {
    return files_cred(sh);
}

static const char *card_look(const void *who, const char *path, make_stat_t *st) {
    fs_stat_t fst;
    *st = (make_stat_t){0};
    fs_err_t err = fs_stat(who, path, &fst);
    if (err == FS_NOENT || err == FS_NOPATH)
        return NULL;
    if (err != FS_OK)
        return fs_strerror(err);
    *st = (make_stat_t){.exists = true, .is_file = fst.kind == FS_KIND_FILE, .ino = fst.id.ino,
                        .gen = fst.id.gen, .size = fst.size, .mtime = fst.mtime};
    return NULL;
}

// Root's make doesn't read what others can change: its lines would run with root's rights. NULL, or that.
static __attribute__((noinline)) const char *others_can_change(const fs_cred_t *who, const char *path) {
    static char said[2 * SHELL_PATH_MAX + 240];
    char at[SHELL_PATH_MAX];
    const char *why = who->uid ? NULL : files_untrusted_why(who, 0, path, at, sizeof(at));
    if (!why)
        return NULL;
    int n = snprintf(said, sizeof(said), "%s: root's make doesn't read it. Build as a user, then "
                     "'sudo pkg install' what 'pkg build' makes", why);
    if (!strcmp(at, path))
        snprintf(said + n, sizeof(said) - (size_t)n, "; or 'chown root %s' and 'chmod go-w %s'", at, at);
    return said;
}

static const char *card_load(const void *who, const char *path, size_t max, char **text, size_t *len) {
    fs_file_t *f = heap_alloc_in(HEAP_FILES, HEAP_FAST, sizeof(*f));
    if (!f)
        return "out of memory";
    fs_err_t err = fs_open(f, who, path, FS_O_READ);
    if (err != FS_OK) {
        heap_release(HEAP_FILES, f);
        return fs_strerror(err);
    }
    // The file that is open: nothing else of core 0 runs until it is read.
    const char *why = others_can_change(who, path);
    uint64_t size = fs_size(f);
    char *p = NULL;
    *len = 0;
    if (why)
        ;
    else if (size > max)
        why = "too large for a Makefile";
    else if (!(p = heap_alloc_reserved_in(HEAP_SHELL, HEAP_BULK, (size_t)size + 1)))
        why = "out of memory";
    else if ((err = fs_read(f, p, (size_t)size, len)) != FS_OK)
        why = fs_strerror(err);
    fs_close(f);
    heap_release(HEAP_FILES, f);
    if (why)
        heap_release(HEAP_SHELL, p);
    else
        *text = p;
    return why;
}

static make_rm_t card_remove(const void *who, const char *path, const char **why) {
    fs_err_t err = fs_remove(who, path);
    if (err == FS_OK)
        return MAKE_GONE;
    *why = fs_strerror(err);
    return err == FS_BUSY ? MAKE_BUSY : MAKE_KEPT;
}

static bool card_now(fs_time_t *t) {
    *t = fs_now();
    return timesync_clock_set();
}

static void card_note(const char *path, const char *why) {
    if (why)
        log_msg(SOS_LOG_USER | SOS_LOG_WARNING, "make: %s may be half-written and is still there: %s", path, why);
    else
        log_msg(SOS_LOG_USER | SOS_LOG_INFO, "make: removed %s: its recipe was stopped", path);
}

static uint32_t card_id(void) {
    return files_card();
}

static const make_fs_t card = {
    .card = card_id, .mount = card_mount, .who = card_who, .resolve = path_resolve, .look = card_look, .load = card_load,
    .remove = card_remove, .now = card_now, .stopping = native_stopping, .us = shell_now_us, .note = card_note,
};

static void run_make(shell_t *sh, int argc, char **argv) {
    make_command(sh, argc, argv, &card);
}

const shell_cmd_t make_commands[] = {
    {"make", NULL, run_make, NULL, SHELL_PATH},
    {0},
};
