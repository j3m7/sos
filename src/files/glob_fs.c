// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See glob_fs.h.

#include "files/glob_fs.h"

#include <string.h>

#include "ff.h"
#include "core/heaptag.h"
#include "files/path.h"
#include "files/sdcard.h"

#define GLOB_PATH_LEN 256       // as the file commands: FatFs long names are up to 255 characters

typedef struct {
    glob_fs_t fs;               // first: the expander's pointer is this one's
    shell_t *sh;
    bool open;
    DIR dir;
    FILINFO fi;
    char path[GLOB_PATH_LEN];
} reader_t;

// The reader a glob_fs_t pointer came from (its first member): through void *, since reader_t
// is the more aligned (its DIR), and every glob_fs_t here is one of glob_fs_begin()'s.
static reader_t *reader_of(glob_fs_t *fs) {
    return (reader_t *)(void *)fs;
}

static bool resolve(reader_t *r, const char *path) {
    return path_resolve(r->sh->cwd, path, r->path, sizeof(r->path));
}

static bool fs_open(glob_fs_t *fs, const char *path) {
    reader_t *r = reader_of(fs);
    r->open = resolve(r, path) && f_opendir(&r->dir, r->path) == FR_OK;
    return r->open;
}

// Long names only (fname, never altname: §3.2).
static const char *fs_next(glob_fs_t *fs, bool *dir) {
    reader_t *r = reader_of(fs);
    if (f_readdir(&r->dir, &r->fi) != FR_OK || !r->fi.fname[0])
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

static glob_type_t fs_type(glob_fs_t *fs, const char *path) {
    reader_t *r = reader_of(fs);
    if (!resolve(r, path))
        return GLOB_TYPE_NONE;
    if (!strcmp(r->path, "/"))
        return GLOB_TYPE_DIR;               // f_stat can't stat the root
    if (f_stat(r->path, &r->fi) != FR_OK)
        return GLOB_TYPE_NONE;
    return (r->fi.fattrib & AM_DIR) ? GLOB_TYPE_DIR : GLOB_TYPE_FILE;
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
    reader_t *r = heap_alloc_reserved(HEAP_FILES, sizeof(*r));     // leaves HEAP_RESERVE (#541)
    if (!r) {
        *why = "not enough free memory to expand the line's patterns";
        return NULL;
    }
    memset(r, 0, sizeof(*r));
    r->fs = (glob_fs_t){fs_open, fs_next, fs_close, fs_type, fold};
    r->sh = sh;
    return &r->fs;
}

void glob_fs_end(glob_fs_t *fs) {
    if (fs) {
        fs_close(fs);
        heap_release(HEAP_FILES, fs);
    }
}
