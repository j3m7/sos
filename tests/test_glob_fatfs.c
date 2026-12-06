// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The shell's pattern expansion (src/shell/globexp.c) over the card's reader (src/files/
// glob_fs.c) on real FatFs: the host-compiled ff.c with the firmware's ffconf.h, over an exFAT
// RAM disk (tests/fsck_disk.c). Long names only, case folded as FatFs folds (ff_wtoupper(),
// non-ASCII too), directories only where the pattern says so, relative to the working
// directory, and the name "?" FatFs returns for a name too long for its buffer skipped
// (docs/design/globbing.md §3.2, #970).

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "ff.h"
#include "pico/stdlib.h"
#include "core/heaptag.h"

#include "files/files.h"
#include "files/glob_fs.h"
#include "files/sdcard.h"
#include "fsck_disk.h"
#include "shell/globexp.h"
#include "shell/shell.h"
#include "shell/words.h"
#include "test.h"

// --- what glob_fs.c needs around it ---------------------------------------------------------

static bool mount_ok = true;

static uint64_t now_us, step_us;            // the clock moves step_us at each read

uint64_t time_us_64(void) {
    return now_us += step_us;
}

const char *files_error(int fr) {
    static char buf[32];
    snprintf(buf, sizeof(buf), "FatFs error %d", fr);
    return buf;
}

bool sdcard_mount(shell_t *sh) {
    (void)sh;
    return mount_ok;
}

// --- helpers --------------------------------------------------------------------------------

static shell_t sh;
static fsck_disk_t *disk;
static char out[1024];

static void touch(const char *path) {
    FIL f;
    CHECK(f_open(&f, path, FA_WRITE | FA_CREATE_ALWAYS) == FR_OK);
    CHECK(f_close(&f) == FR_OK);
}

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
    disk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, FM_EXFAT, 1, 0);
    CHECK(disk != NULL);
    CHECK(fsck_disk_mount(disk));
    memset(&sh, 0, sizeof(sh));
    strcpy(sh.cwd, "/");
    mount_ok = true;
    step_us = 0;
    CHECK(f_mkdir("/logs") == FR_OK);
    CHECK(f_mkdir("/logs/sub") == FR_OK);
    touch("/logs/a.log");
    touch("/logs/B.LOG");
    touch("/logs/c.txt");
    touch("/logs/sub/deep.log");
    touch("/\xc3\xa4pfel.txt");             // äpfel.txt
    touch("/.hidden");
}

static void card_end(void) {
    fsck_disk_unmount();
    fsck_disk_free(disk);
}

// --- tests ----------------------------------------------------------------------------------

TEST(matches_long_names_case_folded) {
    card();
    CHECK_EXPANDS("cat /logs/*.log", "cat /logs/a.log /logs/B.LOG");
    CHECK_EXPANDS("cat /LOGS/?.Log", "cat /LOGS/a.log /LOGS/B.LOG");    // typed parts kept
    CHECK_EXPANDS("cat /\xc3\x84*", "cat /\xc3\xa4pfel.txt");   // Ä* folds as FatFs folds
    CHECK_EXPANDS("cat /*", "cat /logs /\xc3\xa4pfel.txt");     // no .hidden
    CHECK_EXPANDS("cat /.h*", "cat /.hidden");
    card_end();
}

TEST(directories_and_the_working_directory) {
    card();
    CHECK_EXPANDS("ls /logs/*/", "ls /logs/sub/");
    CHECK_EXPANDS("cat /*/*/*.log", "cat /logs/sub/deep.log");
    CHECK_EXPANDS("cat /*/sub/deep.log /*/none", "cat /logs/sub/deep.log /*/none");
    strcpy(sh.cwd, "/logs");
    CHECK_EXPANDS("cat *.txt sub/*", "cat c.txt sub/deep.log");
    CHECK_EXPANDS("cat ../*.txt", "cat ../\xc3\xa4pfel.txt");
    CHECK_EXPANDS("cat /logs/a.log/*", "cat /logs/a.log/*");    // a file: no matches
    CHECK_EXPANDS("ls /*/..", "ls /logs/..");                   // . and .. joined as typed
    CHECK_EXPANDS("ls /logs/*/.", "ls /logs/sub/.");
    card_end();
}

// rm -r with patterns (#987): * never takes a dot name, and .* never reaches . or .. (exFAT keeps
// no such entries, and the walk joins them only where typed), in the root or below it.
TEST(dot_names_and_rm) {
    card();
    touch("/logs/.keep");
    CHECK(f_mkdir("/logs/.cache") == FR_OK);
    CHECK_EXPANDS("rm -r *", "rm -r logs \xc3\xa4pfel.txt");
    CHECK_EXPANDS("rm -r .*", "rm -r .hidden");
    CHECK_EXPANDS("rm -r /.*", "rm -r /.hidden");
    strcpy(sh.cwd, "/logs");
    CHECK_EXPANDS("rm -r *", "rm -r a.log B.LOG c.txt sub");
    CHECK_EXPANDS("rm -r .*", "rm -r .cache .keep");
    CHECK_EXPANDS("rm -r .?", "rm -r .?");          // no match, not ..
    CHECK_EXPANDS("rm -r .*/", "rm -r .cache/");     // directories: still not . or ..
    CHECK_EXPANDS("rm -r sub/.*", "rm -r sub/.*");
    CHECK_EXPANDS("rm -r ../.*", "rm -r ../.hidden");
    card_end();
}

// A name longer than FF_LFN_BUF bytes comes back as "?": nothing could open it, so it's skipped.
TEST(a_name_too_long_for_fatfs_is_skipped) {
    card();
    CHECK(f_mkdir("/long") == FR_OK);
    char path[512] = "/long/";
    for (int i = 0; i < 150; i++)
        strcat(path, "\xc3\xa9");           // 150 x é: 300 bytes, past FF_LFN_BUF's 255
    touch(path);
    touch("/long/short");
    CHECK_EXPANDS("cat /long/*", "cat /long/short");
    CHECK_EXPANDS("cat /long/?", "cat /long/?");    // the name "?" never matches
    card_end();
}

// A walk past 2 s is stopped, whatever it has counted (FatFs skips deleted entries unseen).
TEST(a_slow_card_refuses_the_line) {
    card();
    step_us = 400000;
    CHECK_EXPANDS("cat /logs/*", "error: too slow reading /logs for the patterns (2 s at most)");
    card_end();
}

// A read error is a refusal, never "no match" or a partial list.
TEST(a_read_error_refuses_the_line) {
    card();
    fsck_disk_unmount();
    CHECK(fsck_disk_mount(disk));               // nothing cached
    fsck_disk_reads_left = 0;
    const char *got = expand("cat /logs/sub/*");
    fsck_disk_reads_left = -1;
    CHECK(!strncmp(got, "error: can't read /logs/sub: ", 29));
    card_end();
}

TEST(no_card) {
    card();
    mount_ok = false;
    CHECK_EXPANDS("cat /logs/*", "error: ");        // the mount said why
    card_end();
}

TEST_MAIN(
    RUN(matches_long_names_case_folded);
    RUN(directories_and_the_working_directory);
    RUN(dot_names_and_rm);
    RUN(a_name_too_long_for_fatfs_is_skipped);
    RUN(a_slow_card_refuses_the_line);
    RUN(a_read_error_refuses_the_line);
    RUN(no_card);
)
