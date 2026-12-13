// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The shell's pattern expansion (src/shell/globexp.c) over the card's reader (src/files/
// glob_fs.c) on real FatFs: the file layer's FatFs backend (src/fs/fs_fat.c) over the
// host-compiled ff.c with the firmware's ffconf.h, over an exFAT RAM disk (tests/fsck_disk.c). Long names only, case folded as FatFs folds (ff_wtoupper(),
// non-ASCII too), directories only where the pattern says so, relative to the working
// directory, and the name "?" FatFs returns for a name too long for its buffer skipped
// (docs/design/globbing.md §3.2, #970).

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ff.h"
#include "pico/stdlib.h"
#include "core/heap.h"
#include "core/heaptag.h"

#include "files/dirtable.h"
#include "files/files.h"
#include "files/glob_fs.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "fs/fs_fat.h"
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

const char *files_error(FRESULT fr) {
    static char buf[32];
    snprintf(buf, sizeof(buf), "FatFs error %d", fr);
    return buf;
}

bool sdcard_mount(shell_t *sh) {
    (void)sh;
    return mount_ok;
}

// The card the file layer sees (fs_fat.c's card id): the same one throughout.
uint32_t sdcard_generation(void) {
    return 1;
}

// files.c's rule, stood in for: the shell each open asked for, and FS_CONSOLE given for it, so
// that a test sees the reader's opens take the shell's cred.
static const shell_t *cred_sh;
static unsigned cred_asks;
const fs_cred_t *files_cred(const shell_t *s) {
    cred_sh = s;
    cred_asks++;
    return &FS_CONSOLE;
}

// The heap as heaptag.c reads it (a weak reference there): no limit, or with `tight` set, only
// `room` above the reserve while any directory table is held: the tables are what stands
// between the line and its memory (#1081).
// short_edit is what the expander held the last time it was short.
static bool tight;
static size_t room, short_edit;
size_t heap_free(void) {
    if (tight && dirtable_stats().tables) {
        short_edit = heap_tag_used(HEAP_EDIT);
        return HEAP_RESERVE + room;
    }
    return SIZE_MAX;
}

// --- helpers --------------------------------------------------------------------------------

static shell_t sh;
static fsck_disk_t *disk;
static char out[8192];
static bool tight_after_open;               // expand() sets `tight` once the reader is made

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
    if (tight_after_open)
        tight = true;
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

// A mount, as the firmware's: a new card to the file layer, which glob_fs.c reads through.
static bool mount(void) {
    if (!fsck_disk_mount(disk))
        return false;
    fs_init(&fs_fat_backend);
    return true;
}

static void card(void) {
    disk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, FM_EXFAT, 1, 0);
    CHECK(disk != NULL);
    CHECK(mount());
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
    CHECK(mount());                             // nothing cached
    fsck_disk_reads_left = 0;
    const char *got = expand("cat /logs/sub/*");
    fsck_disk_reads_left = -1;
    CHECK(!strncmp(got, "error: can't read /logs/sub: ", 29));
    card_end();
}

// The tables are on (dirtable_ff.c's host build starts them at the first call).
// /big: enough names for a directory table (DT_MIN_SECTORS), built by a lookup of one that
// isn't there; "file-01*" matches 100 of them, more than the first 512 bytes of names hold.
static void big_dir(void) {
    CHECK(f_mkdir("/big") == FR_OK);
    char path[40];
    for (unsigned i = 0; i < 600; i++) {
        snprintf(path, sizeof(path), "/big/file-%04u.dat", i);
        touch(path);
    }
}

static void big_table(void) {
    FILINFO fi;
    CHECK(f_stat("/big/not-there", &fi) == FR_NO_FILE);
    CHECK(dirtable_stats().tables >= 1);
}

static void untight(void) {
    tight = tight_after_open = false;
}

// The tables hold the memory the line needs: the reader's allocation is refused, the tables give
// theirs back, and the line expands as it would have (#1081).
TEST(the_tables_give_memory_back_for_the_reader) {
    card();
    big_dir();
    static char wanted[sizeof(out)];
    snprintf(wanted, sizeof(wanted), "%s", expand("ls /big/file-00*"));
    CHECK(!strncmp(wanted, "ls /big/file-0000.dat /big/file-0001.dat ", 41));
    big_table();
    uint32_t drops = dirtable_stats().drops;
    tight = true;
    room = 0;                               // not even the reader fits while a table is held
    short_edit = 1;
    CHECK_EXPANDS("ls /big/file-00*", wanted);
    CHECK_EQ(short_edit, 0);                // short before the names' block
    CHECK_EQ(dirtable_stats().tables, 0);
    CHECK_EQ(dirtable_stats().drops, drops + 1);
    untight();
    card_end();
}

// The names outgrow their first block while the reader has /big open, and /big's table is the
// one dropped then: the reading goes on from where it was and finds the same names (§5.4: a DIR
// doesn't use the table).
TEST(the_tables_go_while_the_reader_has_their_directory_open) {
    card();
    big_dir();
    static char wanted[sizeof(out)];
    snprintf(wanted, sizeof(wanted), "%s", expand("ls /big/file-01*"));
    CHECK(strlen(wanted) == 3 + 100 * 19 - 1);      // "ls" and 100 names of 18 bytes
    big_table();
    uint32_t drops = dirtable_stats().drops;
    tight_after_open = true;
    // The first block of names (1552 bytes: 1040 of offsets and counts, 512 of names) fits, its
    // growth to 1024 bytes of names (2064) doesn't: short only once the reader is in /big.
    room = 1800;
    short_edit = 0;
    CHECK_EXPANDS("ls /big/file-01*", wanted);
    CHECK(short_edit >= 1552);
    CHECK_EQ(dirtable_stats().tables, 0);
    CHECK_EQ(dirtable_stats().drops, drops + 1);
    untight();
    card_end();
}

// Every directory is opened as the shell (files_cred(sh)).
TEST(the_reader_opens_as_its_shell) {
    card();
    cred_sh = NULL;
    cred_asks = 0;
    CHECK_EXPANDS("cat /*/*.log", "cat /logs/a.log /logs/B.LOG");
    CHECK(cred_sh == &sh);
    CHECK_EQ(cred_asks, 2u);                    // / and /logs
    card_end();
}

// A ':' (FatFs's drive prefix) or a control character in a directory to read refuses the line,
// as FatFs's FR_INVALID_DRIVE did, in decision 25's words: "invalid name".
TEST(a_colon_or_a_control_character_refuses_the_line) {
    card();
    CHECK_EXPANDS("cat a:b/*", "error: can't read /a:b: FatFs error 6");     // FR_INVALID_NAME
    CHECK_EXPANDS("cat /logs:x/*.log", "error: can't read /logs:x: FatFs error 6");
    CHECK_EXPANDS("cat /lo\x01gs/*", "error: can't read /lo\x01gs: FatFs error 6");
    CHECK_EXPANDS("cat /none/*", "cat /none/*");    // any other missing directory: no match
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
    RUN(the_tables_give_memory_back_for_the_reader);
    RUN(the_tables_go_while_the_reader_has_their_directory_open);
    RUN(the_reader_opens_as_its_shell);
    RUN(a_colon_or_a_control_character_refuses_the_line);
    RUN(no_card);
)
