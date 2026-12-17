// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Readers of the log files (src/fs/fat/logreaders.c) as the commands hold them, over real FatFs
// with its calls wrapped as in the firmware: `cat` (src/files/files.c), waiting for room with the
// file open as a paused background `cat &` does, SFTP (src/ssh/sftp_fs.c) and a script's held
// file. None holds the writer off (its slot goes back when the writer needs the file), each gets
// "the log file was rotated" after a rotation instead of reading on, and every way it ends gives
// its place back: the job ended by `kill` or the session's end (the shell steps it once with
// cancel), SFTP CLOSE (wolfSSH also closes every handle left at the session's end through the
// same call), a Lua script's held file (src/lua/lua_held.c): its release, its idle close, and the
// error that ends it. `tail -f` (src/files/tail.c, through the file layer) holds nothing between
// polls: a rotation never revokes it, and the poll after it finds the file gone, or written
// again, truncated.

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ff.h"
#include "f_util.h"
#include "pico/stdlib.h"

#include "core/logfile.h"
#include "core/logfile_fat.h"
#include "files/files.h"
#include "fs/fat/logreaders.h"
#include "fs/fat/fresult.h"
#include "files/sdcard.h"
#include "files/tail.h"
#include "shell/shell.h"
#include "ssh/sftp_fs.h"
#include "lua/lua_held.h"
#include "fsck_disk.h"
#include "fs/fs_fat.h"
#include "test.h"

// --- what the modules need around them --------------------------------------------------------

uint64_t time_us_64(void) {
    static uint64_t t;
    return t += 5000;               // a step (20 ms) reads a few chunks, not the file
}

const char *FRESULT_str(FRESULT i) {
    (void)i;
    return "error";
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

#define SECTORS (1u << 18)      // 128 MB

static const shell_io_t io_ssh = {.name = "ssh", .console = false};
static shell_t sh;
static fsck_disk_t *disk;

static const char *const auth_log = LOGFILE_DIR "/auth.log";

static void start(BYTE fmt) {
    disk = fsck_disk_format(SECTORS, fmt, 1, 0);
    CHECK(disk != NULL);
    CHECK(fsck_disk_mount(disk));
    CHECK(f_mkdir("/sys") == FR_OK);
    CHECK(f_mkdir(LOGFILE_DIR) == FR_OK);
    static char text[20000];                    // more than a step and a terminal take
    for (size_t i = 0; i < sizeof(text) - 1; i++)
        text[i] = (i % 64 == 63) ? '\n' : (char)('a' + i % 26);
    FIL f;
    UINT w;
    CHECK(f_open(&f, auth_log, FA_CREATE_ALWAYS | FA_WRITE) == FR_OK);
    CHECK(f_write(&f, text, sizeof(text) - 1, &w) == FR_OK);
    CHECK(f_close(&f) == FR_OK);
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
    CHECK_EQ(logreaders_count(), 0);
    fsck_disk_unmount();
    fsck_disk_free(disk);
}

static void rotate(void) {
    const char *why = NULL;
    CHECK(logfile_fat_rotate_file(auth_log, &why));
    FILINFO fi;
    CHECK(f_stat(LOGFILE_DIR "/auth.log.1", &fi) == FR_OK);
}

// `cat auth.log &` with nobody reading its output: it waits with the file open. The rotation goes
// ahead; at `fg` (room again) it says the file was rotated and ends.
static void cat_paused_across_a_rotation(BYTE fmt) {
    start(fmt);
    files_cat(&sh, "cat", auth_log);
    CHECK(step(&sh, false));                    // some of it
    space = 0;                                  // paused: its output not shown
    CHECK(step(&sh, false));
    CHECK_EQ(logreaders_count(), 1);
    rotate();
    CHECK_EQ(logreaders_count(), 0);            // revoked
    space = 4096;                               // fg
    for (int i = 0; i < 100 && step(&sh, false); i++)
        ;
    CHECK(job == NULL);
    CHECK(strstr(out, "cat: the log file was rotated: open it again") != NULL);
    CHECK_EQ(failures, 1);
    finish();
}

// `kill %1`, or the session's end: the shell steps the job once with cancel. It closes the file.
static void cat_killed(BYTE fmt) {
    start(fmt);
    files_cat(&sh, "cat", auth_log);
    space = 0;
    CHECK(step(&sh, false));
    CHECK_EQ(logreaders_count(), 1);
    CHECK(!step(&sh, true));
    CHECK_EQ(logreaders_count(), 0);
    rotate();
    finish();
}

// An SFTP read handle (a get, or a client that never closes): after a rotation, READ
// fails; CLOSE (also wolfSSH's at the session's end) gives the place back.
static void sftp_handle(BYTE fmt) {
    start(fmt);
    int fd = sftp_fs_open(auth_log, FA_READ);
    CHECK(fd >= 0);
    CHECK_EQ(logreaders_count(), 1);
    unsigned char buf[512];
    unsigned int off[2] = {0, 0};
    CHECK_EQ(sftp_fs_pread(fd, buf, sizeof(buf), off), (int)sizeof(buf));
    rotate();
    off[0] = 512;
    CHECK(sftp_fs_pread(fd, buf, sizeof(buf), off) < 0);
    CHECK(sftp_fs_close(fd) == 0);
    CHECK_EQ(logreaders_count(), 0);
    fd = sftp_fs_open(LOGFILE_DIR "/auth.log.1", FA_READ);  // closed before any rotation
    CHECK(fd >= 0);
    CHECK_EQ(logreaders_count(), 1);
    CHECK_EQ(sftp_fs_pread(fd, buf, sizeof(buf), off), (int)sizeof(buf));
    CHECK(sftp_fs_close(fd) == 0);
    finish();
}

// A script reading a log file in chunks (sos.read): held open between requests. A
// rotation ends the read with the error, and the handle is let go; the idle close and the
// release (the script's end) give the place back too.
static void lua_held_file(BYTE fmt) {
    start(fmt);
    static lua_held_t h;
    memset(&h, 0, sizeof(h));
    unsigned char buf[512];
    size_t got;
    CHECK_EQ(lua_held_read(&h, auth_log, 0, 1, 0, buf, sizeof(buf), &got), FS_OK);
    CHECK(h.open);
    CHECK_EQ(logreaders_count(), 1);
    lua_held_idle(&h, LUA_HELD_IDLE_US);                    // unused: closed
    CHECK(!h.open);
    CHECK_EQ(logreaders_count(), 0);
    CHECK_EQ(lua_held_read(&h, auth_log, 512, 1, 0, buf, sizeof(buf), &got), FS_OK);
    CHECK_EQ(logreaders_count(), 1);
    rotate();
    CHECK_EQ(lua_held_read(&h, auth_log, 1024, 1, 0, buf, sizeof(buf), &got), FS_REVOKED);
    CHECK(!h.open);
    CHECK_EQ(lua_held_read(&h, LOGFILE_DIR "/auth.log.1", 0, 1, 0, buf, sizeof(buf), &got),
             FS_OK);
    CHECK_EQ(logreaders_count(), 1);
    lua_held_release(&h);                                   // the script's end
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
        CHECK_EQ(logreaders_count(), 0);    // never held between polls
}

// The log rotated under `tail -f`: the writer's rename goes ahead (nothing held, nothing revoked)
// and the next poll finds the file gone: said, and the command ends failed, as before the layer.
static void tail_across_a_rotation(BYTE fmt) {
    start(fmt);
    tail_follow();
    CHECK(job != NULL);
    tail_steps(10);
    CHECK_EQ(logreaders_count(), 0);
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
static void tail_across_a_rotation_written_again(BYTE fmt) {
    start(fmt);
    tail_follow();
    CHECK(job != NULL);
    tail_steps(10);
    out_len = 0;
    out[0] = '\0';
    rotate();
    FIL f;
    UINT w;
    CHECK(f_open(&f, auth_log, FA_OPEN_APPEND | FA_WRITE) == FR_OK);
    CHECK(f_write(&f, "after\n", 6, &w) == FR_OK && w == 6);
    CHECK(f_close(&f) == FR_OK);
    tail_steps(200);
    CHECK(job != NULL);                     // following on
    CHECK(!strcmp(out, "tail: " LOGFILE_DIR "/auth.log: truncated\nafter\n"));
    CHECK(!step(&sh, true));                // Ctrl-C
    CHECK_EQ(failures, 0);
    finish();
}

TEST(tail_f_finds_a_rotated_log_gone) {
    tail_across_a_rotation(FM_EXFAT);
}

TEST(tail_f_starts_a_rotated_log_again_once_written) {
    tail_across_a_rotation_written_again(FM_EXFAT);
}

TEST(a_paused_cat_across_a_rotation_says_so_at_fg) {
    cat_paused_across_a_rotation(FM_EXFAT);
}

TEST(a_killed_cat_gives_its_place_back) {
    cat_killed(FM_EXFAT);
}

TEST(an_sftp_handle_is_ended_by_a_rotation_and_freed_by_close) {
    sftp_handle(FM_EXFAT);
}

TEST(a_scripts_held_file_ends_at_a_rotation_and_gives_its_place_back) {
    lua_held_file(FM_EXFAT);
}

TEST_MAIN(
    fs_init(&fs_fat_backend);   // the helpers on the layer (files.c, samepath.c) reach FatFs
    RUN(a_paused_cat_across_a_rotation_says_so_at_fg);
    RUN(a_killed_cat_gives_its_place_back);
    RUN(an_sftp_handle_is_ended_by_a_rotation_and_freed_by_close);
    RUN(a_scripts_held_file_ends_at_a_rotation_and_gives_its_place_back);
    RUN(tail_f_finds_a_rotated_log_gone);
    RUN(tail_f_starts_a_rotated_log_again_once_written);
)
