// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The log writer (src/core/logfile.c) over its FatFs side (src/core/logfile_fat.c) on real FatFs
// (ff.c built for the host, FF_FS_LOCK 16 as on the board), on a RAM disk (#493). Failures that
// go away by themselves pause the files instead of stopping them until a remount: a reader with
// auth.log open at flush time (FR_LOCKED: an SFTP get, the pager), every lock entry held
// (FR_TOO_MANY_OPEN_FILES), a full card (FR_DENIED). Each resumes once the cause is gone, and
// the line waiting reaches the file. And a file that reaches LOGFILE_SIZE_MAX goes to <name>.1
// with no clock set (F182).

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ff.h"

#include "core/log.h"
#include "core/logfile.h"
#include "core/logfile_fat.h"
#include "core/logger.h"
#include "files/files.h"
#include "fsck_disk.h"
#include "test.h"

// --- what logfile_fat.c uses besides FatFs ---------------------------------------------------------

const char *files_error(int fr) {
    static char text[32];
    snprintf(text, sizeof(text), "FatFs error %d", fr);
    return text;
}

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

#define SECTORS (1u << 18)      // 128 MB, as the other FatFs tests

static fsck_disk_t *disk;

static void start(BYTE fmt, uint64_t sectors) {
    disk = fsck_disk_format(sectors, fmt, 1, 0);
    CHECK(disk != NULL);
    CHECK(fsck_disk_mount(disk));
    now = 1000000;
    log_init(&log_hooks);
    log_set_deferred(true);
    log_set_history_level(SOS_LOG_INFO);
    logfile_init(&file_hooks);
    logfile_set_level(SOS_LOG_INFO);
    logfile_set_rotation(7, 0);
}

static void finish(void) {
    fsck_disk_unmount();
    fsck_disk_free(disk);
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
    FIL f;
    UINT n = 0;
    if (f_open(&f, path, FA_READ) != FR_OK)
        return false;
    f_read(&f, buf, sizeof(buf) - 1, &n);
    f_close(&f);
    buf[n] = '\0';
    return strstr(buf, needle) != NULL;
}

static logfile_state_t state(bool *temporary) {
    logfile_status_t st;
    logfile_status(&st);
    if (temporary)
        *temporary = st.temporary;
    return st.state;
}

static const char *const auth_log = LOGFILE_DIR "/auth.log";

// A reader has auth.log open (an SFTP get of it, the pager) when a login line is flushed: FatFs
// refuses the append (FR_LOCKED). The files pause and write again once the reader closes it.
static void reader_open_at_flush(BYTE fmt) {
    start(fmt, SECTORS);
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "first login");
    settle();
    CHECK(file_has(auth_log, "first login"));
    FIL reader;
    CHECK(f_open(&reader, auth_log, FA_READ) == FR_OK);
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "second login");
    settle();
    bool temp = false;
    CHECK_EQ(state(&temp), LOGFILE_STOPPED);
    CHECK(temp);                                // paused, not stopped until a remount
    f_close(&reader);
    settle();
    CHECK_EQ(state(NULL), LOGFILE_WRITING);
    CHECK(file_has(auth_log, "second login"));
    CHECK(file_has(LOGFILE_DIR "/daemon.log", "writing the files again"));
    finish();
}

// Every FatFs lock entry held (SFTP directory handles): FR_TOO_MANY_OPEN_FILES, a pause.
static void lock_entries_full(BYTE fmt) {
    start(fmt, SECTORS);
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "before");
    settle();
    static DIR dirs[FF_FS_LOCK];
    char name[16];
    int held = 0;
    for (int i = 0; i < FF_FS_LOCK; i++) {
        snprintf(name, sizeof(name), "/d%d", i);
        CHECK(f_mkdir(name) == FR_OK);
        if (f_opendir(&dirs[i], name) == FR_OK)
            held++;
    }
    CHECK_EQ(held, FF_FS_LOCK);
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "while held");
    settle();
    bool temp = false;
    CHECK_EQ(state(&temp), LOGFILE_STOPPED);
    CHECK(temp);
    for (int i = 0; i < held; i++)
        f_closedir(&dirs[i]);
    settle();
    CHECK_EQ(state(NULL), LOGFILE_WRITING);
    CHECK(file_has(auth_log, "while held"));
    finish();
}

// A full card: FR_DENIED, a pause; writing again once a file is removed.
static void card_full(BYTE fmt) {
    start(fmt, SECTORS);
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "before");
    settle();
    FIL big;
    CHECK(f_open(&big, "/fill", FA_WRITE | FA_CREATE_ALWAYS) == FR_OK);
    static uint8_t chunk[32768];
    UINT w = 1;
    while (w)
        if (f_write(&big, chunk, sizeof(chunk), &w) != FR_OK)
            break;
    f_close(&big);
    for (int i = 0; i < 64; i++)                // the last clusters too, a line at a time
        log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "filling %d xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx", i);
    settle();
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "card full now");
    settle();
    bool temp = false;
    CHECK_EQ(state(&temp), LOGFILE_STOPPED);
    CHECK(temp);
    CHECK(f_unlink("/fill") == FR_OK);
    settle();
    CHECK_EQ(state(NULL), LOGFILE_WRITING);
    CHECK(file_has(auth_log, "card full now"));
    finish();
}

// No clock set: nothing rotates by date, but a file that reaches LOGFILE_SIZE_MAX goes to .1.
static void size_cap(BYTE fmt) {
    start(fmt, SECTORS);
    char line[LOG_LINE_MAX];
    memset(line, 'x', sizeof(line) - 1);
    line[sizeof(line) - 1] = '\0';
    uint32_t written = 0;
    FILINFO fi;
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
    CHECK(f_stat(LOGFILE_DIR "/user.log.1", &fi) == FR_OK);
    CHECK(fi.fsize >= LOGFILE_SIZE_MAX && fi.fsize < LOGFILE_SIZE_MAX + LOGFILE_BUF);
    CHECK(f_stat(LOGFILE_DIR "/user.log", &fi) == FR_OK);
    CHECK(fi.fsize < LOGFILE_SIZE_MAX);
    finish();
}

// A login, then three shells each sending ten long `logger` lines in one main-loop pass (before
// the writer runs). The premise: 30 such lines straight into the log push the login out of the
// 4 KB history before it's written. Through logger_line(), one limit for all shells, the login
// reaches auth.log (#493, F165).
static void flood(bool through_logger) {
    start(FM_EXFAT, SECTORS);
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

TEST(a_reader_pauses_the_files) {
    reader_open_at_flush(FM_FAT32);
    reader_open_at_flush(FM_EXFAT);
}

TEST(every_lock_entry_held_pauses_the_files) {
    lock_entries_full(FM_FAT32);
    lock_entries_full(FM_EXFAT);
}

TEST(a_full_card_pauses_the_files) {
    card_full(FM_FAT32);
    card_full(FM_EXFAT);
}

TEST(a_file_at_the_size_cap_goes_to_dot_one) {
    size_cap(FM_FAT32);
    size_cap(FM_EXFAT);
}

TEST_MAIN(
    RUN(a_reader_pauses_the_files);
    RUN(every_lock_entry_held_pauses_the_files);
    RUN(a_full_card_pauses_the_files);
    RUN(a_file_at_the_size_cap_goes_to_dot_one);
    RUN(a_logger_flood_from_three_shells_keeps_the_login);
)
