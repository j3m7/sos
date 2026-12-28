// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Readers of the log files as the commands hold them, through the file layer over its card in
// memory (src/fs/fs_mem.c), and over ext4 as test_logreaders_cmds_ext4 (tests/fs_mem_ext4.c):
// `cat` (src/files/files.c), waiting for room with the file open as a paused background `cat &`
// does, SFTP (src/ssh/sftp_fs.c) and a script's held file. None holds the writer off, each gets
// "the log file was rotated" after a rotation instead of reading on (the layer's rule for the
// log's files, src/fs/fs.c), and every way it ends closes its file (the card's count of open
// files, fs_mem_open_files()): the job ended by `kill` or the session's end (the shell steps it
// once with cancel), SFTP CLOSE (wolfSSH also closes every handle left at the session's end
// through the same call), a Lua script's held file (src/script/script_held.c): its release, its idle
// close, and the error that ends it. `tail -f` (src/files/tail.c, through the file layer) holds nothing between
// polls: a rotation never revokes it, and the poll after it finds the file gone, or written
// again, truncated.

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/logfile.h"
#include "core/logfile_fat.h"
#include "files/files.h"
#include "files/sdcard.h"
#include "fs/fs_mem.h"
#include "files/tail.h"
#include "shell/shell.h"
#include "ssh/sftp_fs.h"
#include "script/script_held.h"
#include "test.h"

// --- what the modules need around them --------------------------------------------------------

uint64_t time_us_64(void) {
    static uint64_t t;
    return t += 5000;               // a step (20 ms) reads a few chunks, not the file
}

bool sdcard_mount(shell_t *sh) { (void)sh; return true; }
bool sdcard_mounted(void) { return true; }
uint32_t sdcard_generation(void) { return 1; }

static char out[16384];
static size_t out_len;
static int space = 4096;        // shell_write_space(): 0 is a terminal not read (a paused job)
static int failures;

void shell_write(shell_t *sh, const char *buf, size_t len) {
    (void)sh;
    if (out_len + len >= sizeof(out))
        len = sizeof(out) - 1 - out_len;
    memcpy(out + out_len, buf, len);
    out_len += len;
    out[out_len] = '\0';
}
void shell_printf(shell_t *sh, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0)
        shell_write(sh, buf, (size_t)n);
}
void shell_job_failed(shell_t *sh) { (void)sh; failures++; }
void shell_ewrite(shell_t *sh, const char *buf, size_t len) { shell_write(sh, buf, len); }
void shell_eprintf(shell_t *sh, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0)
        shell_write(sh, buf, (size_t)n);
}
#define SHELL_PIPE_STUB_OWN_MESSAGES
#include "shell_pipe_stub.h"
int shell_write_space(shell_t *sh) { (void)sh; return space; }

// The job is kept, to be stepped by the test as the shell would.
static shell_job_fn job;
static void *job_arg;

void shell_job_ready(shell_t *s) { (void)s; }  // the main loop's sleep (#1079): none here
void shell_job_wait_until(shell_t *s, uint64_t at_us) { (void)s; (void)at_us; }   // its waits: none
void shell_job_wait_event(shell_t *sh, uint32_t on, uint64_t at_us) {
    (void)on;
    shell_job_wait_until(sh, at_us);
}

void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) {
    (void)sh;
    job = step;
    job_arg = arg;
}

static bool step(shell_t *sh, bool cancel) {
    if (!job)
        return false;
    if (!job(sh, job_arg, cancel))
        job = NULL;
    return job != NULL;
}

void log_msg(int priority, const char *fmt, ...) { (void)priority; (void)fmt; }

// --- the card -----------------------------------------------------------------------------------

static const shell_io_t io_ssh = {.name = "ssh", .console = false};
static shell_t sh;

static const char *const auth_log = LOGFILE_DIR "/auth.log";

// Files open on the card: the readers' (the writer opens and closes within a call).
static unsigned readers(void) {
    return fs_mem_open_files();
}

static void start(void) {
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    static char text[20000];                    // more than a step and a terminal take
    for (size_t i = 0; i < sizeof(text) - 1; i++)
        text[i] = (i % 64 == 63) ? '\n' : (char)('a' + i % 26);
    CHECK_EQ(fs_mem_put(auth_log, text, sizeof(text) - 1), FS_OK);
    memset(&sh, 0, sizeof(sh));
    sh.io = &io_ssh;
    strcpy(sh.cwd, "/");
    out_len = 0;
    out[0] = '\0';
    failures = 0;
    space = 4096;
    job = NULL;
}

static void finish(void) {
    CHECK_EQ(readers(), 0);
}

static void rotate(void) {
    const char *why = NULL;
    CHECK(logfile_fat_rotate_file(auth_log, &why));
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_SYSTEM, LOGFILE_DIR "/auth.log.1", &st), FS_OK);
}

// `cat auth.log &` with nobody reading its output: it waits with the file open. The rotation goes
// ahead; at `fg` (room again) it says the file was rotated and ends.
static void cat_paused_across_a_rotation(void) {
    start();
    files_cat(&sh, "cat", auth_log);
    CHECK(step(&sh, false));                    // some of it
    space = 0;                                  // paused: its output not shown
    CHECK(step(&sh, false));
    CHECK_EQ(readers(), 1);
    rotate();                                   // goes ahead: the reader is revoked
    CHECK_EQ(readers(), 1);                     // its file open until cat closes it
    space = 4096;                               // fg
    for (int i = 0; i < 100 && step(&sh, false); i++)
        ;
    CHECK(job == NULL);
    CHECK_EQ(readers(), 0);
    CHECK(strstr(out, "cat: the file was changed or removed meanwhile: open it again") != NULL);
    CHECK_EQ(failures, 1);
    finish();
}

// `kill %1`, or the session's end: the shell steps the job once with cancel. It closes the file.
static void cat_killed(void) {
    start();
    files_cat(&sh, "cat", auth_log);
    space = 0;
    CHECK(step(&sh, false));
    CHECK_EQ(readers(), 1);
    CHECK(!step(&sh, true));
    CHECK_EQ(readers(), 0);
    rotate();
    finish();
}

// An SFTP read handle (a get, or a client that never closes): after a rotation, READ
// fails; CLOSE (also wolfSSH's at the session's end) closes the file.
static void sftp_handle(void) {
    start();
    int fd = sftp_fs_open(auth_log, SFTP_FS_READ);
    CHECK(fd >= 0);
    CHECK_EQ(readers(), 1);
    unsigned char buf[512];
    unsigned int off[2] = {0, 0};
    CHECK_EQ(sftp_fs_pread(fd, buf, sizeof(buf), off), (int)sizeof(buf));
    rotate();
    off[0] = 512;
    CHECK(sftp_fs_pread(fd, buf, sizeof(buf), off) < 0);
    CHECK(sftp_fs_close(fd) == 0);
    CHECK_EQ(readers(), 0);
    fd = sftp_fs_open(LOGFILE_DIR "/auth.log.1", SFTP_FS_READ);  // closed before any rotation
    CHECK(fd >= 0);
    CHECK_EQ(readers(), 1);
    CHECK_EQ(sftp_fs_pread(fd, buf, sizeof(buf), off), (int)sizeof(buf));
    CHECK(sftp_fs_close(fd) == 0);
    finish();
}

// A script reading a log file in chunks (sos.copy): held open between requests. A
// rotation ends the read with the error, and the handle is let go; the idle close and the
// release (the script's end) close it too.
static void lua_held_file(void) {
    start();
    static script_held_t h;
    memset(&h, 0, sizeof(h));
    unsigned char buf[512];
    size_t got;
    CHECK_EQ(script_held_read(&h, auth_log, 0, 1, 0, buf, sizeof(buf), &got), FS_OK);
    CHECK(h.open);
    CHECK_EQ(readers(), 1);
    script_held_idle(&h, SCRIPT_HELD_IDLE_US);                    // unused: closed
    CHECK(!h.open);
    CHECK_EQ(readers(), 0);
    CHECK_EQ(script_held_read(&h, auth_log, 512, 1, 0, buf, sizeof(buf), &got), FS_OK);
    CHECK_EQ(readers(), 1);
    rotate();
    CHECK_EQ(script_held_read(&h, auth_log, 1024, 1, 0, buf, sizeof(buf), &got), FS_REVOKED);
    CHECK(!h.open);
    CHECK_EQ(script_held_read(&h, LOGFILE_DIR "/auth.log.1", 0, 1, 0, buf, sizeof(buf), &got),
             FS_OK);
    CHECK_EQ(readers(), 1);
    script_held_release(&h);                                   // the script's end
    finish();
}

// `tail -f 1 auth.log` as the shell runs it.
static void tail_follow(void) {
    static char w0[] = "tail", w1[] = "-f", w2[] = "1", w3[64];
    snprintf(w3, sizeof(w3), "%s", auth_log);
    char *argv[] = {w0, w1, w2, w3, NULL};
    tail_commands[0].runv(&sh, 4, argv);
}

// Polls until the job ends or `n` steps (a poll every TAIL_POLL_US; the clock moves 5 ms a call).
static void tail_steps(int n) {
    for (int i = 0; i < n && step(&sh, false); i++)
        CHECK_EQ(readers(), 0);           // never held between polls
}

// The log rotated under `tail -f`: the writer's rename goes ahead (nothing held, nothing revoked)
// and the next poll finds the file gone: said, and the command ends failed, as before the layer.
static void tail_across_a_rotation(void) {
    start();
    tail_follow();
    CHECK(job != NULL);
    tail_steps(10);
    CHECK_EQ(readers(), 0);
    out_len = 0;
    out[0] = '\0';
    rotate();
    tail_steps(1000);
    CHECK(job == NULL);
    CHECK(strstr(out, "tail: " LOGFILE_DIR "/auth.log: gone\n") != NULL);
    CHECK(strstr(out, "rotated") == NULL);
    CHECK_EQ(failures, 1);
    finish();
}

// Written again after the rotation, as the log writer does (open to append, write, close): the
// file is shorter than what was read, so `tail -f` says it was truncated and reads it from the
// start.
static void tail_across_a_rotation_written_again(void) {
    start();
    tail_follow();
    CHECK(job != NULL);
    tail_steps(10);
    out_len = 0;
    out[0] = '\0';
    rotate();
    const char *why = NULL;
    CHECK(logfile_fat_append(auth_log, "after\n", 6, &why));   // as the writer appends
    tail_steps(200);
    CHECK(job != NULL);                     // following on
    CHECK(!strcmp(out, "tail: " LOGFILE_DIR "/auth.log: truncated\nafter\n"));
    CHECK(!step(&sh, true));                // Ctrl-C
    CHECK_EQ(failures, 0);
    finish();
}

TEST(tail_f_finds_a_rotated_log_gone) {
    tail_across_a_rotation();
}

TEST(tail_f_starts_a_rotated_log_again_once_written) {
    tail_across_a_rotation_written_again();
}

TEST(a_paused_cat_across_a_rotation_says_so_at_fg) {
    cat_paused_across_a_rotation();
}

TEST(a_killed_cat_closes_its_file) {
    cat_killed();
}

TEST(an_sftp_handle_is_ended_by_a_rotation_and_freed_by_close) {
    sftp_handle();
}

TEST(a_scripts_held_file_ends_at_a_rotation_and_is_closed) {
    lua_held_file();
}

TEST_MAIN(
    RUN(a_paused_cat_across_a_rotation_says_so_at_fg);
    RUN(a_killed_cat_closes_its_file);
    RUN(an_sftp_handle_is_ended_by_a_rotation_and_freed_by_close);
    RUN(a_scripts_held_file_ends_at_a_rotation_and_is_closed);
    RUN(tail_f_finds_a_rotated_log_gone);
    RUN(tail_f_starts_a_rotated_log_again_once_written);
)
