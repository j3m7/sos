// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `tail [-f] [<n>] <file>` (src/files/tail.c, #715) through the file layer over its card in
// memory (src/fs/fs_mem.c), and over ext4 as test_tail_ext4 (tests/fs_mem_ext4.c).
// The last lines of a small and of a big file (only its end is read); -f printing what is
// appended, a truncated file started again, a file that's gone, a card that changed, a file
// another writer holds open (the layer's FS_BUSY: tried again), and above all that -f never keeps
// the file open between polls: the log writer's append-open succeeds at every step.

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/stdlib.h"

#include "files/files.h"
#include "files/sdcard.h"
#include "files/tail.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "shell/shell.h"
#include "test.h"

// --- what tail needs around it --------------------------------------------------------------

static uint64_t now;

uint64_t time_us_64(void) {
    return now;
}

bool sdcard_mount(shell_t *sh) { (void)sh; return true; }
bool sdcard_mounted(void) { return true; }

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
static bool failed_cut;                     // the last one: before its output's end

void shell_job_failed(shell_t *s) {
    failed_calls++;
    failed_cut = !s->job.whole;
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

static void card(void) {
    fs_mem_reset();
    fs_mem_set_capacity(16u << 20);
    fs_mem_set_time(1798329600);            // 2026-12-27 00:00 UTC
    fs_init(&fs_mem_backend);
    memset(&sh, 0, sizeof(sh));
    strcpy(sh.cwd, "/");
    room = 4096;
    now = 1000000;
}

static void card_end(void) {
    ctrl_c();
    CHECK_EQ(fs_mem_open_files(), 0);       // tail holds nothing once it has ended
}

// Append text to a file as the log writer does: open to append, write, close.
static fs_err_t append(const char *path, const char *text) {
    fs_file_t f;
    fs_err_t err = fs_open(&f, &FS_SYSTEM, path, FS_O_WRITE | FS_O_APPEND);
    if (err != FS_OK)
        return err;
    size_t put;
    err = fs_write(&f, text, strlen(text), &put);
    fs_err_t cerr = fs_close(&f);
    return err != FS_OK ? err : cerr;
}

static void write_file(const char *path, const char *text) {
    CHECK_EQ(fs_mem_put(path, text, strlen(text)), FS_OK);
}

// "line 0001\n" ... for n lines.
static void numbered(const char *path, int n) {
    static char buf[10 * 9999 + 1];
    CHECK(n <= 9999);
    for (int i = 1; i <= n; i++)
        snprintf(buf + 10 * (i - 1), 11, "line %04u\n", (unsigned)i);
    CHECK_EQ(fs_mem_put(path, buf, (size_t)n * 10), FS_OK);
}

// --- the tests ------------------------------------------------------------------------------

static void last_lines(void) {
    card();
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
static void several_files(void) {
    card();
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
    CHECK(!failed_cut);
    fs_mem_fail_from(FS_MEM_READ, 1, FS_CORRUPT);    // one that is there and can't be read
    run("tail /a.txt");
    while (step(0)) {}
    CHECK(failed_calls == 1 && failed_cut);
    fs_mem_fail_from(FS_MEM_READ, 0, FS_OK);
    run("tail -f /a.txt /b.txt");
    CHECK(strstr(out, "tail: -f follows one file") != NULL && !job && failed_calls == 1);
    static const char *const two[] = {"tail -n 2 /a.txt", "tail -n2 /a.txt", "tail -2 /a.txt",
                                      "tail /a.txt -n 2", "tail 2 /a.txt"};
    for (size_t i = 0; i < sizeof(two) / sizeof(two[0]); i++) {
        run(two[i]);
        while (step(0)) {}
        CHECK_OUT("two\nthree\n");
    }
    run("tail -n 0 /a.txt");
    while (step(0)) {}
    CHECK_OUT("");
    run("tail -n 1 5 /a.txt");                      // after -n, 5 is a file
    while (step(0)) {}
    CHECK(strstr(out, "tail: 5: no such file") != NULL && strstr(out, "three\n") != NULL);
    run("tail -- 5");
    CHECK_OUT("tail: 5: no such file\n");
    run("tail -q 5 /a.txt");
    CHECK(strstr(out, "tail: -q: unknown option\nusage: tail") == out && !job && failed_calls == 1);
    run("tail -n x /a.txt");
    CHECK(strstr(out, "tail: x: not a number from 0 to 999999\nusage:") == out && !job);
    run("tail 5 /a.txt");                           // a count, then one file: no header
    while (step(0)) {}
    CHECK_OUT("one\ntwo\nthree\n");
    card_end();
}

// -c, and +n: read a piece a step, however long.
static void bytes_and_from(void) {
    card();
    write_file("/a.txt", "one\ntwo\nthree\n");
    write_file("/b.txt", "x\ny\n");
    static const char *const rows[][2] = {
        {"tail -c 5 /a.txt", "hree\n"}, {"tail -c 0 /a.txt", ""}, {"tail -c 99 /a.txt", "one\ntwo\nthree\n"},
        {"tail -c +5 /a.txt", "two\nthree\n"}, {"tail -c +99 /a.txt", ""}, {"tail -c +0 /b.txt", "x\ny\n"},
        {"tail -n +2 /a.txt", "two\nthree\n"}, {"tail -n +1 /b.txt", "x\ny\n"}, {"tail -n +0 /b.txt", "x\ny\n"},
        {"tail -n +9 /a.txt", ""},
        {"tail -n +2 /a.txt /b.txt", "==> /a.txt <==\ntwo\nthree\n\n==> /b.txt <==\ny\n"},
        {"tail -c 2 /a.txt /b.txt", "==> /a.txt <==\ne\n\n==> /b.txt <==\ny\n"},
    };
    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        run(rows[i][0]);
        while (step(0)) {}
        CHECK_OUT(rows[i][1]);
        CHECK(!failed_calls);
    }
    static char big[20001];                         // more than one piece
    for (size_t i = 0; i < sizeof(big) - 1; i++)
        big[i] = i % 10 == 9 ? '\n' : (char)('a' + i / 10 % 26);
    write_file("/big", big);
    run("tail -n +101 /big");
    while (step(0)) {}
    CHECK(!strcmp(out, big + 1000));
    run("tail -c 15000 /big");
    while (step(0)) {}
    CHECK(!strcmp(out, big + 5000));
    fs_mem_fail_from(FS_MEM_READ, 3, FS_CORRUPT);
    run("tail -n +1 /big");
    while (step(0)) {}
    CHECK(failed_calls == 1 && strstr(out, "tail: /big: ") != NULL);
    fs_mem_fail_from(FS_MEM_READ, 0, FS_OK);
    run("tail -f -n +4 /b.txt");                    // the lines before it may still be to come
    CHECK(step(0) && step(0));
    CHECK_OUT("");
    write_file("/b.txt", "x\ny\nz\nw\n");
    CHECK(step(TAIL_POLL_US) && step(0));
    CHECK_OUT("w\n");
    ctrl_c();
    run("tail -f -c +10 /b.txt");
    CHECK(step(0) && step(0));
    write_file("/b.txt", "x\ny\nz\nw\n1234\n");
    CHECK(step(TAIL_POLL_US) && step(0));
    CHECK_OUT("234\n");
    ctrl_c();
    card_end();
}

// After a truncation all of the file is new: nothing of it is skipped, and it is followed as before.
static void truncated_while_skipping(void) {
    card();
    static const char *const lines[] = {"tail -f -c +100 /t.txt", "tail -f -n +10 /t.txt", "tail -f -c +1 /t.txt"};
    for (size_t i = 0; i < 3; i++) {
        write_file("/t.txt", "one\ntwo\nthree\n");
        run(lines[i]);
        CHECK(step(0) && step(0) && step(0));
        out_len = 0;
        out[0] = '\0';
        write_file("/t.txt", "ab\n");
        CHECK(step(TAIL_POLL_US) && step(0));
        CHECK_OUT("tail: /t.txt: truncated\nab\n");
        ctrl_c();
    }
    card_end();
}

static void refusals(void) {
    card();
    run("tail /none.txt");
    CHECK(strstr(out, "tail: /none.txt: ") != NULL && failed_calls == 1 && !job);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/d"), FS_OK);
    run("tail /d");
    CHECK(strstr(out, "is a directory") != NULL && failed_calls == 1);
    write_file("/n", "one\n");
    run("tail /n/");                                // as tail: 'n/': Not a directory
    CHECK_OUT("tail: /n/: not a directory\n");
    run("tail");
    CHECK(strstr(out, "usage: tail [-f]") != NULL && failed_calls == 1);
    run("tail 0 /x");
    CHECK(strstr(out, "usage:") != NULL);
    run("tail -f");
    CHECK(strstr(out, "usage:") != NULL);
    run("tail 5");                                  // a count without a file
    CHECK(strstr(out, "usage:") != NULL && !job);
    run("tail /");                                  // FatFs's answer for the root, kept
    CHECK_OUT("tail: /: invalid name\n");
    CHECK(failed_calls == 1 && !job);
    card_end();
}

// ':' and control characters are a name's bytes (#1426): `tail a.txt<^A>` isn't a.txt, to which
// FatFs cut it.
static void odd_names(void) {
    card();
    write_file("/a.txt", "one\n");
    write_file("/a:b", "two\n");
    run("tail a:b");
    while (step(0)) {}
    CHECK_OUT("two\n");
    run("tail a.txt\x01");
    CHECK_OUT("tail: a.txt?: no such file\n");
    CHECK(failed_calls == 1 && !job);
    card_end();
}

static void follows(void) {
    card();
    write_file("/log.txt", "a\nb\n");
    run("tail -f 1 /log.txt");
    CHECK(step(0));
    CHECK_OUT("b\n");
    clear();
    // Between polls the file isn't open: the log writer's append-open works at every step.
    for (int i = 0; i < 6; i++) {
        char l[16];
        snprintf(l, sizeof(l), "c%d\n", i);
        CHECK(append("/log.txt", l) == FS_OK);
        CHECK(step(TAIL_POLL_US / 3));
    }
    CHECK(step(TAIL_POLL_US));
    CHECK_OUT("c0\nc1\nc2\nc3\nc4\nc5\n");
    // Nothing new: nothing printed, and no poll before its time. Each step says when the next
    // poll is, so the shell doesn't step it before then (wake-on-event.md §3.4).
    CHECK(waited_until == now + TAIL_POLL_US);      // polled just now, all of it out
    clear();
    CHECK(append("/log.txt", "d\n") == FS_OK);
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
    // A writer holding the file open: the layer's FS_BUSY to the reader, tried again at the
    // next poll.
    clear();
    fs_file_t w;
    CHECK_EQ(fs_open(&w, &FS_SYSTEM, "/log.txt", FS_O_WRITE | FS_O_APPEND), FS_OK);
    size_t bw;
    CHECK_EQ(fs_write(&w, "held\n", 5, &bw), FS_OK);
    CHECK_EQ(fs_sync(&w), FS_OK);                   // the size is on the card
    CHECK(step(TAIL_POLL_US));
    CHECK_OUT("");
    CHECK(job != NULL && failed_calls == 0);        // still following
    CHECK_EQ(fs_close(&w), FS_OK);
    CHECK(step(TAIL_POLL_US));
    CHECK_OUT("held\n");
    CHECK(failed_calls == 0);
    // Ctrl-C ends it, and nothing is left open (the file can be deleted).
    ctrl_c();
    CHECK_EQ(fs_mem_open_files(), 0);
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/log.txt"), FS_OK);
    card_end();
}

static void follows_a_burst(void) {
    card();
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
    CHECK(append("/g.txt", "more\n") == FS_OK);
    CHECK(step(TAIL_POLL_US));
    CHECK(step(TAIL_POLL_US));
    CHECK_OUT("");
    CHECK(waited_until == 0);                       // held for room: stepped every pass (phase 3)
    room = 4096;
    CHECK(step(0));
    CHECK_OUT("more\n");
    card_end();
}

static void ends_when_gone(void) {
    card();
    write_file("/x.txt", "x\n");
    run("tail -f /x.txt");
    CHECK(step(0));
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/x.txt"), FS_OK);  // possible: tail -f doesn't hold it
    CHECK(!step(TAIL_POLL_US));
    CHECK(strstr(out, "tail: /x.txt: gone\n") != NULL && failed_calls == 1);
    write_file("/y.txt", "y\n");
    run("tail -f /y.txt");
    CHECK(step(0));
    fs_mem_card_change(true);                       // the card pulled and one put back
    CHECK(!step(TAIL_POLL_US));
    CHECK(strstr(out, "tail: /y.txt: gone (the card changed)\n") != NULL);
    card_end();
}

TEST_MAIN(
    last_lines();
    several_files();
    bytes_and_from();
    truncated_while_skipping();
    refusals();
    follows();
    follows_a_burst();
    ends_when_gone();
    odd_names();
)
