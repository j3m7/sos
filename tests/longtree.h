// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Trees at the tree walk's two limits (src/files/walk.h, #1427), for the tests of the commands
// over it (test_rm.c, test_du.c, test_files.c): one whose deepest entries are at 511 bytes, the
// longest path the file layer takes, with or without an entry at 512; and one of short names,
// deeper than the walk goes. Made through the file layer as the system, not with the commands:
// `mkdir` takes a typed path, 255 bytes at most.
//
// A path of 512 bytes can't be made by its name (the layer refuses it: FS_NAMETOOLONG). It comes
// about as it does on a board: a directory above it is renamed to a longer name.

#ifndef SOS_TEST_LONGTREE_H
#define SOS_TEST_LONGTREE_H

#include <stdbool.h>
#include <string.h>

#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "test.h"

#define LONGTREE_PATH 640       // room for any path here, the one of 512 bytes included
#define LONGTREE_FILE 10        // each file's bytes

// `p` gets one more name: '/' and `n` bytes of `c`.
static inline void longtree_name(char *p, char c, size_t n) {
    size_t len = strlen(p);
    CHECK(len + 1 + n < LONGTREE_PATH);
    p[len] = '/';
    memset(p + len + 1, c, n);
    p[len + 1 + n] = '\0';
}

static inline void longtree_dir(const char *path) {
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, path), FS_OK);
}

// Written through the layer: one look at the path, where fs_mem_put() over ext4 looks up every
// directory above the file first, which a tree 130 deep makes slow.
static inline void longtree_file(const char *path) {
    static fs_file_t f;
    size_t put = 0;
    CHECK_EQ(fs_open(&f, &FS_SYSTEM, path, FS_O_WRITE | FS_O_CREATE | FS_O_EXCL), FS_OK);
    CHECK_EQ(fs_write(&f, "0123456789", LONGTREE_FILE, &put), FS_OK);
    CHECK_EQ(put, LONGTREE_FILE);
    CHECK_EQ(fs_close(&f), FS_OK);
}

// /t                           a directory
// /t/short                     a file
// /t/aaa...                    `a`: a directory, 203 bytes
// /t/aaa.../bbb...             `b`: a directory, 404 bytes
// /t/aaa.../bbb.../fff...      `file`: 511 bytes
// /t/aaa.../bbb.../eee...      `empty`: a directory, 511 bytes
// /t/aaa.../bbb.../xxx...      `over`: a file at 512 bytes, only if asked for (else "")
// So 4 directories and 2 files within reach, and one file past it.
typedef struct {
    char a[LONGTREE_PATH], b[LONGTREE_PATH], file[LONGTREE_PATH], empty[LONGTREE_PATH];
    char over[LONGTREE_PATH];
    const char *over_name;      // its name alone
} longtree_t;

static inline void longtree_paths(longtree_t *t, size_t a_len, bool over) {
    memset(t, 0, sizeof(*t));
    strcpy(t->a, "/t");
    longtree_name(t->a, 'a', a_len);
    strcpy(t->b, t->a);
    longtree_name(t->b, 'b', 200);
    strcpy(t->file, t->b);
    longtree_name(t->file, 'f', 106);
    strcpy(t->empty, t->b);
    longtree_name(t->empty, 'e', 106);
    if (over) {
        strcpy(t->over, t->b);
        longtree_name(t->over, 'x', 107);
        t->over_name = strrchr(t->over, '/') + 1;
    }
}

static inline void longtree_long(longtree_t *t, bool over) {
    // With the entry at 512: all of it one byte shorter first, then `a` renamed.
    longtree_paths(t, over ? 199 : 200, over);
    longtree_dir("/t");
    longtree_file("/t/short");
    longtree_dir(t->a);
    longtree_dir(t->b);
    longtree_file(t->file);
    longtree_dir(t->empty);
    if (over) {
        longtree_file(t->over);
        char was[LONGTREE_PATH];
        strcpy(was, t->a);
        longtree_paths(t, 200, true);
        CHECK_EQ(fs_rename(&FS_SYSTEM, was, t->a, 0), FS_OK);
        CHECK_EQ(strlen(t->over), 512);
        fs_stat_t st;
        CHECK_EQ(fs_stat(&FS_SYSTEM, t->over, &st), FS_NAMETOOLONG);   // no call names it
    }
    CHECK_EQ(strlen(t->file), 511);
    CHECK_EQ(strlen(t->empty), 511);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_SYSTEM, t->file, &st), FS_OK);
    CHECK_EQ(fs_stat(&FS_SYSTEM, t->empty, &st), FS_OK);
}

// The tree with the entry at 512, `a` one byte shorter again: every entry can be named, the one
// that was past reach as `t->over` (511 bytes now).
static inline void longtree_shorten(longtree_t *t) {
    char was[LONGTREE_PATH];
    strcpy(was, t->a);
    longtree_paths(t, 199, true);
    CHECK_EQ(fs_rename(&FS_SYSTEM, was, t->a, 0), FS_OK);
}

// "/t" and `n` times "/d" below it.
static inline void longtree_deep_path(char *p, int n) {
    strcpy(p, "/t");
    for (int i = 0; i < n; i++)
        strcat(p, "/d");
}

// /t and `levels` directories "d" below one another, with a file "f" in each directory from the
// one `files_from` below /t on (0: in all of them, /t included). A walk from /t enters /t and 127
// of them (WALK_LEVELS 128): the one 128 below /t is not entered.
static inline void longtree_deep(int levels, int files_from) {
    char p[LONGTREE_PATH], f[LONGTREE_PATH + 2];
    CHECK((size_t)levels * 2 + 5 < LONGTREE_PATH);
    for (int i = 0; i <= levels; i++) {
        longtree_deep_path(p, i);
        longtree_dir(p);
        if (i < files_from)
            continue;
        strcpy(f, p);
        strcat(f, "/f");
        longtree_file(f);
    }
}

// The file "f" in the directory `n` below /t: there or not.
static inline bool longtree_deep_has(int n) {
    char f[LONGTREE_PATH + 2];
    longtree_deep_path(f, n);
    strcat(f, "/f");
    fs_stat_t st;
    return fs_stat(&FS_SYSTEM, f, &st) == FS_OK;
}

#endif
