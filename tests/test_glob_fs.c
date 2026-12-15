// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The shell's pattern expansion (src/shell/globexp.c) over the card's reader (src/files/
// glob_fs.c) through the file layer over its backend in memory (src/fs/fs_mem.c), and over ext4
// as test_glob_fs_ext4 (#1268): a path with a file where a directory should be has no matches,
// on both backends (FatFs's FS_NOPATH, ext4's FS_NOTDIR). The rest of glob_fs.c is
// test_glob_fatfs's, on real FatFs.

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"
#include "core/heap.h"
#include "core/heaptag.h"

#include "files/files.h"
#include "files/glob_fs.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "shell/globexp.h"
#include "shell/shell.h"
#include "shell/words.h"
#include "test.h"

// --- what glob_fs.c needs around it ---------------------------------------------------------

uint64_t time_us_64(void) {
    return 0;
}

bool sdcard_mount(shell_t *sh) {
    (void)sh;
    return true;
}

const fs_cred_t *files_cred(const shell_t *s) {
    (void)s;
    return &FS_CONSOLE;
}

// --- helpers --------------------------------------------------------------------------------

static shell_t sh;
static char out[4096];

// What the command gets: the words after expansion, one space between, or "error: <why>".
static const char *expand(const char *typed) {
    static char line[SHELL_LINE_MAX + 1];
    snprintf(line, sizeof(line), "%s", typed);
    words_t w;
    CHECK(words_split(line, &w) == NULL);
    unsigned char role[SHELL_WORDS_MAX];
    for (int i = 0; i < w.n; i++)
        role[i] = i ? GLOB_ROLE_MANY : GLOB_ROLE_NONE;
    const char *why;
    glob_fs_t *fs = glob_fs_begin(&sh, &why);
    if (!fs) {
        snprintf(out, sizeof(out), "error: %s", why);
        return out;
    }
    void *block;
    why = globexp_run(&w, role, fs, &block);
    glob_fs_end(fs);
    if (why) {
        snprintf(out, sizeof(out), "error: %s", why);
        return out;
    }
    size_t len = 0;
    out[0] = '\0';
    for (int i = 0; i < w.n; i++)
        len += (size_t)snprintf(out + len, sizeof(out) - len, i ? " %s" : "%s", w.v[i]);
    heap_release(HEAP_EDIT, block);
    return out;
}

#define CHECK_EXPANDS(typed, wanted) do {                                                     \
        const char *got_ = expand(typed);                                                   \
        test_checks++;                                                                      \
        if (strcmp(got_, (wanted))) {                                                       \
            test_failures++;                                                                \
            fprintf(stderr, "%s:%d: %s: %s\n  got:    \"%s\"\n  wanted: \"%s\"\n", __FILE__,   \
                    __LINE__, test_current, (typed), got_, (wanted));                       \
        }                                                                                   \
    } while (0)

static void card(void) {
    fs_mem_reset();
    fs_init(fs_mem_own_lock(false));
    memset(&sh, 0, sizeof(sh));
    strcpy(sh.cwd, "/");
    CHECK_EQ(fs_mem_put("/logs/a.log", "a", 1), FS_OK);
    CHECK_EQ(fs_mem_put("/logs/sub/deep.log", "d", 1), FS_OK);
}

// --- tests ----------------------------------------------------------------------------------

TEST(matches_through_directories) {
    card();
    CHECK_EXPANDS("cat /logs/*.log", "cat /logs/a.log");
    CHECK_EXPANDS("cat /*/sub/*", "cat /logs/sub/deep.log");
    CHECK_EXPANDS("ls /logs/*/", "ls /logs/sub/");
}

// A file, itself or on the way, where the pattern needs a directory: no matches, the word kept
// as typed, as for a name that isn't there; never a failed line.
TEST(a_file_where_a_directory_is_wanted_has_no_matches) {
    card();
    CHECK_EXPANDS("cat /logs/a.log/*", "cat /logs/a.log/*");
    CHECK_EXPANDS("cat /logs/a.log/x/*", "cat /logs/a.log/x/*");
    CHECK_EXPANDS("cat /none/*", "cat /none/*");
    strcpy(sh.cwd, "/logs");
    CHECK_EXPANDS("cat a.log/*.txt sub/*", "cat a.log/*.txt sub/deep.log");
}

int main(void) {
    RUN(matches_through_directories);
    RUN(a_file_where_a_directory_is_wanted_has_no_matches);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures != 0;
}
