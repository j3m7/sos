// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See glob_fs.h.

#include "files/glob_fs.h"

#include <string.h>

#include <stdio.h>

#include "ff.h"                 // ff_wtoupper() alone: the fold stays FatFs's until phase 4 (§6)
#include "pico/stdlib.h"
#include "core/heaptag.h"
#include "files/files.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "fs/fs_fresult.h"

#define GLOB_PATH_LEN 256       // as the file commands: FatFs long names are up to 255 characters
// A line's reading stops past this, well inside the 8 s watchdog: GLOB_SCAN_MAX bounds the
// entries the expander sees, this the ones it doesn't (FatFs skips deleted entries itself).
#define GLOB_TIME_MAX_US 2000000u

typedef struct {
    glob_fs_t fs;               // first: the expander's pointer is this one's
    shell_t *sh;
    bool open;
    fs_dir_t dir;               // where the DIR was, its fs_stat_t where the FILINFO was
    fs_stat_t st;
    char path[GLOB_PATH_LEN];
    uint64_t start_us;
    char why[64 + GLOB_PATH_LEN];
} reader_t;

// The reader a glob_fs_t pointer came from (its first member): through void *, since reader_t
// is the more aligned (its fs_dir_t), and every glob_fs_t here is one of glob_fs_begin()'s.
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

// Whether `path` holds a ':' or a control character, which the layer refuses as FS_INVAL.
static bool odd_name(const char *path) {
    for (const unsigned char *p = (const unsigned char *)path; *p; p++)
        if (*p < 0x20 || *p == ':')
            return true;
    return false;
}

static glob_open_t dir_open(glob_fs_t *fs, const char *path) {
    reader_t *r = reader_of(fs);
    if (!resolve(r, path))
        return GLOB_OPEN_NONE;              // too long to be a name anything could open
    if (too_slow(r))
        return GLOB_OPEN_FAILED;
    // Read as the shell: the cred says whose handle it is (§4.6 rule 4); reading needs no right.
    fs_err_t err = fs_opendir(&r->dir, files_cred(r->sh), r->path);
    r->open = err == FS_OK;
    if (err == FS_OK)
        return GLOB_OPEN_OK;
    // A ':' (FatFs's drive prefix, FR_INVALID_DRIVE) or a control character (where FatFs cut the
    // path) refused the line, and still does, in decision 25's words (ext4.md §12): "invalid name".
    if (err == FS_INVAL && odd_name(r->path)) {
        failed(r, files_error(FR_INVALID_NAME));
        return GLOB_OPEN_FAILED;
    }
    // Not there, or a file: FatFs's FR_NO_PATH, FR_NO_FILE and FR_INVALID_NAME, the last now
    // FS_INVAL or FS_NAMETOOLONG.
    if (err == FS_NOPATH || err == FS_NOENT || err == FS_INVAL || err == FS_NAMETOOLONG)
        return GLOB_OPEN_NONE;
    failed(r, files_error(fs_to_fresult(err)));
    return GLOB_OPEN_FAILED;
}

// Long names only: over FatFs the layer's name is the FILINFO's fname, never altname (§3.2).
static const char *dir_next(glob_fs_t *fs, bool *dir) {
    reader_t *r = reader_of(fs);
    if (too_slow(r))
        return NULL;
    fs_err_t err = fs_readdir(&r->dir, &r->st);
    if (err != FS_OK) {
        failed(r, files_error(fs_to_fresult(err)));
        return NULL;
    }
    if (!r->st.name[0])
        return NULL;
    *dir = r->st.kind == FS_KIND_DIR;
    return r->st.name;
}

static void dir_close(glob_fs_t *fs) {
    reader_t *r = reader_of(fs);
    if (r->open)
        fs_closedir(&r->dir);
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
    r->fs = (glob_fs_t){dir_open, dir_next, dir_close, fold, NULL};
    r->sh = sh;
    r->start_us = time_us_64();
    return &r->fs;
}

void glob_fs_end(glob_fs_t *fs) {
    if (fs) {
        dir_close(fs);
        heap_release(HEAP_FILES, fs);
    }
}
