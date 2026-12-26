// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A card of a few script files in memory, for `sh <file>` (src/shell/script.h) in the shell
// tests. Include once, in a test that links script.c.

#ifndef SOS_SCRIPT_FAKE_FS_H
#define SOS_SCRIPT_FAKE_FS_H

#include <stdio.h>
#include <string.h>

#include "shell/script.h"

typedef struct {
    char path[64];
    char text[SCRIPT_SIZE_MAX + 2048];
    size_t len;
    script_id_t id;
} ffile_t;

static ffile_t ff_files[6];
static int ff_reads;            // read_at() calls: each one an open, a read and a close
static const shell_t *ff_read_sh;   // the shell the last one was for

static void ff_reset(void) {
    memset(ff_files, 0, sizeof(ff_files));
    ff_reads = 0;
    ff_read_sh = NULL;
}

static ffile_t *ff_find(const char *path) {
    for (int i = 0; i < 6; i++)
        if (ff_files[i].path[0] && !strcmp(ff_files[i].path, path))
            return &ff_files[i];
    return NULL;
}

// A file `path` (absolute) with `text`: a new one, or saved again (a new time) when `same_id`
// is false; with it, the bytes change and the identity doesn't (an edit within the same second,
// at the same size and inode).
static void ff_write(const char *path, const char *text, size_t len, bool same_id) {
    ffile_t *f = ff_find(path);
    if (!f) {
        for (int i = 0; i < 6 && !f; i++)
            if (!ff_files[i].path[0])
                f = &ff_files[i];
        if (!f)
            abort();                    // more files than the fake holds: a test to fix
        snprintf(f->path, sizeof(f->path), "%s", path);
        f->id.card = 1;
        f->id.ino = (uint32_t)(f - ff_files) + 2;
    }
    memcpy(f->text, text, len);
    f->len = len;
    if (!same_id) {
        f->id.size = (uint32_t)len;
        f->id.mtime++;
    }
}

#define ff_put(path, text) ff_write((path), (text), strlen(text), false)

static bool ff_resolve(shell_t *s, const char *name, char *path, size_t size) {
    if (name[0] == '/')
        snprintf(path, size, "%s", name);
    else
        snprintf(path, size, "%s%s%s", s->cwd, strcmp(s->cwd, "/") ? "/" : "", name);
    return true;
}

static int ff_read_at(const shell_t *sh, const char *path, uint32_t off, char *buf, size_t len,
                      script_id_t *id, const char **why) {
    ff_reads++;
    ff_read_sh = sh;
    ffile_t *f = ff_find(path);
    if (!f) {
        *why = "no such file";
        return -1;
    }
    *id = f->id;
    // The padding after its last field differs at every read: it says nothing of the file.
    memset(&id->mode + 1, ff_reads, sizeof(*id) - offsetof(script_id_t, mode) - sizeof(id->mode));
    if (off >= f->len)
        return 0;
    size_t n = f->len - off < len ? f->len - off : len;
    memcpy(buf, f->text + off, n);
    return (int)n;
}

static const script_fs_t ff_fs = {ff_resolve, ff_read_at};

#endif
