// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See glob_fs.h.

#include "files/glob_fs.h"

#include <string.h>

#include <stdio.h>

#include "ff.h"
#include "pico/stdlib.h"
#include "core/heaptag.h"
#include "files/files.h"
#include "files/path.h"
#include "files/sdcard.h"

#define GLOB_PATH_LEN 256       // as the file commands: FatFs long names are up to 255 characters
// A line's reading stops past this, well inside the 8 s watchdog: GLOB_SCAN_MAX bounds the
// entries the expander sees, this the ones it doesn't (FatFs skips deleted entries itself).
#define GLOB_TIME_MAX_US 2000000u

typedef struct {
    glob_fs_t fs;               // first: the expander's pointer is this one's
    shell_t *sh;
    bool open;
    DIR dir;
    FILINFO fi;
    char path[GLOB_PATH_LEN];
    uint64_t start_us;
    char why[64 + GLOB_PATH_LEN];
} reader_t;

// The reader a glob_fs_t pointer came from (its first member): through void *, since reader_t
// is the more aligned (its DIR), and every glob_fs_t here is one of glob_fs_begin()'s.
static reader_t *reader_of(glob_fs_t *fs) {
    return (reader_t *)(void *)fs;
}

static bool resolve(reader_t *r, const char *path) {
    return path_resolve(r->sh->cwd, path, r->path, sizeof(r->path));
}

static void failed(reader_t *r, const char *what) {
    snprintf(r->why, sizeof(r->why), "can't read %s: %s", r->path, what);
    r->fs.why = r->why;
}

static bool too_slow(reader_t *r) {
    if (time_us_64() - r->start_us <= GLOB_TIME_MAX_US)
        return false;
    snprintf(r->why, sizeof(r->why), "too slow reading %s for the patterns (2 s at most)",
             r->path);
    r->fs.why = r->why;
    return true;
}

static glob_open_t fs_open(glob_fs_t *fs, const char *path) {
    reader_t *r = reader_of(fs);
    if (!resolve(r, path))
        return GLOB_OPEN_NONE;              // too long to be a name anything could open
    if (too_slow(r))
        return GLOB_OPEN_FAILED;
    FRESULT fr = f_opendir(&r->dir, r->path);
    r->open = fr == FR_OK;
    if (fr == FR_OK)
        return GLOB_OPEN_OK;
    if (fr == FR_NO_PATH || fr == FR_NO_FILE || fr == FR_INVALID_NAME)
        return GLOB_OPEN_NONE;              // not there, or a file
    failed(r, files_error((int)fr));
    return GLOB_OPEN_FAILED;
}

// Long names only (fname, never altname: §3.2).
static const char *fs_next(glob_fs_t *fs, bool *dir) {
    reader_t *r = reader_of(fs);
    if (too_slow(r))
        return NULL;
    FRESULT fr = f_readdir(&r->dir, &r->fi);
    if (fr != FR_OK) {
        failed(r, files_error((int)fr));
        return NULL;
    }
    if (!r->fi.fname[0])
        return NULL;
    *dir = (r->fi.fattrib & AM_DIR) != 0;
    return r->fi.fname;
}

static void fs_close(glob_fs_t *fs) {
    reader_t *r = reader_of(fs);
    if (r->open)
        f_closedir(&r->dir);
    r->open = false;
}

// Case folded as FatFs folds when it opens a name (§3.2).
static uint32_t fold(uint32_t c) {
    return c > 0xffff ? c : (uint32_t)ff_wtoupper((DWORD)c);
}

glob_fs_t *glob_fs_begin(shell_t *sh, const char **why) {
    *why = NULL;
    if (!sdcard_mount(sh)) {                // said why
        *why = "";
        return NULL;
    }
    reader_t *r = heap_alloc_or_reclaim(HEAP_FILES, sizeof(*r));   // leaves HEAP_RESERVE (#541)
    if (!r) {
        *why = "not enough free memory to expand the line's patterns";
        return NULL;
    }
    memset(r, 0, sizeof(*r));
    r->fs = (glob_fs_t){fs_open, fs_next, fs_close, fold, NULL};
    r->sh = sh;
    r->start_us = time_us_64();
    return &r->fs;
}

void glob_fs_end(glob_fs_t *fs) {
    if (fs) {
        fs_close(fs);
        heap_release(HEAP_FILES, fs);
    }
}
