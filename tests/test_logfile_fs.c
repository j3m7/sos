// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The log writer (src/core/logfile.c) over its card side (src/core/logfile_fat.c), through the
// file layer over its card in memory (src/fs/fs_mem.c), and over ext4 as test_logfile_fs_ext4
// (tests/fs_mem_ext4.c). Failures that go away by themselves pause the files instead of stopping
// them until a remount: an open refused for now (FS_NFILE: every handle taken; the card's own
// refusal too), a full card (FS_NOSPC). Each resumes once the cause is gone, and the line waiting
// reaches the file; before a reset a paused writer tries once more. A file that reaches
// LOGFILE_SIZE_MAX goes to <name>.1 with no clock set (F182). A reader on the layer reads on
// while the writer appends, and a rotation ends it. /sys/log is the system's; the time of the
// last rotation is kept there. logger_line() keeps a flood of `logger` lines from pushing a login
// out of the history (#493, F165).

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/log.h"
#include "core/logfile.h"
#include "core/logfile_fat.h"
#include "core/logger.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "test.h"

// --- fake platform (the writer's other hooks) --------------------------------------------------------

static uint64_t now;

static uint64_t f_now(void) { return now; }
static bool f_in_irq(void) { return false; }
static uint32_t f_lock(void) { return 0; }
static void f_unlock(uint32_t s) { (void)s; }
static void con_write(const char *s, size_t n) { (void)s; (void)n; }
static void f_nop(void) {}
static const log_hooks_t log_hooks = {
    f_now, f_in_irq, f_lock, f_unlock, con_write, f_nop, f_nop, NULL,
};

static bool f_wall(int64_t *us) { (void)us; return false; }    // no clock: since-boot times
static bool f_ready(void) { return true; }
static uint32_t f_generation(void) { return 1; }               // never mounted again
static void f_boot(char *buf, size_t len) { snprintf(buf, len, "SOS test"); }
static void f_retry(void) {}

static const logfile_hooks_t file_hooks = {
    f_now, f_wall, f_ready, f_generation, logfile_fat_append, f_boot, f_retry,
    logfile_fat_rotate_file, logfile_fat_load_rotated, logfile_fat_save_rotated, NULL,
    logfile_fat_temporary,
};

static void start(void) {
    fs_mem_reset();
    fs_mem_set_capacity(64u << 20);
    fs_init(&fs_mem_backend);
    now = 1000000;
    log_init(&log_hooks);
    log_set_deferred(true);
    log_set_history_level(SOS_LOG_INFO);
    logfile_init(&file_hooks);
    logfile_set_level(SOS_LOG_INFO);
    logfile_set_rotation(7, 0);
}

static void finish(void) {
    CHECK_EQ(fs_mem_open_files(), 0);       // the writer opens and closes within a call
}

// Poll as the main loop does while time passes, so every buffer comes due.
static void settle(void) {
    for (int i = 0; i < 20; i++) {
        now += LOGFILE_FLUSH_MS * 1000ull;
        logfile_poll();
    }
}

static bool file_has(const char *path, const char *needle) {
    static char buf[8192];
    size_t n = 0;
    if (fs_mem_get(path, buf, sizeof(buf) - 1, &n) != FS_OK)
        return false;
    buf[n < sizeof(buf) - 1 ? n : sizeof(buf) - 1] = '\0';
    return strstr(buf, needle) != NULL;
}

static bool file_size(const char *path, uint64_t *size) {
    fs_stat_t st;
    if (fs_stat(&FS_SYSTEM, path, &st) != FS_OK)
        return false;
    *size = st.size;
    return true;
}

static logfile_state_t state(bool *temporary) {
    logfile_status_t st;
    logfile_status(&st);
    if (temporary)
        *temporary = st.temporary;
    return st.state;
}

static const char *const auth_log = LOGFILE_DIR "/auth.log";

// --- tests ---------------------------------------------------------------------------------------

// Before a reset (wdog_reboot()), a paused writer tries once more: what waits in RAM reaches the
// card if the cause has gone, without waiting for the next retry.
TEST(flush_before_a_reset_tries_when_paused) {
    start();
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "before");
    settle();
    fs_mem_fail_from(FS_MEM_OPEN, 1, FS_NFILE);
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "logged while paused");
    settle();
    bool temp = false;
    CHECK_EQ(state(&temp), LOGFILE_STOPPED);
    CHECK(temp);
    CHECK(!file_has(auth_log, "logged while paused"));
    fs_mem_fail(FS_MEM_OPEN, 0, FS_OK);
    logfile_flush();                            // no poll, no wait: the reset follows
    CHECK(file_has(auth_log, "logged while paused"));
    finish();
}

// What the users can't take: the handles' last 8 (permissions.md §11) stay for root and the
// system, the log's among them.
TEST(users_holding_every_handle_they_can_leave_the_log_its_own) {
    start();
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "before");
    settle();
    CHECK_EQ(fs_mem_put("/other", "x", 1), FS_OK);
    static fs_file_t held[FS_HANDLES + 1];
    int n = 0;
    while (n <= FS_HANDLES && fs_open(&held[n], &FS_USER, "/other", FS_O_READ) == FS_OK)
        n++;
    CHECK_EQ(n, FS_HANDLES - FS_ROOT_HANDLES);
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "while users hold theirs");
    settle();
    CHECK(file_has(auth_log, "while users hold theirs"));      // the log wrote on
    for (int i = 0; i < n; i++)
        fs_close(&held[i]);
    finish();
}

// Every handle of the layer taken (FS_HANDLES records: SFTP's handles, scripts' held files, as
// they once took FatFs's lock entries): the writer's open is refused (FS_NFILE), a pause, and
// writing again once one is closed. Root's handles fill it: ordinary ones stop 8 short of it
// (permissions.md §11, the test before).
TEST(a_refused_open_pauses_the_files) {
    start();
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "before");
    settle();
    CHECK_EQ(fs_mem_put("/other", "x", 1), FS_OK);
    static fs_file_t held[FS_HANDLES + 1];
    int n = 0;
    while (n <= FS_HANDLES && fs_open(&held[n], &FS_ROOT, "/other", FS_O_READ) == FS_OK)
        n++;
    CHECK_EQ(n, FS_HANDLES);
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "while refused");
    settle();
    bool temp = false;
    CHECK_EQ(state(&temp), LOGFILE_STOPPED);
    CHECK(temp);
    CHECK(!file_has(auth_log, "while refused"));
    CHECK_EQ(fs_close(&held[n - 1]), FS_OK);    // one handle free again
    settle();
    CHECK_EQ(state(NULL), LOGFILE_WRITING);
    CHECK(file_has(auth_log, "while refused"));
    CHECK(file_has(auth_log, "before"));
    for (int i = 0; i < n - 1; i++)
        CHECK_EQ(fs_close(&held[i]), FS_OK);
    finish();
}

// A full card: FS_NOSPC, a pause; writing again once a file is removed.
TEST(a_full_card_pauses_the_files) {
    start();
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "before");
    settle();
    static uint8_t chunk[1 << 16];
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_SYSTEM, "/fill", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC), FS_OK);
    fs_err_t err = FS_OK;
    for (int i = 0; i < 2000 && err == FS_OK; i++) {    // till the card has no room
        size_t done = 0;
        err = fs_write(&f, chunk, sizeof(chunk), &done);
        if (err == FS_OK && done != sizeof(chunk))
            err = FS_NOSPC;
    }
    CHECK_EQ(err, FS_NOSPC);
    CHECK_EQ(fs_close(&f), FS_OK);
    for (int i = 0; i < 4; i++)                 // any last bytes too, a line at a time
        log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "filling %d xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx", i);
    settle();
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "card full now");
    settle();
    bool temp = false;
    CHECK_EQ(state(&temp), LOGFILE_STOPPED);
    CHECK(temp);
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/fill"), FS_OK);
    settle();
    CHECK_EQ(state(NULL), LOGFILE_WRITING);
    CHECK(file_has(auth_log, "card full now"));
    finish();
}

// No clock set: nothing rotates by date, but a file that reaches LOGFILE_SIZE_MAX goes to .1.
TEST(a_file_at_the_size_cap_goes_to_dot_one) {
    start();
    char line[LOG_LINE_MAX];
    memset(line, 'x', sizeof(line) - 1);
    line[sizeof(line) - 1] = '\0';
    uint32_t written = 0;
    for (int i = 0; written < LOGFILE_SIZE_MAX + 4096; i++) {
        log_msg(SOS_LOG_USER | SOS_LOG_NOTICE, "%06d %s", i, line);
        logfile_poll();
        now += 1000;
        if (i % 8 == 7)
            settle();
        logfile_status_t st;
        logfile_status(&st);
        written = st.bytes;
    }
    settle();
    CHECK_EQ(state(NULL), LOGFILE_WRITING);
    uint64_t size = 0;
    CHECK(file_size(LOGFILE_DIR "/user.log.1", &size));
    CHECK(size >= LOGFILE_SIZE_MAX && size < LOGFILE_SIZE_MAX + LOGFILE_BUF);
    CHECK(file_size(LOGFILE_DIR "/user.log", &size));
    CHECK(size < LOGFILE_SIZE_MAX);
    finish();
}

// A login, then three shells each sending ten long `logger` lines in one main-loop pass (before
// the writer runs). The premise: 30 such lines straight into the log push the login out of the
// 4 KB history before it's written. Through logger_line(), one limit for all shells, the login
// reaches auth.log (#493, F165).
static void flood(bool through_logger) {
    start();
    char msg[140];
    memset(msg, 'f', sizeof(msg) - 1);
    msg[sizeof(msg) - 1] = '\0';
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "login accepted for owner");
    static const char *const shells[] = {"ssh", "ssh", "console"};
    unsigned logged = 0;
    for (int s = 0; s < 3; s++)
        for (int i = 0; i < 10; i++) {
            if (through_logger)
                logged += logger_line(SOS_LOG_NOTICE, shells[s], s ? "key" : NULL, msg);
            else
                log_msg(SOS_LOG_USER | SOS_LOG_NOTICE, "logger (%s): %s", shells[s], msg), logged++;
        }
    settle();
    CHECK_EQ(logged, through_logger ? (unsigned)LOGGER_PER_SEC : 30u);
    CHECK_EQ(file_has(auth_log, "login accepted for owner"), through_logger);
    finish();
}

TEST(a_logger_flood_from_three_shells_keeps_the_login) {
    flood(false);                               // the premise
    flood(true);
}

// A reader on the file layer has auth.log open: the writer's append lets it read on, and the
// rotation ends it (FS_REVOKED) and goes ahead (the layer's rule for the log's files, src/fs/fs.c).
TEST(a_reader_on_the_layer_reads_on_and_a_rotation_ends_it) {
    start();
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "before");
    settle();
    static fs_file_t r;
    CHECK_EQ(fs_open(&r, &FS_USER, auth_log, FS_O_READ), FS_OK);
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "while read");
    settle();
    CHECK_EQ(state(NULL), LOGFILE_WRITING);
    CHECK(file_has(auth_log, "while read"));
    char buf[16];
    size_t got = 0;
    CHECK_EQ(fs_read(&r, buf, sizeof(buf), &got), FS_OK);
    CHECK(got > 0);
    const char *why = NULL;
    CHECK(logfile_fat_rotate_file(auth_log, &why));
    CHECK(file_has(LOGFILE_DIR "/auth.log.1", "while read"));
    CHECK(!file_has(auth_log, ""));             // gone until the next line
    CHECK_EQ(fs_read(&r, buf, sizeof(buf), &got), FS_REVOKED);
    CHECK_EQ(got, 0);
    CHECK_EQ(fs_close(&r), FS_OK);
    finish();
}

// /sys/log is protected: the writer changes it as the firmware (FS_SYSTEM), which the layer lets
// through; a user's cred is refused there.
TEST(the_writer_changes_the_protected_log_directory_as_the_system) {
    start();
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "as the system");
    settle();
    CHECK_EQ(state(NULL), LOGFILE_WRITING);
    CHECK(file_has(auth_log, "as the system"));
    static fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_USER, auth_log, FS_O_WRITE | FS_O_CREATE | FS_O_APPEND), FS_ACCES);
    CHECK_EQ(fs_rename(&FS_USER, auth_log, LOGFILE_DIR "/auth.log.1", 0), FS_ACCES);
    const char *why = NULL;
    CHECK(logfile_fat_rotate_file(auth_log, &why));
    CHECK(file_has(LOGFILE_DIR "/auth.log.1", "as the system"));
    finish();
}

// The time of the last rotation (/sys/log/.rotated): none at first, kept and read back, replaced
// by a shorter one, and a damaged file read as none. The first save makes the directories.
TEST(the_rotation_time_is_kept_on_the_card) {
    start();
    int64_t t = 0;
    CHECK(!logfile_fat_load_rotated(&t));
    const char *why = NULL;
    CHECK(logfile_fat_save_rotated(1765500000, &why));
    CHECK(logfile_fat_load_rotated(&t));
    CHECK_EQ(t, 1765500000);
    CHECK(logfile_fat_save_rotated(42, &why));
    CHECK(logfile_fat_load_rotated(&t));
    CHECK_EQ(t, 42);
    uint64_t size = 0;
    CHECK(file_size(LOGFILE_DIR "/.rotated", &size) && size == 3);  // "42\n": cut, not left long
    CHECK_EQ(fs_mem_put(LOGFILE_DIR "/.rotated", "12ab\n", 5), FS_OK);
    t = 7;
    CHECK(!logfile_fat_load_rotated(&t));
    CHECK_EQ(t, 7);
    finish();
}

TEST_MAIN(
    RUN(flush_before_a_reset_tries_when_paused);
    RUN(users_holding_every_handle_they_can_leave_the_log_its_own);
    RUN(a_refused_open_pauses_the_files);
    RUN(a_full_card_pauses_the_files);
    RUN(a_file_at_the_size_cap_goes_to_dot_one);
    RUN(a_logger_flood_from_three_shells_keeps_the_login);
    RUN(a_reader_on_the_layer_reads_on_and_a_rotation_ends_it);
    RUN(the_writer_changes_the_protected_log_directory_as_the_system);
    RUN(the_rotation_time_is_kept_on_the_card);
)
