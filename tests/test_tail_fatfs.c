// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `tail [-f] [<n>] <file>` (src/files/tail.c, #715) on real FatFs: the host-compiled ff.c with
// the firmware's ffconf.h (FF_FS_LOCK on), over an exFAT RAM disk (tests/fsck_disk.c).
// The last lines of a small and of a big file (only its end is read); -f printing what is
// appended, a truncated file started again, a file that's gone, a card that changed, a file
// another writer holds open (FR_LOCKED: tried again), and above all that -f never keeps the file
// open between polls: the log writer's append-open (FA_OPEN_APPEND) succeeds at every step.

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ff.h"
#include "f_util.h"
#include "pico/stdlib.h"

#include "files/files.h"
#include "files/sdcard.h"
#include "files/tail.h"
#include "fsck_disk.h"
#include "fs/fs_fat.h"
#include "shell/shell.h"
#include "test.h"

// --- what tail needs around it --------------------------------------------------------------

static uint64_t now;

uint64_t time_us_64(void) {
    return now;
}

const char *FRESULT_str(FRESULT i) {
    static char buf[32];
    snprintf(buf, sizeof(buf), "FatFs error %d", (int)i);
    return buf;
}

static uint32_t gen = 1;
static bool mounted = true;

bool sdcard_mount(shell_t *sh) { (void)sh; return true; }
bool sdcard_mounted(void) { return mounted; }
uint32_t sdcard_generation(void) { return gen; }
uint32_t sdcard_cluster_bytes(void) { return 512; }

static char out[1 << 16];
static size_t out_len;
static int room = 4096;         // what shell_write_space() says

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
    char buf[256];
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
    return room;
}

void log_msg(int priority, const char *fmt, ...) {
    (void)priority;
    (void)fmt;
}

// The job, stepped by the test: tail -f runs until Ctrl-C.
static shell_job_fn job;
static void *job_arg;
static shell_t sh;

void shell_job_ready(shell_t *s) { (void)s; }  // the main loop's sleep (#1079): none here

// The last wait a step asked for (wake-on-event.md §3.4): 0 for none. step() clears it.
static uint64_t waited_until;
void shell_job_wait_until(shell_t *s, uint64_t at_us) {
    (void)s;
    waited_until = at_us;
}

void shell_run_job(shell_t *s, shell_job_fn step, void *arg) {
    (void)s;
    job = step;
    job_arg = arg;
}

// One step, the clock moved on by `us` first. False once the job has ended.
static bool step(uint64_t us) {
    now += us;
    waited_until = 0;
    if (job && !job(&sh, job_arg, false))
        job = NULL;
    return job != NULL;
}

static void ctrl_c(void) {
    if (job)
        CHECK(!job(&sh, job_arg, true));
    job = NULL;
}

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
    job = NULL;
    tail_commands[0].runv(&sh, argc, argv);
}

static void clear(void) {
    out_len = 0;
    out[0] = '\0';
}

#define CHECK_OUT(expected) do {                                                            \
        CHECK(!strcmp(out, (expected)));                                                    \
        if (strcmp(out, (expected)))                                                        \
            fprintf(stderr, "  output: \"%s\"\n  wanted: \"%s\"\n", out, (expected));       \
    } while (0)

// --- the card -------------------------------------------------------------------------------

static fsck_disk_t *disk;

static void card(BYTE fmt) {
    disk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, fmt, 1, 0);
    CHECK(disk != NULL);
    CHECK(fsck_disk_mount(disk));
    memset(&sh, 0, sizeof(sh));
    strcpy(sh.cwd, "/");
    gen = 1;
    mounted = true;
    room = 4096;
    now = 1000000;
}

static void card_end(void) {
    ctrl_c();
    fsck_disk_unmount();
    fsck_disk_free(disk);
}

// Append text to a file as the log writer does: open to append, write, close.
static FRESULT append(const char *path, const char *text) {
    FIL f;
    FRESULT fr = f_open(&f, path, FA_WRITE | FA_OPEN_APPEND);
    if (fr != FR_OK)
        return fr;
    UINT bw;
    fr = f_write(&f, text, (UINT)strlen(text), &bw);
    FRESULT cr = f_close(&f);
    return fr != FR_OK ? fr : cr;
}

static void write_file(const char *path, const char *text) {
    FIL f;
    CHECK(f_open(&f, path, FA_WRITE | FA_CREATE_ALWAYS) == FR_OK);
    UINT bw;
    CHECK(f_write(&f, text, (UINT)strlen(text), &bw) == FR_OK);
    CHECK(f_close(&f) == FR_OK);
}

// "line 0001\n" ... for n lines.
static void numbered(const char *path, int n) {
    FIL f;
    CHECK(f_open(&f, path, FA_WRITE | FA_CREATE_ALWAYS) == FR_OK);
    for (int i = 1; i <= n; i++) {
        char l[24];
        UINT bw;
        snprintf(l, sizeof(l), "line %04d\n", i);
        CHECK(f_write(&f, l, 10, &bw) == FR_OK);
    }
    CHECK(f_close(&f) == FR_OK);
}

// --- the tests ------------------------------------------------------------------------------

static void last_lines(BYTE fmt) {
    card(fmt);
    write_file("/a.txt", "one\ntwo\nthree\n");
    run("tail /a.txt");
    while (step(0)) {}
    CHECK_OUT("one\ntwo\nthree\n");
    run("tail 2 /a.txt");
    while (step(0)) {}
    CHECK_OUT("two\nthree\n");
    write_file("/b.txt", "x\ny\nno newline");     // a last line without one counts
    run("tail 1 /b.txt");
    while (step(0)) {}
    CHECK_OUT("no newline");
    write_file("/e.txt", "");
    run("tail /e.txt");
    while (step(0)) {}
    CHECK_OUT("");
    CHECK(failed_calls == 0);
    // A big file: its end only, and never half a line at the front.
    numbered("/big.txt", 5000);                     // 50,000 bytes
    run("tail 3 /big.txt");
    while (step(0)) {}
    CHECK_OUT("line 4998\nline 4999\nline 5000\n");
    run("tail 999 /big.txt");                       // more lines than 4 KB holds: what it holds
    while (step(0)) {}
    CHECK(!strncmp(out, "line ", 5));
    CHECK(out_len % 10 == 0 && out_len <= TAIL_FILE_READ && out_len >= TAIL_FILE_READ - 10);
    CHECK(!strcmp(out + out_len - 10, "line 5000\n"));
    // A last line longer than the read, with no newline in it: its end, from a character's
    // start (#886). "a" and 2000 three-byte characters: the read starts at 1905, inside one.
    static char wide[1 + 2000 * 3 + 1] = "a";
    for (int i = 0; i < 2000; i++)
        memcpy(wide + 1 + 3 * i, "\xe4\xb8\xad", 3);
    write_file("/wide.txt", wide);
    run("tail /wide.txt");
    while (step(0)) {}
    CHECK_EQ(out_len, 6001 - 1906);
    CHECK((unsigned char)out[0] == 0xe4 && !memcmp(out, wide + 1906, out_len));
    card_end();
}

// #986: several files, each after a `==> <file> <==` header (a blank line between); one that
// can't be read is reported, the rest shown, and the command fails once. -f follows one file.
static void several_files(BYTE fmt) {
    card(fmt);
    write_file("/a.txt", "one\ntwo\nthree\n");
    write_file("/b.txt", "x\ny\n");
    run("tail 2 /a.txt /b.txt");
    while (step(0)) {}
    CHECK_OUT("==> /a.txt <==\ntwo\nthree\n\n==> /b.txt <==\nx\ny\n");
    CHECK(failed_calls == 0);
    run("tail 1 /none.txt /a.txt /none.txt /b.txt");
    while (step(0)) {}
    CHECK_OUT("tail: /none.txt: no such file\n==> /a.txt <==\nthree\n"
              "tail: /none.txt: no such file\n\n==> /b.txt <==\ny\n");
    CHECK(failed_calls == 1);
    run("tail /none.txt /none.txt");                 // none readable: failed, once
    while (step(0)) {}
    CHECK(!job && failed_calls == 1);
    CHECK_OUT("tail: /none.txt: no such file\ntail: /none.txt: no such file\n");
    run("tail -f /a.txt /b.txt");
    CHECK(strstr(out, "tail: -f follows one file") != NULL && !job && failed_calls == 1);
    run("tail 5 /a.txt");                           // a count, then one file: no header
    while (step(0)) {}
    CHECK_OUT("one\ntwo\nthree\n");
    card_end();
}

static void refusals(BYTE fmt) {
    card(fmt);
    run("tail /none.txt");
    CHECK(strstr(out, "tail: /none.txt: ") != NULL && failed_calls == 1 && !job);
    CHECK(f_mkdir("/d") == FR_OK);
    run("tail /d");
    CHECK(strstr(out, "is a directory") != NULL && failed_calls == 1);
    run("tail");
    CHECK(strstr(out, "usage: tail [-f]") != NULL && failed_calls == 1);
    run("tail 0 /x");
    CHECK(strstr(out, "usage:") != NULL);
    run("tail -f");
    CHECK(strstr(out, "usage:") != NULL);
    run("tail 5");                                  // a count without a file
    CHECK(strstr(out, "usage:") != NULL && !job);
    run("tail /");                                  // f_stat()'s answer for the root, kept
    CHECK_OUT("tail: /: invalid name\n");
    CHECK(failed_calls == 1 && !job);
    card_end();
}

// Decision 25 (docs/design/ext4.md §12): a path with ':' or a control character is "invalid
// name", where FatFs read a drive in the ':' (FR_INVALID_DRIVE, its own words) and cut the path at
// the control character (`tail a.txt<^A>` showed a.txt): refused now, as a missing file is.
static void odd_names(BYTE fmt) {
    card(fmt);
    write_file("/a.txt", "one\n");
    run("tail a:b");
    CHECK_OUT("tail: a:b: invalid name\n");
    CHECK(failed_calls == 1 && !job);
    run("tail -f a.txt\x01");
    CHECK_OUT("tail: a.txt\x01: invalid name\n");
    CHECK(failed_calls == 1 && !job);
    card_end();
}

static void follows(BYTE fmt) {
    card(fmt);
    write_file("/log.txt", "a\nb\n");
    run("tail -f 1 /log.txt");
    CHECK(step(0));
    CHECK_OUT("b\n");
    clear();
    // Between polls the file isn't open: the log writer's append-open works at every step.
    for (int i = 0; i < 6; i++) {
        char l[16];
        snprintf(l, sizeof(l), "c%d\n", i);
        CHECK(append("/log.txt", l) == FR_OK);
        CHECK(step(TAIL_POLL_US / 3));
    }
    CHECK(step(TAIL_POLL_US));
    CHECK_OUT("c0\nc1\nc2\nc3\nc4\nc5\n");
    // Nothing new: nothing printed, and no poll before its time. Each step says when the next
    // poll is, so the shell doesn't step it before then (wake-on-event.md §3.4).
    CHECK(waited_until == now + TAIL_POLL_US);      // polled just now, all of it out
    clear();
    CHECK(append("/log.txt", "d\n") == FR_OK);
    uint64_t due = waited_until;
    CHECK(step(TAIL_POLL_US / 10));
    CHECK_OUT("");
    CHECK(waited_until == due);                     // still the same poll's time
    CHECK(step(TAIL_POLL_US));
    CHECK_OUT("d\n");
    // Truncated (a rotation): said, then from the start.
    clear();
    write_file("/log.txt", "new\n");
    CHECK(step(TAIL_POLL_US));
    CHECK_OUT("tail: /log.txt: truncated\nnew\n");
    // A writer holding the file open: FR_LOCKED, tried again at the next poll.
    clear();
    FIL w;
    CHECK(f_open(&w, "/log.txt", FA_WRITE | FA_OPEN_APPEND) == FR_OK);
    UINT bw;
    CHECK(f_write(&w, "held\n", 5, &bw) == FR_OK);
    CHECK(f_sync(&w) == FR_OK);                     // the size is on the card
    CHECK(step(TAIL_POLL_US));
    CHECK_OUT("");
    CHECK(f_close(&w) == FR_OK);
    CHECK(step(TAIL_POLL_US));
    CHECK_OUT("held\n");
    CHECK(failed_calls == 0);
    // Ctrl-C ends it, and nothing is left open (the file can be deleted).
    ctrl_c();
    CHECK(f_unlink("/log.txt") == FR_OK);
    card_end();
}

static void follows_a_burst(BYTE fmt) {
    card(fmt);
    write_file("/g.txt", "");
    run("tail -f /g.txt");
    CHECK(step(0));
    numbered("/g.txt", 2000);                       // 20,000 bytes at once: TAIL_CHUNK a step
    CHECK(step(TAIL_POLL_US));
    int steps = 0;
    while (out_len < 20000 && steps++ < 20) {
        // The step before this one: more there, so no wait (or it read the last of it).
        CHECK(waited_until == 0 || out_len == 20000);
        CHECK(step(0));                             // no waiting while there's more
    }
    CHECK(out_len == 20000);
    CHECK(!strncmp(out, "line 0001\n", 10) && !strcmp(out + out_len - 10, "line 2000\n"));
    // A full terminal: it waits, and nothing is lost.
    clear();
    room = 0;
    CHECK(append("/g.txt", "more\n") == FR_OK);
    CHECK(step(TAIL_POLL_US));
    CHECK(step(TAIL_POLL_US));
    CHECK_OUT("");
    CHECK(waited_until == 0);                       // held for room: stepped every pass (phase 3)
    room = 4096;
    CHECK(step(0));
    CHECK_OUT("more\n");
    card_end();
}

static void ends_when_gone(BYTE fmt) {
    card(fmt);
    write_file("/x.txt", "x\n");
    run("tail -f /x.txt");
    CHECK(step(0));
    CHECK(f_unlink("/x.txt") == FR_OK);             // possible: tail -f doesn't hold it
    CHECK(!step(TAIL_POLL_US));
    CHECK(strstr(out, "tail: /x.txt: gone\n") != NULL && failed_calls == 1);
    write_file("/y.txt", "y\n");
    run("tail -f /y.txt");
    CHECK(step(0));
    gen = 2;                                        // the card pulled and one put back
    CHECK(!step(TAIL_POLL_US));
    CHECK(strstr(out, "tail: /y.txt: gone (the card changed)\n") != NULL);
    card_end();
}

static void each_format(void (*t)(BYTE)) {
    t(FM_EXFAT);
}

TEST_MAIN(
    fs_init(&fs_fat_backend);   // the helpers on the layer (files.c, samepath.c) reach FatFs
    each_format(last_lines);
    each_format(several_files);
    each_format(refusals);
    each_format(follows);
    each_format(follows_a_burst);
    each_format(ends_when_gone);
    each_format(odd_names);
)
