// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The log files' card side (core/logfile_fat.h), through the file layer (src/fs, fs.h) as
// FS_SYSTEM: the files are SOS's own, at fixed paths in /sys/log, which is protected. The
// results are worded as FatFs's were (fs/fs_fresult.h), so what `log` and the log say is
// unchanged.

#include "core/logfile_fat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/logfile.h"
#include "files/files.h"
#include "fs/fs.h"
#include "fs/fs_fresult.h"

// The last failure goes away by itself, so the writer tries again later instead of waiting for a
// mount: memory short (FatFs allocates its long-name buffer for every open, FF_USE_LFN 3, #194);
// the file open elsewhere (FF_FS_LOCK: an append to a file a reader has open is FR_LOCKED, so an
// SFTP get of auth.log stopped every file until a remount, #493); every lock entry held
// (FR_TOO_MANY_OPEN_FILES); the card full (FILES_FULL from a short write, FR_DENIED from a new
// file's directory entry: until space is freed). A disk error stays until the next mount.
static bool last_temporary;

// A layer result as the FRESULT FatFs gave (fs_fresult.h): a short write is FILES_FULL, while a
// call that makes, removes or renames a name was FR_DENIED for "no room" (`name`).
static FRESULT fr_of(fs_err_t err, bool name) {
    return name ? fs_name_to_fresult(err) : fs_to_fresult(err);
}

static const char *failed(FRESULT fr) {
    last_temporary = fr == FR_NOT_ENOUGH_CORE || fr == FR_LOCKED || fr == FR_TOO_MANY_OPEN_FILES ||
                     fr == FR_DENIED || fr == FILES_FULL;
    return files_error(fr);
}

bool logfile_fat_temporary(void) { return last_temporary; }

// Make /sys and /sys/log; one that exists already is fine.
static FRESULT make_dirs(const char *path) {
    char dir[32];
    for (const char *slash = strchr(path + 1, '/'); slash; slash = strchr(slash + 1, '/')) {
        size_t n = (size_t)(slash - path);
        if (n >= sizeof(dir))
            return FR_INVALID_NAME;
        memcpy(dir, path, n);
        dir[n] = '\0';
        FRESULT fr = fr_of(fs_mkdir(&FS_SYSTEM, dir), true);
        if (fr != FR_OK && fr != FR_EXIST)
            return fr;
    }
    return FR_OK;
}

// The handle is on the caller's stack, as the FIL was: the writer runs on core 0 alone, opens,
// writes and closes within the call, and never from inside a layer call (the layer never logs).
bool logfile_fat_append(const char *path, const char *data, size_t n, const char **why) {
    fs_file_t f;
    const unsigned mode = FS_O_WRITE | FS_O_CREATE | FS_O_APPEND;     // FA_OPEN_APPEND | FA_WRITE
    FRESULT fr = fr_of(fs_open(&f, &FS_SYSTEM, path, mode), true);
    if (fr == FR_NO_PATH && (fr = make_dirs(path)) == FR_OK)
        fr = fr_of(fs_open(&f, &FS_SYSTEM, path, mode), true);
    if (fr != FR_OK) {
        *why = failed(fr);
        return false;
    }
    size_t done = 0;
    fr = fr_of(fs_write(&f, data, n, &done), false);
    bool over = fs_size(&f) >= LOGFILE_SIZE_MAX;
    FRESULT cr = fr_of(fs_close(&f), false);    // syncs: the lines are on the card when it returns
    if (fr == FR_OK && done != n)
        fr = FILES_FULL;                    // the card is full
    if (fr == FR_OK)
        fr = cr;
    if (fr != FR_OK) {
        *why = failed(fr);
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
    FRESULT fr = fr_of(stat_result(path), true);
    if (fr == FR_NO_FILE || fr == FR_NO_PATH)
        return true;                        // nothing since the last rotation: keep its .1
    if (fr == FR_OK)
        fr = fr_of(fs_remove(&FS_SYSTEM, old), true);
    if (fr == FR_OK || fr == FR_NO_FILE)
        fr = fr_of(fs_rename(&FS_SYSTEM, path, old, 0), true);
    if (fr != FR_OK && fr != FR_NO_FILE) {     // no file to rotate is fine
        *why = failed(fr);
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
    FRESULT fr = fr_of(fs_open(&f, &FS_SYSTEM, ROTATED_PATH, mode), true);
    if (fr == FR_NO_PATH && (fr = make_dirs(ROTATED_PATH)) == FR_OK)
        fr = fr_of(fs_open(&f, &FS_SYSTEM, ROTATED_PATH, mode), true);
    if (fr == FR_OK) {
        size_t done = 0;
        fr = fr_of(fs_write(&f, buf, (size_t)len, &done), false);
        FRESULT cr = fr_of(fs_close(&f), false);
        if (fr == FR_OK && done != (size_t)len)
            fr = FILES_FULL;
        if (fr == FR_OK)
            fr = cr;
    }
    if (fr != FR_OK) {
        *why = failed(fr);
        return false;
    }
    return true;
}
