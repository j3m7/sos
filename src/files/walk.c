// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A directory tree on the card, depth first, a step at a time (walk.h).

#include "files/walk.h"

#include <string.h>

enum { ST_IDLE, ST_START, ST_WALK, ST_DONE };

bool walk_start(walk_t *w, const char *path) {
    memset(w, 0, sizeof(*w));
    size_t len = strlen(path);
    if (len >= WALK_PATH_LEN)
        return false;
    memcpy(w->path, path, len + 1);
    w->state = ST_START;
    return true;
}

const char *walk_path(const walk_t *w) {
    return w->path;
}

int walk_depth(const walk_t *w) {
    return w->depth;
}

static void close_level(walk_t *w, walk_level_t *l) {
    if (l->slot < 0)
        return;
    f_closedir(&w->dir[l->slot]);
    w->used[l->slot] = false;
    l->slot = -1;
}

// A free DIR, closing the outermost open level (not `keep`) for one if all are in use.
static int free_slot(walk_t *w, const walk_level_t *keep) {
    for (int i = 0; i < WALK_OPEN; i++)
        if (!w->used[i])
            return i;
    for (int d = 0; d < w->depth; d++) {
        walk_level_t *l = &w->level[d];
        if (l != keep && l->slot >= 0) {
            int s = l->slot;
            close_level(w, l);
            return s;
        }
    }
    return -1;              // can't happen: WALK_OPEN > 1
}

// Open w->path as a level's DIR.
static FRESULT open_level(walk_t *w, walk_level_t *l, const walk_level_t *keep) {
    int s = free_slot(w, keep);
    if (s < 0)
        return FR_TOO_MANY_OPEN_FILES;
    FRESULT fr = f_opendir(&w->dir[s], w->path);
    if (fr != FR_OK)
        return fr;
    w->used[s] = true;
    l->slot = (int8_t)s;
    return FR_OK;
}

// The directory w->path as a new level. FR_OK: entered; else an FRESULT or WALK_TOO_LONG.
static int push(walk_t *w) {
    if (w->depth == WALK_LEVELS)
        return WALK_TOO_LONG;               // can't happen: the path is full first
    walk_level_t *l = &w->level[w->depth];
    memset(l, 0, sizeof(*l));
    l->slot = -1;
    FRESULT fr = open_level(w, l, NULL);
    if (fr != FR_OK)
        return fr;
    l->len = (uint16_t)strlen(w->path);
    w->depth++;
    return FR_OK;
}

// The innermost level, done or failed: closed, off the walk.
static void pop(walk_t *w) {
    close_level(w, &w->level[--w->depth]);
}

static walk_event_t start(walk_t *w, FILINFO *fi, int *err) {
    memset(fi, 0, sizeof(*fi));
    w->state = ST_DONE;
    if (!strcmp(w->path, "/")) {
        fi->fattrib = AM_DIR;               // the root has no directory entry to stat
    } else {
        FRESULT fr = f_stat(w->path, fi);
        if (fr != FR_OK) {
            *err = fr;
            return WALK_ERROR;
        }
    }
    if (!(fi->fattrib & AM_DIR))
        return WALK_FILE;
    int r = push(w);
    if (r != FR_OK) {
        *err = r;
        return WALK_ERROR;
    }
    w->state = ST_WALK;
    return WALK_ENTER;
}

walk_event_t walk_next(walk_t *w, FILINFO *fi, int *err) {
    *err = FR_OK;
    if (w->state == ST_START)
        return start(w, fi, err);
    if (w->state != ST_WALK || w->depth == 0) {
        w->state = ST_DONE;
        return WALK_END;
    }
    walk_level_t *l = &w->level[w->depth - 1];
    w->path[l->len] = '\0';
    if (l->slot < 0) {                      // closed to make room deeper down: open it again
        FRESULT fr = open_level(w, l, l);
        if (fr != FR_OK) {
            *err = fr;
            w->depth--;
            return WALK_ERROR;
        }
        l->skip = l->read;
    }
    FRESULT fr = f_readdir(&w->dir[l->slot], fi);
    if (fr != FR_OK) {
        *err = fr;
        pop(w);
        return WALK_ERROR;
    }
    if (!fi->fname[0]) {
        pop(w);
        return WALK_LEAVE;
    }
    if (l->skip) {                          // given before the level was closed
        l->skip--;
        return WALK_MORE;
    }
    l->read++;
    if (!strcmp(fi->fname, ".") || !strcmp(fi->fname, ".."))
        return WALK_MORE;
    size_t name = strlen(fi->fname);
    size_t sep = l->len > 1 ? 1 : 0;
    if (l->len + sep + name >= WALK_PATH_LEN) {
        *err = WALK_TOO_LONG;
        return WALK_ERROR;                  // walk_path(): the directory; fi: the name
    }
    if (sep)
        w->path[l->len] = '/';
    memcpy(w->path + l->len + sep, fi->fname, name + 1);
    if (!(fi->fattrib & AM_DIR))
        return WALK_FILE;
    int r = push(w);
    if (r != FR_OK) {
        *err = r;
        return WALK_ERROR;
    }
    return WALK_ENTER;
}

FSIZE_t walk_dir_size(const walk_t *w) {
    if (w->state != ST_WALK || w->depth == 0)
        return 0;
    const walk_level_t *l = &w->level[w->depth - 1];
    if (l->slot < 0 || l->read || l->skip)
        return 0;                           // not just entered
#ifdef FF_DEFINED
    const DIR *d = &w->dir[l->slot];
    // FatFs sets objsize for an exFAT directory (valid when sclust != 0); on FAT it isn't set.
    return d->obj.fs && d->obj.fs->fs_type == FS_EXFAT && d->obj.sclust ? d->obj.objsize : 0;
#else
    return 0;                               // the tests' FatFs stand-ins (tests/stubs/ff.h)
#endif
}

void walk_removed(walk_t *w) {
    if (w->depth > 0 && w->level[w->depth - 1].read > 0)
        w->level[w->depth - 1].read--;
}

void walk_stop(walk_t *w) {
    for (int d = 0; d < w->depth; d++)
        close_level(w, &w->level[d]);
    w->depth = 0;
    if (w->state != ST_IDLE)
        w->state = ST_DONE;
}
