// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// du (src/files/du.c, #680) over the tree walker on real FatFs: the host-compiled ff.c with the
// firmware's ffconf.h, over an exFAT RAM disk (tests/fsck_disk.c). The space-used figure is
// checked against what the card itself lost (f_getfree() before and after the tree was made):
// files rounded up to clusters, and directories' own clusters, long names included. Also: per
// directory lines and -s, -b, a file and several paths as arguments, a missing path, a name whose
// path is too long, a directory bigger than one step, a slow client, Ctrl-C and a card change.

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ff.h"
#include "f_util.h"
#include "pico/stdlib.h"

#include "core/log.h"
#include "files/du.h"
#include "fs/fs.h"
#include "files/files.h"
#include "files/sdcard.h"
#include "fsck_disk.h"
#include "fs/fs_fat.h"
#include "shell/charwidth.h"
#include "shell/shell.h"
#include "test.h"

// --- what du needs around it ----------------------------------------------------------------

static uint64_t now;

uint64_t time_us_64(void) {
    return now += 100;
}

const char *FRESULT_str(FRESULT i) {
    static char buf[32];
    snprintf(buf, sizeof(buf), "FatFs error %d", (int)i);
    return buf;
}

static uint32_t gen = 1;
static BYTE fs_fmt;

bool sdcard_mount(shell_t *sh) { (void)sh; return true; }
bool sdcard_mounted(void) { return true; }
uint32_t sdcard_generation(void) { return gen; }
// The card is fsck_disk's volume, mounted with its own FATFS rather than the backend's
// (src/fs/fs_fat_vol.c, tests/test_fs_fat.c): du asks the layer for its cluster.
fs_err_t __wrap_fs_volume(fs_volume_t *v, unsigned flags, fs_why_t *why);
fs_err_t __wrap_fs_volume(fs_volume_t *v, unsigned flags, fs_why_t *why) {
    (void)flags;
    (void)why;
    memset(v, 0, sizeof(*v));
    v->unit = (uint32_t)fsck_disk_fs()->csize * FF_MIN_SS;
    return FS_OK;
}

static char out[1 << 17];
static size_t out_len;
static bool blocked;            // shell_write_space() said 0 and wasn't asked since

void shell_write(shell_t *s, const char *buf, size_t len) {
    (void)s;
    CHECK(!blocked);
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
static fsck_disk_t *disk;

// A card change as the firmware sees it: between two steps, and only by a mount, which FatFs
// makes afresh (every open DIR invalid). The ask says no room, so the step ends there.
int shell_write_space(shell_t *sh) {
    (void)sh;
    asks++;
    bool changed = card_change_at && asks == card_change_at;
    if (changed) {
        fsck_disk_unmount();
        CHECK(fsck_disk_mount(disk));
        gen = 2;
    }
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

static void run(const char *line) {
    char buf[512];
    char *argv[12];
    int argc = 0;
    snprintf(buf, sizeof(buf), "%s", line);
    for (char *w = strtok(buf, " "); w && argc < 11; w = strtok(NULL, " "))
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

// --- the card -------------------------------------------------------------------------------

static uint32_t cluster;

static void card(BYTE fmt) {
    fs_fmt = fmt;
    disk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, fmt, 1, 0);
    CHECK(disk != NULL);
    CHECK(fsck_disk_mount(disk));
    memset(&sh, 0, sizeof(sh));
    sh.io = &io_ssh;
    strcpy(sh.cwd, "/");
    cancel_at = no_room_every = card_change_at = 0;
    gen = 1;
    fs_volume_t vol;
    fs_volume(&vol, 0, NULL);
    cluster = vol.unit;
}

static void card_end(void) {
    fsck_disk_unmount();
    fsck_disk_free(disk);
}

static uint64_t free_bytes(void) {
    DWORD n;
    FATFS *fs;
    CHECK(f_getfree("", &n, &fs) == FR_OK);
    return (uint64_t)n * cluster;
}

static void put(const char *path, uint32_t size) {
    CHECK(fsck_disk_put_file(path, size, 1));
}

static void dir(const char *path) {
    CHECK(f_mkdir(path) == FR_OK);
}

// `n` files of `size` bytes in `path`, long names (several directory slots each).
static void wide(const char *path, int n, uint32_t size) {
    char p[300];
    for (int i = 0; i < n; i++) {
        snprintf(p, sizeof(p), "%s/a file with a long name %04d.txt", path, i);
        put(p, size);
    }
}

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

// --- the tests ------------------------------------------------------------------------------

// What the card lost making the tree is what du says it takes.
static void used_is_what_the_card_lost(BYTE fmt) {
    card(fmt);
    uint64_t before = free_bytes();
    dir("/t");
    put("/t/a", 100);
    put("/t/B", cluster);                   // exactly a cluster; an 8.3 name, one slot on FAT
    put("/t/zero", 0);
    dir("/t/sub");
    put("/t/sub/c", cluster + 1);
    dir("/t/sub/deeper");
    put("/t/sub/deeper/x", 3 * cluster - 1);
    dir("/t/wide");
    wide("/t/wide", 600, 10);               // a directory several clusters long
    dir("/t/emptydir");
    uint64_t lost = before - free_bytes();
    uint64_t bytes, used;
    CHECK(sums("/t", &bytes, &used));
    CHECK_EQ(bytes, 100 + cluster + 0 + (cluster + 1) + (3 * cluster - 1) + 600 * 10);
    CHECK_EQ(used, lost);
    if (used != lost)
        fprintf(stderr, "  du says %llu, the card lost %llu (cluster %u)\n",
                (unsigned long long)used, (unsigned long long)lost, (unsigned)cluster);
    CHECK_HAS(" (605 files, 5 directories)\n");
    CHECK_EQ(failed_calls, 0);
    card_end();
}

TEST(du_used_is_what_the_card_lost) {
    used_is_what_the_card_lost(FM_EXFAT);
}

// exFAT: a directory keeps the clusters it grew to when its entries are deleted, and records
// them; du counts what is recorded (the card lost it all), not what the entries left would take.
TEST(du_counts_an_exfat_directorys_recorded_clusters) {
    card(FM_EXFAT);
    uint64_t before = free_bytes();
    dir("/t");
    dir("/t/shrunk");
    wide("/t/shrunk", 600, 0);              // several clusters of entries, no file data
    char p[300];
    for (int i = 0; i < 600; i++) {
        snprintf(p, sizeof(p), "/t/shrunk/a file with a long name %04d.txt", i);
        CHECK(f_unlink(p) == FR_OK);
    }
    uint64_t lost = before - free_bytes();
    CHECK(lost > 3 * (uint64_t)cluster);    // /t and the several of /t/shrunk
    uint64_t bytes, used;
    CHECK(sums("/t", &bytes, &used));
    CHECK_EQ(bytes, 0);
    CHECK_EQ(used, lost);
    if (used != lost)
        fprintf(stderr, "  du says %llu, the card lost %llu (cluster %u)\n",
                (unsigned long long)used, (unsigned long long)lost, (unsigned)cluster);
    card_end();
}

static void lines(BYTE fmt) {
    card(fmt);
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
    run("du /nosuch");
    CHECK_OUT("du: /nosuch: no such file\n");
    CHECK_EQ(failed_calls, 1);
    run("du -x");
    CHECK_OUT("usage: du [-s] [-b] [<path>...]\n");
    card_end();
}

TEST(du_lines_and_arguments) {
    lines(FM_EXFAT);
}

// A name whose path doesn't fit: said, counted as unreadable, the rest summed, the command fails.
static void too_long(BYTE fmt) {
    card(fmt);
    char p[400] = "/t";
    dir(p);
    put("/t/short", 10);
    for (int i = 0; i < 2; i++) {
        size_t len = strlen(p);
        p[len] = '/';
        memset(p + len + 1, 'a' + i, 100);
        p[len + 101] = '\0';
        dir(p);
    }
    size_t len = strlen(p);
    snprintf(p + len, sizeof(p) - len, "/%s", "a file name that is long enough to go past the path limit 256");
    put(p, 10);
    run("du -s -b /t");
    CHECK_HAS("a file name that is long enough to go past the path limit 256: path too long\n");
    CHECK_HAS("  /t (1 file, 3 directories, 1 unreadable)\n");
    CHECK_EQ(failed_calls, 1);
    card_end();
}

TEST(du_reports_what_it_cannot_read) {
    too_long(FM_EXFAT);
}

// More entries than a step, a slow client (nothing written without room: the stub checks),
// Ctrl-C with the total so far, and a card change.
static void big_and_stopped(BYTE fmt) {
    card(fmt);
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
    big_and_stopped(FM_EXFAT);
}

// Decision 25 (docs/design/ext4.md §12): a path with ':' or a control character is "invalid
// name", where FatFs read a drive in the ':' (FR_INVALID_DRIVE, its own words) and cut the path at
// the control character. The argument fails as a missing one does.
static void odd_names(BYTE fmt) {
    card(fmt);
    dir("/d");
    run("du a:b");
    CHECK_OUT("du: a:b: invalid name\n");
    CHECK_EQ(failed_calls, 1);
    run("du d\x01");
    CHECK_OUT("du: d\x01: invalid name\n");
    CHECK_EQ(failed_calls, 1);
    card_end();
}

TEST(du_a_colon_or_a_control_character_is_an_invalid_name) {
    odd_names(FM_EXFAT);
}

TEST_MAIN(
    fs_init(&fs_fat_backend);   // the helpers on the layer (files.c, samepath.c) reach FatFs
    RUN(du_used_is_what_the_card_lost);
    RUN(du_counts_an_exfat_directorys_recorded_clusters);
    RUN(du_lines_and_arguments);
    RUN(du_reports_what_it_cannot_read);
    RUN(du_big_slow_and_stopped);
    RUN(du_a_colon_or_a_control_character_is_an_invalid_name);
)
