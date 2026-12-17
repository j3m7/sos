// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The log files' card side (core/logfile_fat.h), through the file layer (src/fs, fs.h) as
// FS_SYSTEM: the files are SOS's own, at fixed paths in /sys/log, which is protected. The
// results are worded by fs_strerror().

#include "core/logfile_fat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/logfile.h"
#include "fs/fs.h"

// The last failure goes away by itself, so the writer tries again later instead of waiting for a
// mount: memory short (FatFs allocates its long-name buffer for every open, FF_USE_LFN 3, #194);
// the file open elsewhere (FS_BUSY: an append to a file a reader has open is refused, so an
// SFTP get of auth.log stopped every file until a remount, #493); every lock entry held
// (FS_NFILE); the card full (FS_NOSPC: until space is freed). FatFs gave the card full as
// FR_DENIED, which also stood for a read-only entry or a directory in the way (FS_ACCES,
// FS_ISDIR, FS_NOTEMPTY): those are tried again too, as they were. A disk error stays until the
// next mount.
static bool last_temporary;

static const char *failed(fs_err_t err) {
    last_temporary = err == FS_NOMEM || err == FS_BUSY || err == FS_NFILE || err == FS_NOSPC ||
                     err == FS_ACCES || err == FS_ISDIR || err == FS_NOTEMPTY;
    return fs_strerror(err);
}

bool logfile_fat_temporary(void) { return last_temporary; }

// Make /sys and /sys/log; one that exists already is fine.
static fs_err_t make_dirs(const char *path) {
    char dir[32];
    for (const char *slash = strchr(path + 1, '/'); slash; slash = strchr(slash + 1, '/')) {
        size_t n = (size_t)(slash - path);
        if (n >= sizeof(dir))
            return FS_INVAL;
        memcpy(dir, path, n);
        dir[n] = '\0';
        fs_err_t err = fs_mkdir(&FS_SYSTEM, dir);
        if (err != FS_OK && err != FS_EXIST)
            return err;
    }
    return FS_OK;
}

// The handle is on the caller's stack, as the FIL was: the writer runs on core 0 alone, opens,
// writes and closes within the call, and never from inside a layer call (the layer never logs).
bool logfile_fat_append(const char *path, const char *data, size_t n, const char **why) {
    fs_file_t f;
    const unsigned mode = FS_O_WRITE | FS_O_CREATE | FS_O_APPEND;     // FA_OPEN_APPEND | FA_WRITE
    fs_err_t err = fs_open(&f, &FS_SYSTEM, path, mode);
    if ((err == FS_NOPATH || err == FS_NOTDIR) && (err = make_dirs(path)) == FS_OK)
        err = fs_open(&f, &FS_SYSTEM, path, mode);
    if (err != FS_OK) {
        *why = failed(err);
        return false;
    }
    size_t done = 0;
    err = fs_write(&f, data, n, &done);
    bool over = fs_size(&f) >= LOGFILE_SIZE_MAX;
    // Over FatFs the close syncs: the lines are on the card when it returns. Over ext4 they are
    // in the open group until its next commit (docs/design/ext4.md §16): within a second, or at
    // a `sync`, `reboot` or `poweroff`.
    fs_err_t cr = fs_close(&f);
    if (err == FS_OK && done != n)
        err = FS_NOSPC;                     // the card is full
    if (err == FS_OK)
        err = cr;
    if (err != FS_OK) {
        *why = failed(err);
        return false;
    }
    // A size cap besides the date (#493, F182): a flood, or a board whose clock is never set
    // (nothing rotates by date then), can't fill the card. The file goes to <name>.1 as at a
    // rotation, and the next line starts a new one. The lines are written either way: a rename
    // that fails (<name>.1 open in a reader) is tried again at the next append, still over the
    // cap, rather than failing this one and writing its lines twice.
    if (over) {
        const char *ignored;
        logfile_fat_rotate_file(path, &ignored);
    }
    return true;
}

// Whether `path` is there: fs_stat()'s result alone. Not inlined, so its fs_stat_t (and the
// backend's FILINFO under it) is on the stack only while it runs, not under the rename.
static __attribute__((noinline)) fs_err_t stat_result(const char *path) {
    fs_stat_t st;
    return fs_stat(&FS_SYSTEM, path, &st);
}

bool logfile_fat_rotate_file(const char *path, const char **why) {
    char old[48];
    snprintf(old, sizeof(old), "%s.1", path);
    fs_err_t err = stat_result(path);
    if (err == FS_NOENT || err == FS_NOPATH || err == FS_NOTDIR)
        return true;                        // nothing since the last rotation: keep its .1
    if (err == FS_OK)
        err = fs_remove(&FS_SYSTEM, old);
    if (err == FS_OK || err == FS_NOENT)
        err = fs_rename(&FS_SYSTEM, path, old, 0);
    if (err != FS_OK && err != FS_NOENT) {     // no file to rotate is fine
        *why = failed(err);
        return false;
    }
    return true;
}

#define ROTATED_PATH LOGFILE_DIR "/.rotated"

// The time of the last rotation: Unix seconds in decimal, one line.
bool logfile_fat_load_rotated(int64_t *unix_s) {
    fs_file_t f;
    char buf[24];
    size_t n = 0;
    if (fs_open(&f, &FS_SYSTEM, ROTATED_PATH, FS_O_READ) != FS_OK)
        return false;
    fs_err_t err = fs_read(&f, buf, sizeof(buf) - 1, &n);
    fs_close(&f);
    if (err != FS_OK)
        return false;
    buf[n] = '\0';
    char *end;
    long long v = strtoll(buf, &end, 10);
    if (end == buf || (*end && *end != '\n') || v <= 0)
        return false;                       // damaged: the count starts again
    *unix_s = v;
    return true;
}

bool logfile_fat_save_rotated(int64_t unix_s, const char **why) {
    fs_file_t f;
    char buf[24];
    int len = snprintf(buf, sizeof(buf), "%lld\n", (long long)unix_s);
    const unsigned mode = FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC;      // FA_CREATE_ALWAYS | FA_WRITE
    fs_err_t err = fs_open(&f, &FS_SYSTEM, ROTATED_PATH, mode);
    if ((err == FS_NOPATH || err == FS_NOTDIR) && (err = make_dirs(ROTATED_PATH)) == FS_OK)
        err = fs_open(&f, &FS_SYSTEM, ROTATED_PATH, mode);
    if (err == FS_OK) {
        size_t done = 0;
        err = fs_write(&f, buf, (size_t)len, &done);
        fs_err_t cr = fs_close(&f);
        if (err == FS_OK && done != (size_t)len)
            err = FS_NOSPC;
        if (err == FS_OK)
            err = cr;
    }
    if (err != FS_OK) {
        *why = failed(err);
        return false;
    }
    return true;
}
