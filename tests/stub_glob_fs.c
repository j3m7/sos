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

void stub_glob_fs_set(const char *const *paths) {
    card = paths;
    card_fails = false;
    opens = 0;
}

void stub_glob_fs_fail(bool fail) {
    card_fails = fail;
}

int stub_glob_fs_opens(void) {
    return opens;
}

typedef struct {
    glob_fs_t fs;
    char dir[512];                  // the directory read, absolute, ending in '/'
    int at;                         // the next card entry to look at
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

static bool fake_open(glob_fs_t *fs, const char *path) {
    fake_t *f = (fake_t *)fs;
    absolute(path, f->dir, sizeof(f->dir));
    f->at = 0;
    opens++;
    if (!strcmp(f->dir, "/"))
        return true;
    for (int i = 0; card && card[i]; i++)
        if (!strcasecmp(card[i], f->dir))
            return true;
    return false;
}

static const char *fake_next(glob_fs_t *fs, bool *dir) {
    fake_t *f = (fake_t *)fs;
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
        return f->name;
    }
    return NULL;
}

static void fake_close(glob_fs_t *fs) {
    (void)fs;
}

static glob_type_t fake_type(glob_fs_t *fs, const char *path) {
    (void)fs;
    char abs[512];
    absolute(path, abs, sizeof(abs));
    if (!strcmp(abs, "/"))
        return GLOB_TYPE_DIR;
    for (int i = 0; card && card[i]; i++) {
        size_t n = strlen(card[i]);
        if (!strcasecmp(card[i], abs))
            return GLOB_TYPE_DIR;
        if (n + 1 == strlen(abs) && !strncasecmp(card[i], abs, n))
            return GLOB_TYPE_FILE;
    }
    return GLOB_TYPE_NONE;
}

static uint32_t fold(uint32_t c) {
    return c >= 'a' && c <= 'z' ? c - 32 : c;
}

glob_fs_t *glob_fs_begin(shell_t *sh, const char **why) {
    *why = NULL;
    if (card_fails) {
        shell_eprintf(sh, "no card\n");
        *why = "";
        return NULL;
    }
    fake_t *f = calloc(1, sizeof(*f));
    f->fs = (glob_fs_t){fake_open, fake_next, fake_close, fake_type, fold};
    return &f->fs;
}

void glob_fs_end(glob_fs_t *fs) {
    free(fs);
}
