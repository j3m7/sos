// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// rm and rm -r (src/files/rm.c, #675) over the tree walker (src/files/walk.c) on real FatFs: the
// host-compiled ff.c with the firmware's ffconf.h, over a RAM disk (tests/fsck_disk.c), FAT32 and
// exFAT. Deleting entries of a directory while it is being read (FatFs frees the slots in place,
// so the open DIR's position stays good), trees deeper than the walk keeps open, a directory
// bigger than one step, the refusals that delete nothing, entries that can't go (open, read-only,
// a path too long) keeping their parents, and Ctrl-C.

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ff.h"
#include "f_util.h"
#include "pico/stdlib.h"

#include "files/files.h"
#include "files/rm.h"
#include "files/sdcard.h"
#include "files/walk.h"
#include "core/log.h"
#include "fsck_disk.h"
#include "shell/shell.h"
#include "test.h"

// --- what rm needs around it ----------------------------------------------------------------

static uint64_t now;

uint64_t time_us_64(void) {
    return now += 100;
}

const char *FRESULT_str(FRESULT i) {
    static char buf[32];
    snprintf(buf, sizeof(buf), "FatFs error %d", (int)i);
    return buf;
}

bool sdcard_mount(shell_t *sh) { (void)sh; return true; }
bool sdcard_mounted(void) { return true; }
uint32_t sdcard_generation(void) { return 1; }

static char out[1 << 16];
static size_t out_len;

void shell_write(shell_t *s, const char *buf, size_t len) {
    (void)s;
    if (len > sizeof(out) - 1 - out_len)
        len = sizeof(out) - 1 - out_len;
    memcpy(out + out_len, buf, len);
    out[out_len += len] = '\0';
}

void shell_ewrite(shell_t *s, const char *buf, size_t len) {
    shell_write(s, buf, len);
}

static void vout(shell_t *sh, const char *fmt, va_list ap) {
    char buf[1024];
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    if (n > 0)
        shell_write(sh, buf, (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1);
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

int shell_write_space(shell_t *sh) {
    (void)sh;
    return 4096;
}

static char logged[512];
static int log_lines;

void log_msg(int priority, const char *fmt, ...) {
    (void)priority;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(logged, sizeof(logged), fmt, ap);
    va_end(ap);
    log_lines++;
}

static int steps;               // the last job's steps
static int cancel_at;           // the step that gets Ctrl-C (0: none)

void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) {
    for (steps = 1; step(sh, arg, cancel_at && steps == cancel_at); steps++)
        if (steps >= 1000000) {
            CHECK(!"the job never ended");
            return;
        }
}

// --- the shell ------------------------------------------------------------------------------

static const shell_io_t io_console = {.name = "console", .admin = true};
static const shell_io_t io_ssh = {.name = "ssh", .admin = false};
static shell_t sh;

static void run(const char *line) {
    char buf[512];
    char *argv[8];
    int argc = 0;
    snprintf(buf, sizeof(buf), "%s", line);
    for (char *w = strtok(buf, " "); w && argc < 7; w = strtok(NULL, " "))
        argv[argc++] = w;
    argv[argc] = NULL;
    out_len = 0;
    out[0] = '\0';
    failed_calls = 0;
    log_lines = 0;
    logged[0] = '\0';
    rm_commands[0].runv(&sh, argc, argv);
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

static fsck_disk_t *disk;

static void card(BYTE fmt) {
    disk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, fmt, 1, 0);
    CHECK(disk != NULL);
    CHECK(fsck_disk_mount(disk));
    memset(&sh, 0, sizeof(sh));
    sh.io = &io_console;
    strcpy(sh.cwd, "/");
    cancel_at = 0;
}

static void card_end(void) {
    fsck_disk_unmount();
    fsck_disk_free(disk);
}

static bool exists(const char *path) {
    FILINFO fi;
    return f_stat(path, &fi) == FR_OK;
}

static void put(const char *path) {
    CHECK(fsck_disk_put_file(path, 100, 1));
}

static void dir(const char *path) {
    CHECK(f_mkdir(path) == FR_OK);
}

// `n` files in `path`, named with a long prefix so each takes several directory slots.
static void wide(const char *path, int n) {
    char p[300];
    for (int i = 0; i < n; i++) {
        snprintf(p, sizeof(p), "%s/a file with a long name %04d.txt", path, i);
        put(p);
    }
}

// Files and directories under `path`, counted with the walker alone (no deleting).
static void count(const char *path, int *files, int *dirs) {
    static walk_t w;                        // static: zeroed, and off the C stack
    *files = *dirs = 0;
    CHECK(walk_start(&w, path));
    for (int guard = 0; guard < 1000000; guard++) {
        FILINFO fi;
        int err;
        walk_event_t e = walk_next(&w, &fi, &err);
        CHECK(e != WALK_ERROR);
        if (e == WALK_FILE)
            (*files)++;
        else if (e == WALK_ENTER)
            (*dirs)++;
        else if (e == WALK_END)
            break;
    }
    walk_stop(&w);
}

// A tree under /t: files before and after each subdirectory, `depth` levels down.
static void deep(int depth) {
    char p[256] = "/t";
    dir(p);
    for (int d = 0; d < depth; d++) {
        char f[300];
        snprintf(f, sizeof(f), "%s/before", p);
        put(f);
        size_t len = strlen(p);
        snprintf(p + len, sizeof(p) - len, "/d%d", d);
        dir(p);
        p[len] = '\0';
        snprintf(f, sizeof(f), "%s/zafter%d", p, d);
        put(f);
        wide(p, 3);
        snprintf(p + len, sizeof(p) - len, "/d%d", d);
    }
}

// --- the tests ------------------------------------------------------------------------------

static void walk_deeper_than_open(BYTE fmt) {
    card(fmt);
    deep(12);                               // 12 levels, WALK_OPEN 4: levels opened again
    int files, dirs;
    count("/t", &files, &dirs);
    CHECK_EQ(files, 12 * 5);
    CHECK_EQ(dirs, 13);
    count("/t/before", &files, &dirs);      // a file as the start
    CHECK_EQ(files, 1);
    CHECK_EQ(dirs, 0);
    count("/", &files, &dirs);
    CHECK_EQ(files, 12 * 5);
    CHECK_EQ(dirs, 14);                     // and the root
    card_end();
}

TEST(walk_visits_each_entry_once) {
    walk_deeper_than_open(FM_FAT32);
    walk_deeper_than_open(FM_EXFAT);
}

static void tree_deleted(BYTE fmt) {
    card(fmt);
    deep(12);
    dir("/t/empty");
    dir("/keep");
    put("/keep/f");
    run("rm -r /t");
    CHECK_OUT("rm: /t: 14 directories, 60 files deleted\n");
    CHECK_EQ(failed_calls, 0);
    CHECK(!exists("/t"));
    CHECK(exists("/keep/f"));
    CHECK_EQ(log_lines, 1);
    CHECK(strstr(logged, "rm -r: /t: 14 directories, 60 files deleted (from console)") != NULL);
    // Relative, with -v, a directory of one file.
    dir("/keep/one");
    put("/keep/one/x");
    strcpy(sh.cwd, "/keep");
    run("rm -rv one");
    CHECK_OUT("deleted /keep/one/x\ndeleted /keep/one/\nrm: one: 1 directory, 1 file deleted\n");
    CHECK(!exists("/keep/one") && exists("/keep/f"));
    card_end();
}

TEST(rm_r_deletes_a_tree) {
    tree_deleted(FM_FAT32);
    tree_deleted(FM_EXFAT);
}

// More entries than one step takes, several directory sectors, deleted while being read.
static void wide_deleted(BYTE fmt) {
    card(fmt);
    dir("/w");
    wide("/w", 600);
    dir("/w/sub");
    wide("/w/sub", 70);
    run("rm -r /w");
    CHECK_OUT("rm: /w: 2 directories, 670 files deleted\n");
    CHECK(steps > 10);
    CHECK(!exists("/w"));
    card_end();
}

TEST(rm_r_a_directory_bigger_than_a_step) {
    wide_deleted(FM_FAT32);
    wide_deleted(FM_EXFAT);
}

static void refusals(BYTE fmt) {
    card(fmt);
    deep(2);
    dir("/sys");
    put("/sys/f");
    dir("/var");
    dir("/var/mail");
    put("/var/mail/m");
    int files, dirs;
    count("/", &files, &dirs);
    run("rm -r /");
    CHECK_OUT("rm: /: is the current directory or above it\n");
    CHECK_EQ(failed_calls, 1);
    strcpy(sh.cwd, "/t/d0");
    run("rm -r /t");
    CHECK_OUT("rm: /t: is the current directory or above it\n");
    run("rm -r .");
    CHECK_OUT("rm: .: is the current directory or above it\n");
    strcpy(sh.cwd, "/");
    sh.io = &io_ssh;
    run("rm -r /sys");
    CHECK_OUT("rm: /sys: not allowed to change this path\n");
    run("rm -r /VAR.");
    CHECK_OUT("rm: /VAR.: not allowed to change this path\n");
    run("rm -r /var");
    CHECK_OUT("rm: /var: not allowed to change this path\n");
    CHECK_EQ(failed_calls, 1);
    CHECK_EQ(log_lines, 0);
    int files2, dirs2;
    count("/", &files2, &dirs2);
    CHECK_EQ(files2, files);                // nothing deleted
    CHECK_EQ(dirs2, dirs);
    run("rm -r /var/mail");                 // the rest of /var isn't protected
    CHECK_OUT("rm: /var/mail: 1 directory, 1 file deleted\n");
    run("rm -r /nosuch");
    CHECK_OUT("rm: /nosuch: no such file\n");
    run("rm -x /t");
    CHECK_OUT("usage: rm [-r [-v]] <path>\n");
    run("rm -r");
    CHECK_OUT("usage: rm [-r [-v]] <path>\n");
    run("rm -r /t /var");
    CHECK_OUT("usage: rm [-r [-v]] <path>\n");
    card_end();
}

TEST(rm_r_refusals_delete_nothing) {
    refusals(FM_FAT32);
    refusals(FM_EXFAT);
}

static void plain_rm(BYTE fmt) {
    card(fmt);
    dir("/d");
    put("/d/f");
    run("rm /d");
    CHECK_OUT("rm: /d: directory not empty (rm -r deletes it and what's in it)\n");
    CHECK_EQ(failed_calls, 1);
    run("rm /d/f");
    CHECK_OUT("");
    run("rm -r /d");                        // empty now: -r on an empty directory
    CHECK_OUT("rm: /d: 1 directory, 0 files deleted\n");
    put("/f");
    run("rm -r /f");                        // a file: plain rm
    CHECK_OUT("");
    CHECK(!exists("/f"));
    put("/ro");
    CHECK(f_chmod("/ro", AM_RDO, AM_RDO) == FR_OK);
    run("rm /ro");
    CHECK_OUT("rm: /ro: read-only\n");
    CHECK(exists("/ro"));
    card_end();
}

TEST(plain_rm_says_why) {
    plain_rm(FM_FAT32);
    plain_rm(FM_EXFAT);
}

// An open file and a read-only one mid-tree: reported, their parents kept, the rest deleted.
static void entries_that_stay(BYTE fmt) {
    card(fmt);
    deep(4);
    dir("/t/other");
    wide("/t/other", 5);
    FIL f;
    CHECK(f_open(&f, "/t/d0/d1/before", FA_READ) == FR_OK);
    CHECK(f_chmod("/t/d0/zafter1", AM_RDO, AM_RDO) == FR_OK);
    run("rm -r /t");
    CHECK_HAS("rm: /t/d0/d1/before: in use by another command\n");
    CHECK_HAS("rm: /t/d0/zafter1: read-only\n");
    CHECK_HAS("rm: /t: 3 directories, 23 files deleted, 5 left\n");
    CHECK(!strstr(out, "not empty"));       // a parent kept isn't an error of its own
    CHECK_EQ(failed_calls, 1);
    CHECK(exists("/t/d0/d1/before") && exists("/t/d0/zafter1"));
    CHECK(!exists("/t/d0/d1/d2") && !exists("/t/other") && !exists("/t/before"));
    int files, dirs;
    count("/t", &files, &dirs);
    CHECK_EQ(files, 2);
    CHECK_EQ(dirs, 3);                      // /t, /t/d0, /t/d0/d1
    f_close(&f);
    CHECK(f_chmod("/t/d0/zafter1", 0, AM_RDO) == FR_OK);
    run("rm -r /t");
    CHECK_OUT("rm: /t: 3 directories, 2 files deleted\n");
    CHECK(!exists("/t"));
    card_end();
}

TEST(rm_r_keeps_what_cannot_go_and_its_parents) {
    entries_that_stay(FM_FAT32);
    entries_that_stay(FM_EXFAT);
}

// A name whose path doesn't fit PATH_LEN: reported, kept with its parents.
static void too_long(BYTE fmt) {
    card(fmt);
    char p[400] = "/t";
    dir(p);
    put("/t/short");
    for (int i = 0; i < 2; i++) {           // "/t" + 2 × 101 characters
        size_t len = strlen(p);
        p[len] = '/';
        memset(p + len + 1, 'a' + i, 100);
        p[len + 101] = '\0';
        dir(p);
    }
    size_t len = strlen(p);
    snprintf(p + len, sizeof(p) - len, "/%s", "a file name that is long enough to go past the path limit 256");
    CHECK(strlen(p) >= WALK_PATH_LEN);
    put(p);
    run("rm -r /t");
    CHECK_HAS(": path too long\n");
    CHECK_HAS("a file name that is long enough to go past the path limit 256: path too long\n");
    CHECK_HAS("rm: /t: 0 directories, 1 file deleted, 4 left\n");
    CHECK_EQ(failed_calls, 1);
    CHECK(exists(p) && !exists("/t/short"));
    card_end();
}

TEST(rm_r_a_path_too_long_is_kept) {
    too_long(FM_FAT32);
    too_long(FM_EXFAT);
}

static void ctrl_c(BYTE fmt) {
    card(fmt);
    dir("/w");
    wide("/w", 300);
    cancel_at = 3;
    run("rm -r /w");
    CHECK_HAS("rm: /w: stopped (Ctrl-C): 0 directories, ");
    CHECK_EQ(failed_calls, 1);
    CHECK_EQ(log_lines, 1);
    CHECK(strstr(logged, "stopped: Ctrl-C") != NULL);
    int files, dirs;
    count("/w", &files, &dirs);
    CHECK(files > 0 && files < 300);        // what's deleted stays deleted, the rest is there
    CHECK_EQ(dirs, 1);
    cancel_at = 0;
    run("rm -r /w");                        // and a second run finishes it
    CHECK(!exists("/w"));
    card_end();
}

TEST(rm_r_stops_on_ctrl_c) {
    ctrl_c(FM_FAT32);
    ctrl_c(FM_EXFAT);
}

TEST_MAIN(
    RUN(walk_visits_each_entry_once);
    RUN(rm_r_deletes_a_tree);
    RUN(rm_r_a_directory_bigger_than_a_step);
    RUN(rm_r_refusals_delete_nothing);
    RUN(plain_rm_says_why);
    RUN(rm_r_keeps_what_cannot_go_and_its_parents);
    RUN(rm_r_a_path_too_long_is_kept);
    RUN(rm_r_stops_on_ctrl_c);
)
