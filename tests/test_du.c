// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// du (src/files/du.c, #680) over the tree walker, through the file layer over its card in memory
// (src/fs/fs_mem.c), and over ext4 as test_du_ext4 (tests/fs_mem_ext4.c): per directory lines
// and -s, -b, a file and several paths as arguments, a missing path, a tree that reaches 511
// bytes, a name whose path is too long and a directory too many levels down (tests/longtree.h),
// a typed path too long, a directory bigger than one step, a slow client, Ctrl-C and a card change, and the
// layer's refusal of a ':' or a control character. On the twin alone, the space-used figure is
// checked against what the ext4 card itself lost (its free blocks before and after the tree was
// made, tests/fs_mem_ext4.h): files rounded up to blocks, and directories' own blocks, a
// directory that grew and was emptied again included; what differs is the blocks of an extent
// tree, which no size shows and du doesn't count, each entry's measured on its own.

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/log.h"
#include "files/du.h"
#include "fs/fs.h"
#include "files/files.h"
#include "files/sdcard.h"
#include "fs/fs_mem.h"
#include "fs/fs_vol.h"
#ifdef SOS_EXT4_TWIN_TEST
#include "fs_mem_ext4.h"
#endif
#include "shell/charwidth.h"
#include "shell/shell.h"
#include "longtree.h"
#include "test.h"

// --- what du needs around it ----------------------------------------------------------------

static uint64_t now;

uint64_t time_us_64(void) {
    return now += 100;
}

bool sdcard_mount(shell_t *sh) { (void)sh; return true; }
bool sdcard_mounted(void) { return true; }

static char out[1 << 17];
static size_t out_len;
static bool blocked;            // shell_write_space() said 0 and wasn't asked since

static longtree_room_t room;    // a slow client's room, when a test sets room.tight (longtree.h)

void shell_write(shell_t *s, const char *buf, size_t len) {
    (void)s;
    CHECK(!blocked);
    longtree_room_wrote(&room, len);
    if (len > sizeof(out) - 1 - out_len)
        len = sizeof(out) - 1 - out_len;
    memcpy(out + out_len, buf, len);
    out[out_len += len] = '\0';
}

void shell_ewrite(shell_t *s, const char *buf, size_t len) {
    shell_write(s, buf, len);
}

// As shell_core.c's shell_printf(): 256 bytes, a longer line cut to end in a newline.
static void vout(shell_t *sh, const char *fmt, va_list ap) {
    char buf[256];
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    if (n < 0)
        return;
    if ((size_t)n >= sizeof(buf)) {
        n = (int)sizeof(buf) - 1;
        buf[n - 1] = '\n';
    }
    shell_write(sh, buf, (size_t)n);
}

void shell_eprintf(shell_t *sh, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vout(sh, fmt, ap);
    va_end(ap);
}

void shell_printf(shell_t *sh, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vout(sh, fmt, ap);
    va_end(ap);
}

static int failed_calls;

void shell_job_failed(shell_t *s) {
    (void)s;
    failed_calls++;
}

#define SHELL_PIPE_STUB_OWN_MESSAGES
#include "shell_pipe_stub.h"

static int asks;
static int no_room_every;       // every n-th ask says no room (0: never)
static int card_change_at;      // the ask that changes the card (0: none)

// A card change as the firmware sees it: between two steps, and only by a mount, after which
// every open directory is stale. The ask says no room, so the step ends there.
int shell_write_space(shell_t *sh) {
    (void)sh;
    asks++;
    bool changed = card_change_at && asks == card_change_at;
    if (changed)
        fs_mem_card_change(true);
    blocked = no_room_every && asks % no_room_every == 0;
    // A change ends the step but isn't a full terminal: the next step's stop message is written
    // without asking, as at any stop.
    return blocked || changed ? 0 : 4096;
}

// progline.c's progress line, linked for progline_size(): du draws none.
bool shell_has_terminal(shell_t *s) { (void)s; return false; }
unsigned shell_width(shell_t *s) { (void)s; return 80; }
void shell_term_ctl(shell_t *s, const char *seq) { (void)s; (void)seq; }
int charwidth(uint32_t cp) { (void)cp; return 1; }

void log_msg(int priority, const char *fmt, ...) {
    (void)priority;
    (void)fmt;
}

static int steps;
static int cancel_at;           // the step that gets Ctrl-C (0: none)

void shell_job_ready(shell_t *s) { (void)s; }  // the main loop's sleep (#1079): none here

void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) {
    for (steps = 1;; steps++) {
        bool cancel = cancel_at && steps == cancel_at;
        if (!step(sh, arg, cancel))
            return;
        if (cancel || steps >= 1000000) {
            CHECK(!"the job went on");
            return;
        }
    }
}

// --- the shell ------------------------------------------------------------------------------

static const shell_io_t io_ssh = {.name = "ssh", .console = false};
static shell_t sh;

// du asks for its room here (stub_shell_waits.c's is weak): by the rule above, and by the slow
// client's.
bool shell_job_room(shell_t *s, int need) {
    return longtree_room_ask(&room, need, shell_write_space(s));
}

static void run(const char *line) {
    char buf[512];
    char *argv[32];
    int argc = 0;
    snprintf(buf, sizeof(buf), "%s", line);
    for (char *w = strtok(buf, " "); w && argc < 31; w = strtok(NULL, " "))
        argv[argc++] = w;
    argv[argc] = NULL;
    out_len = 0;
    out[0] = '\0';
    failed_calls = 0;
    asks = 0;
    blocked = false;
    du_commands[0].runv(&sh, argc, argv);
}

#define CHECK_OUT(expected) do {                                                            \
        CHECK(!strcmp(out, (expected)));                                                    \
        if (strcmp(out, (expected)))                                                        \
            fprintf(stderr, "  output: \"%s\"\n  wanted: \"%s\"\n", out, (expected));       \
    } while (0)

#define CHECK_HAS(text) do {                                                                \
        CHECK(strstr(out, (text)) != NULL);                                                 \
        if (!strstr(out, (text)))                                                           \
            fprintf(stderr, "  output: \"%s\"\n  lacks: \"%s\"\n", out, (text));            \
    } while (0)

// The lines of the output.
static int out_lines(void) {
    int n = 0;
    for (const char *o = out; (o = strchr(o, '\n')); o++)
        n++;
    return n;
}

// Whether the output's last line ends in `tail`.
static bool out_ends(const char *tail) {
    size_t n = strlen(tail);
    return out_len >= n && !strcmp(out + out_len - n, tail);
}

// --- the card -------------------------------------------------------------------------------

static uint32_t cluster;           // the card's unit: an ext4 block

static void card(void) {
    fs_mem_reset();
    fs_mem_set_capacity(64u << 20);
    fs_mem_set_time(1798329600);            // 2026-12-27 00:00 UTC
    fs_init(&fs_mem_backend);
    memset(&sh, 0, sizeof(sh));
    sh.io = &io_ssh;
    strcpy(sh.cwd, "/");
    cancel_at = no_room_every = card_change_at = 0;
    room = (longtree_room_t){0};
    fs_volume_t vol;
    fs_why_t why = { 0 };
    CHECK_EQ(fs_volume(&vol, 0, &why), FS_OK);
    cluster = vol.unit;
    CHECK_EQ(cluster, 4096);
}

static void card_end(void) {
    CHECK_EQ(fs_mem_dirs_open(NULL), 0);    // du holds no directory once it has ended
}

// A file of `size` bytes, its contents a pattern.
static void put(const char *path, uint32_t size) {
    static uint8_t buf[1 << 16];
    CHECK(size <= sizeof(buf));
    for (uint32_t i = 0; i < size; i++)
        buf[i] = (uint8_t)(i * 7 + 1);
    CHECK_EQ(fs_mem_put(path, buf, size), FS_OK);
}

static void dir(const char *path) {
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, path), FS_OK);
}

// `n` files of `size` bytes in `path`, long names (a directory of many takes several blocks).
static void wide(const char *path, int n, uint32_t size) {
    char p[300];
    for (int i = 0; i < n; i++) {
        snprintf(p, sizeof(p), "%s/a file with a long name %04d.txt", path, i);
        put(p, size);
    }
}

#ifdef SOS_EXT4_TWIN_TEST
// The figures of du -s -b's line for `path`: bytes and space used.
static bool sums(const char *path, uint64_t *bytes, uint64_t *used) {
    char line[300];
    snprintf(line, sizeof(line), "du -s -b %s", path);
    run(line);
    unsigned long long b, u;
    if (sscanf(out, "%llu %llu", &b, &u) != 2)
        return false;
    *bytes = b;
    *used = u;
    return true;
}
#endif

// --- the tests ------------------------------------------------------------------------------

#ifdef SOS_EXT4_TWIN_TEST
static uint64_t rounded(uint64_t n) {
    return (n + cluster - 1) / cluster * cluster;
}

// What ext4 holds for `path` past what du counts for it: the blocks of its extent tree, which
// no size shows (the four extents in the inode take none). du counts a file's size and a
// directory's, rounded up to a block, a directory at least one.
static uint64_t extent_blocks(const char *path, bool is_dir) {
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_SYSTEM, path, &st), FS_OK);
    uint64_t counted = rounded(st.size);
    if (is_dir && counted == 0)
        counted = cluster;
    uint64_t held = fs_mem_ext4_blocks(path);
    CHECK(held >= counted);
    return held - counted;
}

// What du says a tree takes is what the ext4 card lost making it, its free blocks before and
// after (tests/fs_mem_ext4.h), but for the blocks of an extent tree: ext4's, held past a file's
// or directory's size, which du doesn't see (docs/design/ext4.md §18, settled in the fifth). A
// small tree takes none; a directory of 600 entries, grown block by block between its files'
// blocks, has more pieces than its inode's four extents and takes one.
TEST(du_used_is_what_the_card_lost) {
    card();
    uint64_t before = fs_mem_ext4_free_bytes();
    dir("/t");
    put("/t/a", 100);
    put("/t/B", cluster);                   // exactly a block
    put("/t/zero", 0);
    dir("/t/sub");
    put("/t/sub/c", cluster + 1);
    dir("/t/sub/deeper");
    put("/t/sub/deeper/x", 3 * cluster - 1);
    dir("/t/emptydir");
    uint64_t lost = before - fs_mem_ext4_free_bytes();
    uint64_t bytes, used;
    CHECK(sums("/t", &bytes, &used));
    CHECK_EQ(bytes, 100 + cluster + 0 + (cluster + 1) + (3 * cluster - 1));
    // 1+1+0+2+3 data blocks; 4 directories, each made by lwext4 with an index root and a leaf
    CHECK_EQ(used, 7 * cluster + 4 * 2 * cluster);
    CHECK_EQ(used, lost);
    CHECK_HAS(" (5 files, 4 directories)\n");

    dir("/t/wide");
    wide("/t/wide", 600, 10);
    lost = before - fs_mem_ext4_free_bytes();
    CHECK(sums("/t", &bytes, &used));
    CHECK_EQ(bytes, 100 + cluster + 0 + (cluster + 1) + (3 * cluster - 1) + 600 * 10);
    uint64_t extents = extent_blocks("/t", true) + extent_blocks("/t/sub", true) +
                       extent_blocks("/t/sub/deeper", true) + extent_blocks("/t/emptydir", true) +
                       extent_blocks("/t/wide", true);
    const char *files[] = { "/t/a", "/t/B", "/t/zero", "/t/sub/c", "/t/sub/deeper/x" };
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++)
        CHECK_EQ(extent_blocks(files[i], false), 0);
    char p[300];
    for (int i = 0; i < 600; i++) {
        snprintf(p, sizeof(p), "/t/wide/a file with a long name %04d.txt", i);
        CHECK_EQ(extent_blocks(p, false), 0);
    }
    CHECK_EQ(extents, cluster);             // the wide directory's one
    CHECK_EQ(used + extents, lost);
    if (used + extents != lost)
        fprintf(stderr, "  du says %llu, extents %llu, the card lost %llu (block %u)\n",
                (unsigned long long)used, (unsigned long long)extents, (unsigned long long)lost,
                (unsigned)cluster);
    CHECK_HAS(" (605 files, 5 directories)\n");
    CHECK_EQ(failed_calls, 0);
    card_end();
}

// An ext4 directory keeps the blocks it grew to when its entries are deleted, and its size says
// so: du counts that size (the card lost it all), not what the entries left would take.
TEST(du_counts_the_blocks_an_emptied_directory_keeps) {
    card();
    uint64_t before = fs_mem_ext4_free_bytes();
    dir("/t");
    dir("/t/shrunk");
    wide("/t/shrunk", 600, 0);              // several blocks of entries, no file data
    char p[300];
    for (int i = 0; i < 600; i++) {
        snprintf(p, sizeof(p), "/t/shrunk/a file with a long name %04d.txt", i);
        CHECK_EQ(fs_remove(&FS_SYSTEM, p), FS_OK);
    }
    uint64_t lost = before - fs_mem_ext4_free_bytes();
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_SYSTEM, "/t/shrunk", &st), FS_OK);
    CHECK(st.size > 3 * (uint64_t)cluster); // the blocks it grew to, kept
    uint64_t bytes, used;
    CHECK(sums("/t", &bytes, &used));
    CHECK_EQ(bytes, 0);
    CHECK_EQ(used, 2 * cluster + st.size);  // /t's two blocks and all of /t/shrunk's
    uint64_t extents = extent_blocks("/t", true) + extent_blocks("/t/shrunk", true);
    CHECK_EQ(used + extents, lost);
    if (used + extents != lost)
        fprintf(stderr, "  du says %llu, extents %llu, the card lost %llu (block %u)\n",
                (unsigned long long)used, (unsigned long long)extents, (unsigned long long)lost,
                (unsigned)cluster);
    run("du -s /t");
    CHECK_HAS("  /t (0 files, 2 directories)\n");
    card_end();
}
#endif

static void lines(void) {
    card();
    dir("/t");
    dir("/t/a");
    dir("/t/a/b");
    put("/t/a/b/f", 2048);
    dir("/t/c");
    run("du -b /t");                        // children before their parents, the top last
    const char *b = strstr(out, "  /t/a/b\n");
    const char *a = strstr(out, "  /t/a\n");
    const char *c = strstr(out, "  /t/c\n");
    const char *t = strstr(out, "  /t (1 file, 4 directories)\n");
    CHECK(b && a && c && t);
    CHECK(b && a && b < a);
    CHECK(a && t && a < t && c && c < t);
    CHECK(strstr(out, "        2048 ") != NULL);
    run("du -s /t");                        // one line, human units
    CHECK(!strchr(out, '\n') || strchr(out, '\n') == out + strlen(out) - 1);
    CHECK_HAS("2.0 KB");
    CHECK_HAS("  /t (1 file, 4 directories)\n");
    strcpy(sh.cwd, "/t/a");
    run("du -s");                           // the working directory
    CHECK_HAS("  /t/a (1 file, 2 directories)\n");
    run("du -s -b b/f ../c");               // a file, and several paths
    CHECK_HAS("        2048 ");
    CHECK_HAS("  b/f (1 file, 0 directories)\n");
    CHECK_HAS("  ../c (0 files, 1 directory)\n");
    CHECK_EQ(failed_calls, 0);
    run("du -s -b -h b/f");                 // the last of the two counts
    CHECK_HAS("2.0 KB");
    run("du -shb b/f");
    CHECK_HAS("        2048 ");
    run("du /nosuch");
    CHECK_OUT("du: /nosuch: no such file\n");
    CHECK_EQ(failed_calls, 1);
    run("du /t/a/b/f/");                    // as du: cannot access 'f/': Not a directory
    CHECK_OUT("du: /t/a/b/f/: not a directory\n");
    CHECK_EQ(failed_calls, 1);
    run("du -s /t/");
    CHECK_HAS("  /t/ (1 file, 4 directories)\n");
    run("du -x");
    CHECK_OUT("du: -x: unknown option\nusage: du [-shb] [<path>...]\n");
    run("du -s /t /t /t /t /t /t /t /t /t/a /t/c /t/a/b/f");    // as many as typed (`du -s *`)
    CHECK_EQ(failed_calls, 0);
    CHECK_EQ(out_lines(), 11);
    CHECK_HAS("  /t/a/b/f (1 file, 0 directories)\n");
    card_end();
}

TEST(du_lines_and_arguments) {
    lines();
}

// A tree whose deepest entries are at 511 bytes, the longest path the card takes (#1427): all
// of it is counted, and a directory's line is whole at that length.
TEST(du_counts_a_tree_that_reaches_511_bytes) {
    card();
    longtree_t t;
    longtree_long(&t, false);
    run("du -b /t");
    char want[LONGTREE_PATH + 32];
    snprintf(want, sizeof(want), "  %s\n", t.empty);
    CHECK_HAS(want);
    snprintf(want, sizeof(want), "  %s\n", t.b);
    CHECK_HAS(want);
    CHECK_HAS("          20 ");             // both files' bytes, in /t's line
    CHECK(out_ends("  /t (2 files, 4 directories)\n"));
    CHECK_EQ(out_lines(), 4);               // a line for each directory: no other
    CHECK_EQ(failed_calls, 0);
    card_end();
}

// A name whose path would be 512 bytes: said whole, counted as unreadable, the rest summed, the
// command fails.
TEST(du_reports_what_it_cannot_read) {
    card();
    longtree_t t;
    longtree_long(&t, true);
    run("du -s -b /t");
    char want[LONGTREE_PATH + 32];
    snprintf(want, sizeof(want), "du: %s: path too long\n", t.over);
    CHECK(!strncmp(out, want, strlen(want)));
    CHECK_HAS("          20 ");
    CHECK(out_ends("  /t (2 files, 4 directories, 1 unreadable)\n"));
    CHECK_EQ(out_lines(), 2);               // what it couldn't read, and /t's line: no other
    CHECK_EQ(failed_calls, 1);
    card_end();
}

// A tree deeper than the walk goes (WALK_LEVELS: /t and 127 directories below it): the directory
// 128 below /t is said and counted as unreadable, nothing in it is counted, the rest is summed
// and the command fails. Started further down, du counts it.
TEST(du_reports_what_is_too_many_directories_deep) {
    card();
    longtree_deep(130, 0);
    run("du -s -b /t");
    char p[LONGTREE_PATH], line[LONGTREE_PATH + 96];
    longtree_deep_path(p, 128);
    snprintf(line, sizeof(line), "du: %s: too many directories deep\n", p);
    CHECK(!strncmp(out, line, strlen(line)));
    CHECK_HAS("        1280 ");             // 128 files of 10 bytes
    CHECK(out_ends("  /t (128 files, 128 directories, 1 unreadable)\n"));
    CHECK_EQ(out_lines(), 2);               // the directory not entered, and /t's line: no other
    CHECK_EQ(failed_calls, 1);
    longtree_deep_path(p, 100);             // 202 bytes: a path that can be typed
    snprintf(line, sizeof(line), "du -b %s", p);
    run(line);
    snprintf(line, sizeof(line), "  %s (31 files, 31 directories)\n", p);
    CHECK(out_ends(line));
    longtree_deep_path(p, 130);             // each directory's line: the deepest, 262 bytes
    snprintf(line, sizeof(line), "  %s\n", p);
    CHECK_HAS(line);
    CHECK_EQ(out_lines(), 31);              // a line for each directory: no other
    CHECK_EQ(failed_calls, 0);
    card_end();
}

// The longest line du writes, to a slow client: a name of 255 bytes in a directory at 511
// (longtree_worst()). The client offers one byte less than the line: du waits, then writes the
// line whole, once, and the directories' lines after it. A step that asked for less room than
// its line needs would write past what it was given (longtree.h's room).
TEST(du_waits_for_room_for_its_longest_line) {
    card();
    longtree_t t;
    longtree_worst(&t);
    char worst[LONGTREE_PATH + 32], line[LONGTREE_PATH + 32];
    snprintf(worst, sizeof(worst), "du: %s: path too long\n", t.over);
    CHECK_EQ(strlen(worst), 787);
    room.tight = (int)strlen(worst) - 1;
    run("du -b /t");
    CHECK(room.refused > 0);
    room.tight = 0;
    CHECK(!strncmp(out, worst, strlen(worst)));                 // first, whole,
    CHECK(!strstr(out + strlen(worst), "path too long"));       // and once
    snprintf(line, sizeof(line), "  %s\n", t.empty);            // its directory's line, whole
    CHECK_HAS(line);
    CHECK(out_ends("  /t (1 file, 4 directories, 1 unreadable)\n"));
    CHECK_EQ(out_lines(), 5);               // that, and a line for each directory: no other
    CHECK_EQ(failed_calls, 1);
    card_end();
}

// What is typed stays at 255 bytes: a path of 256 is refused before anything is read.
TEST(du_refuses_a_typed_path_of_256_bytes) {
    card();
    char p[300] = "/", line[320], want[352];
    memset(p + 1, 'n', 254);                // 255 bytes
    dir(p);
    snprintf(line, sizeof(line), "du -s %s", p);
    run(line);
    snprintf(want, sizeof(want), "  %s (0 files, 1 directory)\n", p);
    CHECK_HAS(want);
    CHECK_EQ(failed_calls, 0);
    p[255] = 'n';                           // 256
    dir(p);
    snprintf(line, sizeof(line), "du -s %s", p);
    run(line);
    CHECK_OUT("du: path too long\n");
    CHECK_EQ(failed_calls, 1);
    card_end();
}

// More entries than a step, a slow client (nothing written without room: the stub checks),
// Ctrl-C with the total so far, and a card change.
static void big_and_stopped(void) {
    card();
    dir("/w");
    wide("/w", 600, 1);
    dir("/w/sub");
    wide("/w/sub", 40, 1);
    no_room_every = 3;
    run("du /w");
    CHECK_HAS("  /w/sub\n");
    CHECK_HAS("  /w (640 files, 2 directories)\n");
    CHECK(steps > 10);
    no_room_every = 0;
    cancel_at = 3;
    run("du -s /w");
    CHECK_HAS(" directory so far; stopped: Ctrl-C)\n");
    CHECK(!strstr(out, "640 files"));
    CHECK_EQ(failed_calls, 1);
    cancel_at = 0;
    card_change_at = 70;
    run("du -s /w");
    CHECK_HAS("so far; stopped: the card changed)\n");
    CHECK_EQ(failed_calls, 1);
    card_end();
}

TEST(du_big_slow_and_stopped) {
    big_and_stopped();
}

// ':' and control characters are a name's bytes (#1426): counted, and a missing one is missing.
static void odd_names(void) {
    card();
    dir("/a:b");
    put("/a:b/d\x01", 1000);
    run("du a:b");
    CHECK_EQ(failed_calls, 0);
    CHECK(strstr(out, "a:b") != NULL);
    run("du d\x01");
    CHECK_EQ(failed_calls, 1);
    CHECK(strstr(out, "d?: ") != NULL && strstr(out, "invalid name") == NULL);
    dir("/x\n4 KB\tetc");                    // can't pass for a line of its own
    run("du /");
    CHECK(strstr(out, "/x?4 KB?etc\n") != NULL);
    card_end();
}

TEST(du_a_colon_or_a_control_character_is_a_names_byte) {
    odd_names();
}

TEST_MAIN(
#ifdef SOS_EXT4_TWIN_TEST
    RUN(du_used_is_what_the_card_lost);
    RUN(du_counts_the_blocks_an_emptied_directory_keeps);
#endif
    RUN(du_lines_and_arguments);
    RUN(du_counts_a_tree_that_reaches_511_bytes);
    RUN(du_reports_what_it_cannot_read);
    RUN(du_reports_what_is_too_many_directories_deep);
    RUN(du_waits_for_room_for_its_longest_line);
    RUN(du_refuses_a_typed_path_of_256_bytes);
    RUN(du_big_slow_and_stopped);
    RUN(du_a_colon_or_a_control_character_is_a_names_byte);
)
