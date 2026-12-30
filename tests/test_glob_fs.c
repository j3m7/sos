// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The shell's pattern expansion (src/shell/globexp.c) over the card's reader (src/files/
// glob_fs.c) through the file layer over its backend in memory (src/fs/fs_mem.c), and over ext4
// as test_glob_fs_ext4 (#1268): names matched by their bytes (case matters, non-ASCII too),
// dot names only where the pattern has the dot and never "." or "..", directories only where
// the pattern says so, relative to the working directory; a path with a file where a directory
// should be has no matches (ext4's FS_NOTDIR); a slow card, a read error, an invalid name and
// no card refuse the line; every directory opened as the shell (docs/design/globbing.md §3.2,
// #970).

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

static bool mount_ok = true;

static uint64_t now_us, step_us;            // the clock moves step_us at each read

uint64_t time_us_64(void) {
    return now_us += step_us;
}

bool sdcard_mounted(void) { return mount_ok; }
bool sdcard_mount_retry(void) { return mount_ok; }
bool sdcard_mount(shell_t *sh) {
    (void)sh;
    return mount_ok;
}

// files.c's rule, stood in for: the shell each open asked for, and FS_ROOT given for it, so
// that a test sees the reader's opens take the shell's cred.
static const shell_t *cred_sh;
static unsigned cred_asks;
const fs_cred_t *files_cred(const shell_t *s) {
    cred_sh = s;
    cred_asks++;
    return &FS_ROOT;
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
    glob_fs_t *fs = glob_fs_begin(&sh, GLOB_CARD_NEEDED, &why);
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

// An ext4 card has lost+found in its root from the format; the card in memory starts empty.
#ifdef SOS_EXT4_TWIN_TEST
#define LOST_FOUND(without, with) with
#else
#define LOST_FOUND(without, with) without
#endif

static void touch(const char *path) {
    CHECK_EQ(fs_mem_put(path, "", 0), FS_OK);
}

static void card(void) {
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    memset(&sh, 0, sizeof(sh));
    strcpy(sh.cwd, "/");
    mount_ok = true;
    step_us = 0;
    CHECK_EQ(fs_mem_put("/logs/a.log", "a", 1), FS_OK);
    CHECK_EQ(fs_mem_put("/logs/sub/deep.log", "d", 1), FS_OK);
    touch("/logs/B.LOG");
    touch("/logs/c.txt");
    touch("/\xc3\xa4pfel.txt");             // äpfel.txt
    touch("/.hidden");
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

// Names are their bytes: a pattern matches the case it has, a non-ASCII letter too, and a typed
// part must name what is there. * takes no dot name; the pattern's own dot does. The matches
// come sorted by their bytes.
TEST(matches_names_by_their_bytes) {
    card();
    CHECK_EXPANDS("cat /logs/*.LOG", "cat /logs/B.LOG");
    CHECK_EXPANDS("cat /logs/?.*", "cat /logs/B.LOG /logs/a.log /logs/c.txt");
    CHECK_EXPANDS("cat /LOGS/?.log", "cat /LOGS/?.log");            // no /LOGS: no match
    CHECK_EXPANDS("cat /\xc3\xa4*", "cat /\xc3\xa4pfel.txt");       // ä*
    CHECK_EXPANDS("cat /\xc3\x84*", "cat /\xc3\x84*");              // Ä*: another letter
    CHECK_EXPANDS("cat /*", "cat /logs " LOST_FOUND("", "/lost+found ") "/\xc3\xa4pfel.txt");
    CHECK_EXPANDS("cat /.h*", "cat /.hidden");                      // no .hidden without the dot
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
    // . and .. joined as typed, to directories only: no /äpfel.txt/.. nor /.hidden/..
    CHECK_EXPANDS("ls /*/..", "ls /logs/.." LOST_FOUND("", " /lost+found/.."));
    CHECK_EXPANDS("ls /logs/*/.", "ls /logs/sub/.");
}

// rm -r with patterns (#987): * never takes a dot name, and .* never reaches . or .. (an ext4
// directory holds both entries; the walk joins them only where typed), in the root or below it.
TEST(dot_names_and_rm) {
    card();
    touch("/logs/.keep");
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/logs/.cache"), FS_OK);
    CHECK_EXPANDS("rm -r *", "rm -r logs " LOST_FOUND("", "lost+found ") "\xc3\xa4pfel.txt");
    CHECK_EXPANDS("rm -r .*", "rm -r .hidden");
    CHECK_EXPANDS("rm -r /.*", "rm -r /.hidden");
    strcpy(sh.cwd, "/logs");
    CHECK_EXPANDS("rm -r *", "rm -r B.LOG a.log c.txt sub");
    CHECK_EXPANDS("rm -r .*", "rm -r .cache .keep");
    CHECK_EXPANDS("rm -r .?", "rm -r .?");          // no match, not ..
    CHECK_EXPANDS("rm -r ?", "rm -r ?");            // nor .
    CHECK_EXPANDS("rm -r .*/", "rm -r .cache/");    // directories: still not . or ..
    CHECK_EXPANDS("rm -r sub/.*", "rm -r sub/.*");
    CHECK_EXPANDS("rm -r ../.*", "rm -r ../.hidden");
}

// A walk past 2 s is stopped, whatever it has counted.
TEST(a_slow_card_refuses_the_line) {
    card();
    step_us = 400000;
    CHECK_EXPANDS("cat /logs/*", "error: too slow reading /logs for the patterns (2 s at most)");
    step_us = 0;
}

// A read error is a refusal, never "no match" or a partial list: at the directory's open, and
// at an entry after some were read.
TEST(a_read_error_refuses_the_line) {
    card();
    unsigned opens = fs_mem_calls(FS_MEM_OPENDIR);
    CHECK_EXPANDS("cat /logs/sub/*", "cat /logs/sub/deep.log");
    opens = fs_mem_calls(FS_MEM_OPENDIR) - opens;
    CHECK(opens >= 1);
    fs_mem_fail(FS_MEM_OPENDIR, opens, FS_IO);      // the last one opened: /logs/sub
    const char *got = expand("cat /logs/sub/*");
    CHECK(!strncmp(got, "error: can't read /logs/sub: ", 29));
    fs_mem_fail(FS_MEM_OPENDIR, 0, FS_OK);
    fs_mem_fail(FS_MEM_READDIR, 2, FS_IO);
    got = expand("cat /logs/*");
    CHECK(!strncmp(got, "error: can't read /logs: ", 25));
    fs_mem_fail(FS_MEM_READDIR, 0, FS_OK);
    CHECK_EQ(fs_mem_dirs_open(NULL), 0);
    CHECK_EXPANDS("cat /logs/*.log", "cat /logs/a.log");        // and the next line reads
}

// Every directory is opened as the shell (files_cred(sh)).
TEST(the_reader_opens_as_its_shell) {
    card();
    cred_sh = NULL;
    cred_asks = 0;
    CHECK_EXPANDS("cat /*/*.log", "cat /logs/a.log");
    CHECK(cred_sh == &sh);
    CHECK_EQ(cred_asks, LOST_FOUND(2u, 3u));        // / and /logs (and the twin's lost+found)
}

// ':' and control characters are a name's bytes (#1426): a directory so named is read, and one
// that isn't there gives no match, as any other.
TEST(a_colon_or_a_control_character_is_a_names_byte) {
    card();
    CHECK_EXPANDS("cat a:b/*", "cat a:b/*");
    CHECK_EXPANDS("cat /lo\x01gs/*", "cat /lo\x01gs/*");
    CHECK_EXPANDS("cat /none/*", "cat /none/*");
    CHECK_EQ(fs_mkdir(&FS_USER, "/a:b"), FS_OK);
    CHECK_EQ(fs_mem_put("/a:b/x\x01.log", "x", 1), FS_OK);
    CHECK_EXPANDS("cat a:b/*", "cat a:b/x\x01.log");
}

TEST(no_card) {
    card();
    mount_ok = false;
    CHECK_EXPANDS("cat /logs/*", "error: ");        // the mount said why
    mount_ok = true;
}

int main(void) {
    RUN(matches_through_directories);
    RUN(a_file_where_a_directory_is_wanted_has_no_matches);
    RUN(matches_names_by_their_bytes);
    RUN(directories_and_the_working_directory);
    RUN(dot_names_and_rm);
    RUN(a_slow_card_refuses_the_line);
    RUN(a_read_error_refuses_the_line);
    RUN(the_reader_opens_as_its_shell);
    RUN(a_colon_or_a_control_character_is_a_names_byte);
    RUN(no_card);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures != 0;
}
