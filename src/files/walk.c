// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A directory tree on the card, depth first, a step at a time (walk.h).

#include "files/walk.h"

#include <string.h>

enum { ST_IDLE, ST_START, ST_WALK, ST_DONE };

bool walk_start(walk_t *w, const fs_cred_t *who, const char *path) {
    memset(w, 0, sizeof(*w));
    w->who = who;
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

const char *walk_strerror(int err) {
    if (err == WALK_TOO_LONG)
        return "path too long";
    if (err == WALK_TOO_DEEP)
        return "too many directories deep";
    return fs_strerror((fs_err_t)err);
}

static void close_level(walk_t *w, walk_level_t *l) {
    if (l->slot < 0)
        return;
    fs_closedir(&w->dir[l->slot]);
    w->used[l->slot] = false;
    l->slot = -1;
}

// A free directory handle, closing the outermost open level (not `keep`) for one if all are in use.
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

// Open w->path as a level's directory handle.
static fs_err_t open_level(walk_t *w, walk_level_t *l, const walk_level_t *keep) {
    int s = free_slot(w, keep);
    if (s < 0)
        return FS_NFILE;
    fs_err_t err = fs_opendir(&w->dir[s], w->who, w->path);
    if (err != FS_OK)
        return err;
    w->used[s] = true;
    l->slot = (int8_t)s;
    return FS_OK;
}

// The directory w->path as a new level. FS_OK: entered; else an fs_err_t or WALK_TOO_DEEP.
static int push(walk_t *w) {
    if (w->depth == WALK_LEVELS)
        return WALK_TOO_DEEP;               // met by short names: a 511-byte path has up to 255
    walk_level_t *l = &w->level[w->depth];
    memset(l, 0, sizeof(*l));
    l->slot = -1;
    fs_err_t err = open_level(w, l, NULL);
    if (err != FS_OK)
        return (int)err;
    l->len = (uint16_t)strlen(w->path);
    w->depth++;
    return FS_OK;
}

// push(), and once more if the caller could open what was shut (walk_t's `locked`).
static int enter(walk_t *w, fs_stat_t *st) {
    int r = push(w);
    if (r == FS_ACCES && w->locked && w->locked(w->locked_ctx, w->path, st))
        r = push(w);
    return r;
}

// The innermost level, done or failed: closed, off the walk.
static void pop(walk_t *w) {
    close_level(w, &w->level[--w->depth]);
}

static walk_event_t start(walk_t *w, fs_stat_t *st, int *err) {
    memset(st, 0, sizeof(*st));
    w->state = ST_DONE;
    if (!strcmp(w->path, "/")) {
        st->kind = FS_KIND_DIR;             // the root has no directory entry to stat
    } else {
        fs_err_t e = fs_stat(w->who, w->path, st);
        if (e != FS_OK) {
            *err = (int)e;
            return WALK_ERROR;
        }
    }
    if (st->kind != FS_KIND_DIR)
        return WALK_FILE;
    int r = enter(w, st);
    if (r != FS_OK) {
        *err = r;
        return WALK_ERROR;
    }
    w->state = ST_WALK;
    return WALK_ENTER;
}

walk_event_t walk_next(walk_t *w, fs_stat_t *st, int *err) {
    *err = FS_OK;
    if (w->state == ST_START)
        return start(w, st, err);
    if (w->state != ST_WALK || w->depth == 0) {
        w->state = ST_DONE;
        return WALK_END;
    }
    walk_level_t *l = &w->level[w->depth - 1];
    w->path[l->len] = '\0';
    if (l->slot < 0) {                      // closed to make room deeper down: open it again
        fs_err_t e = open_level(w, l, l);
        if (e != FS_OK) {
            *err = (int)e;
            w->depth--;
            return WALK_ERROR;
        }
        l->skip = l->read;
    }
    fs_err_t e = fs_readdir(&w->dir[l->slot], st);
    if (e != FS_OK) {
        *err = (int)e;
        pop(w);
        return WALK_ERROR;
    }
    if (!st->name[0]) {
        pop(w);
        return WALK_LEAVE;
    }
    if (l->skip) {                          // given before the level was closed
        l->skip--;
        return WALK_MORE;
    }
    l->read++;
    if (!strcmp(st->name, ".") || !strcmp(st->name, ".."))
        return WALK_MORE;
    size_t name = strlen(st->name);
    size_t sep = l->len > 1 ? 1 : 0;
    if (l->len + sep + name >= WALK_PATH_LEN) {
        *err = WALK_TOO_LONG;
        return WALK_ERROR;                  // walk_path(): the directory; st: the name
    }
    if (sep)
        w->path[l->len] = '/';
    memcpy(w->path + l->len + sep, st->name, name + 1);
    if (st->kind != FS_KIND_DIR)
        return WALK_FILE;
    int r = enter(w, st);
    if (r != FS_OK) {
        *err = r;
        return WALK_ERROR;
    }
    return WALK_ENTER;
}

uint64_t walk_dir_size(const walk_t *w) {
    if (w->state != ST_WALK || w->depth == 0)
        return 0;
    const walk_level_t *l = &w->level[w->depth - 1];
    if (l->slot < 0 || l->read || l->skip)
        return 0;                           // not just entered
    // The directory's recorded size: its blocks over ext4, the in-memory backend's own
    // (fs_mem.c) in the tests.
    return fs_dir_size(&w->dir[l->slot]);
}

void walk_removed(walk_t *w) {
    if (w->depth > 0 && w->level[w->depth - 1].read > 0)
        w->level[w->depth - 1].read--;
}

void walk_prune(walk_t *w) {
    if (w->state == ST_WALK && w->depth > 0)
        pop(w);
}

void walk_stop(walk_t *w) {
    for (int d = 0; d < w->depth; d++)
        close_level(w, &w->level[d]);
    w->depth = 0;
    if (w->state != ST_IDLE)
        w->state = ST_DONE;
}
