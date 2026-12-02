// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The log files' FatFs side (core/logfile_fat.h).

#include "core/logfile_fat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ff.h"

#include "core/logfile.h"
#include "files/files.h"

// The last failure goes away by itself, so the writer tries again later instead of waiting for a
// mount: memory short (FatFs allocates its long-name buffer for every open, FF_USE_LFN 3, #194);
// the file open elsewhere (FF_FS_LOCK: an append to a file a reader has open is FR_LOCKED, so an
// SFTP get of auth.log stopped every file until a remount, #493); every lock entry held
// (FR_TOO_MANY_OPEN_FILES); the card full (FILES_FULL from a short write, FR_DENIED from a new
// file's directory entry: until space is freed). A disk error stays until the next mount.
static bool last_temporary;

static const char *failed(FRESULT fr) {
    last_temporary = fr == FR_NOT_ENOUGH_CORE || fr == FR_LOCKED || fr == FR_TOO_MANY_OPEN_FILES ||
                     fr == FR_DENIED || fr == FILES_FULL;
    return files_error(fr);
}

bool logfile_fat_temporary(void) { return last_temporary; }

// Make /var and /var/log; one that exists already is fine.
static FRESULT make_dirs(const char *path) {
    char dir[32];
    for (const char *slash = strchr(path + 1, '/'); slash; slash = strchr(slash + 1, '/')) {
        size_t n = (size_t)(slash - path);
        if (n >= sizeof(dir))
            return FR_INVALID_NAME;
        memcpy(dir, path, n);
        dir[n] = '\0';
        FRESULT fr = f_mkdir(dir);
        if (fr != FR_OK && fr != FR_EXIST)
            return fr;
    }
    return FR_OK;
}

bool logfile_fat_append(const char *path, const char *data, size_t n, const char **why) {
    FIL f;
    FRESULT fr = f_open(&f, path, FA_OPEN_APPEND | FA_WRITE);
    if (fr == FR_NO_PATH && (fr = make_dirs(path)) == FR_OK)
        fr = f_open(&f, path, FA_OPEN_APPEND | FA_WRITE);
    if (fr != FR_OK) {
        *why = failed(fr);
        return false;
    }
    UINT done = 0;
    fr = f_write(&f, data, (UINT)n, &done);
    bool over = f_size(&f) >= LOGFILE_SIZE_MAX;
    FRESULT cr = f_close(&f);               // syncs: the lines are on the card when it returns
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

bool logfile_fat_rotate_file(const char *path, const char **why) {
    char old[48];
    snprintf(old, sizeof(old), "%s.1", path);
    FILINFO fi;
    FRESULT fr = f_stat(path, &fi);
    if (fr == FR_NO_FILE || fr == FR_NO_PATH)
        return true;                        // nothing since the last rotation: keep its .1
    if (fr == FR_OK)
        fr = f_unlink(old);
    if (fr == FR_OK || fr == FR_NO_FILE)
        fr = f_rename(path, old);
    if (fr != FR_OK && fr != FR_NO_FILE) {     // no file to rotate is fine
        *why = failed(fr);
        return false;
    }
    return true;
}

#define ROTATED_PATH LOGFILE_DIR "/.rotated"

// The time of the last rotation: Unix seconds in decimal, one line.
bool logfile_fat_load_rotated(int64_t *unix_s) {
    FIL f;
    char buf[24];
    UINT n = 0;
    if (f_open(&f, ROTATED_PATH, FA_READ) != FR_OK)
        return false;
    FRESULT fr = f_read(&f, buf, sizeof(buf) - 1, &n);
    f_close(&f);
    if (fr != FR_OK)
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
    FIL f;
    char buf[24];
    int len = snprintf(buf, sizeof(buf), "%lld\n", (long long)unix_s);
    FRESULT fr = f_open(&f, ROTATED_PATH, FA_CREATE_ALWAYS | FA_WRITE);
    if (fr == FR_NO_PATH && (fr = make_dirs(ROTATED_PATH)) == FR_OK)
        fr = f_open(&f, ROTATED_PATH, FA_CREATE_ALWAYS | FA_WRITE);
    if (fr == FR_OK) {
        UINT done = 0;
        fr = f_write(&f, buf, (UINT)len, &done);
        FRESULT cr = f_close(&f);
        if (fr == FR_OK && done != (UINT)len)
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
