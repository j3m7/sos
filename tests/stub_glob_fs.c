// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/files/glob_fs.c's reader for the host tests that link the real shell_core.c: a card of
// paths set by the test (stub_glob_fs.h), empty unless set, so a pattern matches nothing and is
// passed on as typed. Relative paths are taken from "/".

#include "stub_glob_fs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "files/glob_fs.h"

static const char *const *card;     // NULL-terminated; a trailing '/' marks a directory
static bool card_fails;             // the mount fails ("" said)
static int opens;
static int asked = -1;
static const char *bad_dir;         // a directory that can't be read (absolute, ending in '/')
static int bad_after;               // -1: its open fails; n: its read fails after n entries

void stub_glob_fs_set(const char *const *paths) {
    card = paths;
    card_fails = false;
    opens = 0;
    bad_dir = NULL;
}

void stub_glob_fs_bad(const char *dir, int after) {
    bad_dir = dir;
    bad_after = after;
}

void stub_glob_fs_fail(bool fail) {
    card_fails = fail;
}

int stub_glob_fs_asked(void) {
    int was = asked;
    asked = -1;
    return was;
}

int stub_glob_fs_opens(void) {
    return opens;
}

typedef struct {
    glob_fs_t fs;
    char dir[512];                  // the directory read, absolute, ending in '/'
    int at;                         // the next card entry to look at
    int given;                      // entries given from this directory
    bool bad;                       // it is bad_dir
    char name[256];
} fake_t;

// `path` as an absolute path ending in '/', in `out`.
static void absolute(const char *path, char *out, size_t n) {
    size_t len = strlen(path);
    snprintf(out, n, "%s%s%s", path[0] == '/' ? "" : "/", path,
             len && path[len - 1] == '/' ? "" : "/");
    if (!strcmp(out, "//"))
        strcpy(out, "/");
}

static glob_open_t fake_open(glob_fs_t *fs, const char *path) {
    fake_t *f = (fake_t *)(void *)fs;
    absolute(path, f->dir, sizeof(f->dir));
    f->at = f->given = 0;
    opens++;
    f->bad = bad_dir && !strcasecmp(bad_dir, f->dir);
    if (f->bad && bad_after < 0) {
        fs->why = "can't read: disk error";
        return GLOB_OPEN_FAILED;
    }
    if (!strcmp(f->dir, "/"))
        return GLOB_OPEN_OK;
    for (int i = 0; card && card[i]; i++)
        if (!strcasecmp(card[i], f->dir))
            return GLOB_OPEN_OK;
    return GLOB_OPEN_NONE;
}

static const char *fake_next(glob_fs_t *fs, bool *dir) {
    fake_t *f = (fake_t *)(void *)fs;
    if (f->bad && f->given == bad_after) {
        fs->why = "can't read: disk error";
        return NULL;
    }
    size_t dlen = strlen(f->dir);
    for (; card && card[f->at]; f->at++) {
        const char *p = card[f->at];
        if (strncasecmp(p, f->dir, dlen) || !p[dlen])
            continue;
        const char *rest = p + dlen;
        const char *slash = strchr(rest, '/');
        if (slash && slash[1])
            continue;                       // deeper down
        size_t n = slash ? (size_t)(slash - rest) : strlen(rest);
        memcpy(f->name, rest, n);
        f->name[n] = '\0';
        *dir = slash != NULL;
        f->at++;
        f->given++;
        return f->name;
    }
    return NULL;
}

static void fake_close(glob_fs_t *fs) {
    (void)fs;
}

glob_fs_t *glob_fs_begin(shell_t *sh, glob_card_t need, const char **why) {
    *why = NULL;
    asked = (int)need;
    if (card_fails && need != GLOB_CARD_NEEDED)
        return NULL;
    if (card_fails) {
        shell_eprintf(sh, "no card\n");
        *why = "";
        return NULL;
    }
    fake_t *f = calloc(1, sizeof(*f));
    f->fs = (glob_fs_t){fake_open, fake_next, fake_close, NULL};
    return &f->fs;
}

void glob_fs_end(glob_fs_t *fs) {
    free(fs);
}
