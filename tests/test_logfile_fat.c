// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The log writer (src/core/logfile.c) over its FatFs side (src/core/logfile_fat.c) on real FatFs
// (ff.c built for the host, FF_FS_LOCK 16 as on the board), on a RAM disk (#493), with FatFs's
// calls wrapped as in the firmware (fs/fat/logreaders.c, fclose_wrap.c). Failures that go away by
// themselves pause the files instead of stopping them until a remount: every lock entry held
// (FR_TOO_MANY_OPEN_FILES), a full card (FR_DENIED). Each resumes once the cause is gone, and the
// line waiting reaches the file. A file that reaches LOGFILE_SIZE_MAX goes to <name>.1 with no
// clock set (F182). Readers of the log files hold no lock slot: the files are written while they
// read, and a rotation goes ahead, ending the readers of what it moves or removes.
//
// The writer goes through the file layer (src/fs) over its FatFs backend, as on the board, while
// the readers here open with f_open() as the modules not on the layer yet do: logreaders.c's wraps
// still see the writer's FatFs calls under the layer, and a reader on the layer gets the same rule.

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
#include "files/fresult.h"
#include "fs/fat/logreaders.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "fs/fs_fat.h"
#include "fsck_disk.h"
#include "test.h"

// --- what logfile_fat.c uses besides FatFs ---------------------------------------------------------

const char *files_error(FRESULT fr) {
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

// The layer's card id (fs_fat.c's): every mount moves it on, as sdcard.c's mount count does.
static uint32_t card_mounts;

uint32_t sdcard_generation(void) { return card_mounts; }

static const logfile_hooks_t file_hooks = {
    f_now, f_wall, f_ready, f_generation, logfile_fat_append, f_boot, f_retry,
    logfile_fat_rotate_file, logfile_fat_load_rotated, logfile_fat_save_rotated, NULL,
    logfile_fat_temporary,
};

#define SECTORS (1u << 18)      // 128 MB, as the other FatFs tests

static fsck_disk_t *disk;

static void mount_card(void) {
    CHECK(fsck_disk_mount(disk));
    card_mounts++;
}

static void start(BYTE fmt, uint64_t sectors) {
    disk = fsck_disk_format(sectors, fmt, 1, 0);
    CHECK(disk != NULL);
    mount_card();
    fs_init(&fs_fat_backend);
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

// A reader has auth.log open (an SFTP get of it, the pager, a paused `cat &`) when a login line is
// flushed: the reader gives its lock slot back to the writer and reads on, and the line is
// written. It reads what was there when it opened the file.
static void reader_open_at_flush(BYTE fmt) {
    start(fmt, SECTORS);
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "first login");
    settle();
    CHECK(file_has(auth_log, "first login"));
    FIL reader;
    CHECK(f_open(&reader, auth_log, FA_READ) == FR_OK);
    CHECK_EQ(logreaders_count(), 1);
    CHECK_EQ(logreaders_holding(), 1);
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "second login");
    settle();
    CHECK_EQ(state(NULL), LOGFILE_WRITING);
    CHECK(file_has(auth_log, "second login"));  // while the reader has it open
    CHECK_EQ(logreaders_count(), 1);
    CHECK_EQ(logreaders_holding(), 0);          // it gave its slot back
    static DIR dirs[FF_FS_LOCK];
    char name[16];
    int held = 0;
    for (int i = 0; i < FF_FS_LOCK; i++) {
        snprintf(name, sizeof(name), "/r%d", i);
        CHECK(f_mkdir(name) == FR_OK);
        held += f_opendir(&dirs[i], name) == FR_OK;
    }
    CHECK_EQ(held, FF_FS_LOCK);                 // the reader has none of the slots
    for (int i = 0; i < held; i++)
        f_closedir(&dirs[i]);
    char buf[64] = {0};
    UINT n = 0;
    CHECK(f_read(&reader, buf, sizeof(buf) - 1, &n) == FR_OK && n > 0);
    CHECK(strstr(buf, "boot") || strstr(buf, "first login"));
    CHECK(f_lseek(&reader, 0) == FR_OK);
    CHECK(f_close(&reader) == FR_OK);
    CHECK_EQ(logreaders_count(), 0);
    CHECK(f_read(&reader, buf, 1, &n) == FR_INVALID_OBJECT);    // closed
    finish();
}

// However a reader spells a log file, the writer finds it by the file itself: it appends while
// the reader has it open, and the rotation goes ahead and ends it.
static void any_spelling(BYTE fmt, const char *spelling, const char *file, int facility) {
    start(fmt, SECTORS);
    log_msg(facility | SOS_LOG_NOTICE, "before");
    settle();
    FIL reader;
    CHECK(f_open(&reader, spelling, FA_READ) == FR_OK);
    CHECK_EQ(logreaders_holding(), 1);
    log_msg(facility | SOS_LOG_NOTICE, "while read");
    settle();
    CHECK_EQ(state(NULL), LOGFILE_WRITING);
    CHECK(file_has(file, "while read"));
    CHECK_EQ(logreaders_holding(), 0);
    CHECK(!logreaders_rotated(&reader));
    const char *why = NULL;
    CHECK(logfile_fat_rotate_file(file, &why));
    CHECK(logreaders_rotated(&reader));
    char buf[8];
    UINT n;
    CHECK(f_read(&reader, buf, sizeof(buf), &n) == FILES_ROTATED);
    CHECK(f_close(&reader) == FR_OK);
    CHECK_EQ(logreaders_count(), 0);
    finish();
}

static void spellings(BYTE fmt) {
    static const char *const any[] = {
        "0:/sys/log/auth.log", "0:sys/log/auth.log", "/SYS/LOG/AUTH.LOG",
        "//sys//log/auth.log", "\\sys\\log\\auth.log",
        "sys/log/auth.log", "/sys/./log/auth.log", "/sys/log/auth.log.", "/sys/log/auth.log ",
    };
    for (size_t i = 0; i < sizeof(any) / sizeof(any[0]); i++)
        any_spelling(fmt, any[i], auth_log, SOS_LOG_AUTH);
}

// A reader released by an append holds no slot, so FatFs keeps no lock for the file. With every
// slot taken by other files, the writer can't look the file up before rotating it: the rotation
// goes ahead and ends every released reader rather than none.
static void rotation_with_every_slot_taken(BYTE fmt) {
    start(fmt, SECTORS);
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "before");
    settle();
    FIL reader;
    CHECK(f_open(&reader, auth_log, FA_READ) == FR_OK);
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "released by this append");
    settle();
    CHECK_EQ(logreaders_holding(), 0);
    CHECK_EQ(logreaders_count(), 1);
    static DIR dirs[FF_FS_LOCK];
    char name[16];
    int held = 0;
    for (int i = 0; i < FF_FS_LOCK; i++) {
        snprintf(name, sizeof(name), "/s%d", i);
        CHECK(f_mkdir(name) == FR_OK);
        held += f_opendir(&dirs[i], name) == FR_OK;
    }
    CHECK_EQ(held, FF_FS_LOCK);
    const char *why = NULL;
    CHECK(logfile_fat_rotate_file(auth_log, &why));
    FILINFO fi;
    CHECK(f_stat(auth_log, &fi) == FR_NO_FILE);             // it went ahead
    CHECK(logreaders_rotated(&reader));
    char buf[8];
    UINT n;
    CHECK(f_read(&reader, buf, sizeof(buf), &n) == FILES_ROTATED);
    for (int i = 0; i < held; i++)
        f_closedir(&dirs[i]);
    CHECK(f_close(&reader) == FR_OK);
    CHECK_EQ(logreaders_count(), 0);
    finish();
}

// A line in a file of its own, outside the writer (it has its own buffers).
static void put(const char *path, const char *text) {
    FIL f;
    UINT w;
    CHECK(f_open(&f, path, FA_OPEN_APPEND | FA_WRITE) == FR_OK);
    CHECK(f_write(&f, text, (UINT)strlen(text), &w) == FR_OK);
    CHECK(f_close(&f) == FR_OK);
}

// The rotation needs the readers' files: auth.log goes to .1, the old .1 is removed. It goes
// ahead; both readers are ended (their next read or seek says the file was rotated), and their
// close frees their places.
static void rotation_ends_readers(BYTE fmt) {
    start(fmt, SECTORS);
    f_mkdir("/sys");
    f_mkdir(LOGFILE_DIR);
    put(auth_log, "current\n");
    put(LOGFILE_DIR "/auth.log.1", "previous\n");
    FIL cur, prev, other;
    CHECK(f_open(&cur, auth_log, FA_READ) == FR_OK);
    CHECK(f_open(&prev, LOGFILE_DIR "/auth.log.1", FA_READ) == FR_OK);
    put(LOGFILE_DIR "/kern.log", "kernel\n");
    CHECK(f_open(&other, LOGFILE_DIR "/kern.log", FA_READ) == FR_OK);
    CHECK_EQ(logreaders_count(), 3);
    const char *why = NULL;
    CHECK(logfile_fat_rotate_file(auth_log, &why));
    CHECK(file_has(LOGFILE_DIR "/auth.log.1", "current"));
    CHECK(!file_has(LOGFILE_DIR "/auth.log.1", "previous"));
    FILINFO fi;
    CHECK(f_stat(auth_log, &fi) == FR_NO_FILE);
    CHECK(logreaders_rotated(&cur) && logreaders_rotated(&prev));
    CHECK(!logreaders_rotated(&other));         // another file: untouched
    CHECK_EQ(logreaders_count(), 1);
    char buf[16];
    UINT n = 99;
    CHECK(f_read(&prev, buf, sizeof(buf), &n) == FILES_ROTATED);
    CHECK_EQ(n, 0u);
    CHECK(f_lseek(&cur, 0) == FILES_ROTATED);
    CHECK(f_gets(buf, sizeof(buf), &cur) == NULL && f_error(&cur));
    CHECK(f_read(&other, buf, sizeof(buf), &n) == FR_OK && n == 7);
    CHECK(f_close(&cur) == FR_OK);
    CHECK(f_close(&prev) == FR_OK);
    CHECK(f_close(&other) == FR_OK);
    CHECK_EQ(logreaders_count(), 0);
    CHECK(f_open(&cur, LOGFILE_DIR "/auth.log.1", FA_READ) == FR_OK);     // open it again
    CHECK(f_read(&cur, buf, sizeof(buf), &n) == FR_OK && n == 8);
    CHECK(f_close(&cur) == FR_OK);
    finish();
}

// The writer's own path: a reader holds user.log.1 when user.log reaches the size cap again. The
// rotation goes ahead and writing goes on; the reader is ended.
static void size_cap_with_reader(BYTE fmt) {
    start(fmt, SECTORS);
    char line[LOG_LINE_MAX];
    memset(line, 'y', sizeof(line) - 1);
    line[sizeof(line) - 1] = '\0';
    FIL reader;
    bool opened = false;
    uint32_t written = 0;
    for (int i = 0; written < 2 * LOGFILE_SIZE_MAX + 4096; i++) {
        log_msg(SOS_LOG_USER | SOS_LOG_NOTICE, "%06d %s", i, line);
        logfile_poll();
        now += 1000;
        if (i % 8 == 7)
            settle();
        logfile_status_t st;
        logfile_status(&st);
        written = st.bytes;
        FILINFO fi;
        if (!opened && f_stat(LOGFILE_DIR "/user.log.1", &fi) == FR_OK) {
            CHECK(f_open(&reader, LOGFILE_DIR "/user.log.1", FA_READ) == FR_OK);
            opened = true;
        }
        CHECK_EQ(state(NULL), LOGFILE_WRITING);
    }
    settle();
    CHECK(opened);
    CHECK_EQ(state(NULL), LOGFILE_WRITING);
    CHECK(logreaders_rotated(&reader));
    FILINFO fi;
    CHECK(f_stat(LOGFILE_DIR "/user.log", &fi) == FR_OK && fi.fsize < LOGFILE_SIZE_MAX);
    CHECK(f_close(&reader) == FR_OK);
    CHECK_EQ(logreaders_count(), 0);
    finish();
}

// Other changes of a read file: cut back, written over, rewritten from the start (`>`), removed,
// renamed: each ends its readers and goes ahead. An append (`>>`, the writer's own) leaves them
// reading.
static void other_changes_end_readers(BYTE fmt) {
    start(fmt, SECTORS);
    f_mkdir("/sys");
    f_mkdir(LOGFILE_DIR);
    const char *p = LOGFILE_DIR "/user.log";
    put(p, "one\n");
    FIL r, w;
    CHECK(f_open(&r, p, FA_READ) == FR_OK);
    put(p, "two\n");                           // an append
    CHECK(!logreaders_rotated(&r));
    CHECK(f_open(&w, p, FA_OPEN_APPEND | FA_WRITE) == FR_OK);  // an append, then cut back
    CHECK(!logreaders_rotated(&r));
    CHECK(f_lseek(&w, 2) == FR_OK);
    CHECK(f_truncate(&w) == FR_OK);
    CHECK(logreaders_rotated(&r));
    CHECK(f_close(&w) == FR_OK);
    CHECK(f_close(&r) == FR_OK);
    CHECK(f_open(&r, p, FA_READ) == FR_OK);
    CHECK(f_open(&w, p, FA_OPEN_ALWAYS | FA_WRITE) == FR_OK);   // written over in place
    CHECK(logreaders_rotated(&r));
    CHECK(f_close(&w) == FR_OK);
    CHECK(f_close(&r) == FR_OK);
    CHECK(f_open(&r, p, FA_READ) == FR_OK);
    CHECK(f_open(&w, p, FA_CREATE_ALWAYS | FA_WRITE) == FR_OK);
    CHECK(logreaders_rotated(&r));
    CHECK(f_close(&w) == FR_OK);
    CHECK(f_close(&r) == FR_OK);
    CHECK(f_open(&r, p, FA_READ) == FR_OK);
    CHECK(f_rename(p, "/moved") == FR_OK);
    CHECK(logreaders_rotated(&r));
    CHECK(f_close(&r) == FR_OK);
    CHECK(f_open(&r, "/moved", FA_READ) == FR_OK);   // outside the log directory: a slot, as before
    CHECK_EQ(logreaders_holding(), 1);
    CHECK(f_unlink("/moved") == FR_LOCKED);
    CHECK(f_close(&r) == FR_OK);
    put(p, "three\n");
    CHECK(f_open(&r, p, FA_READ) == FR_OK);
    CHECK(f_unlink(p) == FR_OK);
    CHECK(logreaders_rotated(&r));
    CHECK(f_close(&r) == FR_OK);
    CHECK_EQ(logreaders_count(), 0);
    finish();
}

// Every place taken: one more reader is refused, never given a lock slot (it would hold the writer
// off). A remount frees the places of readers never closed.
static void readers_table_full_and_remount(BYTE fmt) {
    start(fmt, SECTORS);
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "a line");
    settle();
    static FIL r[LOGREADERS_MAX + 1];
    for (int i = 0; i < LOGREADERS_MAX; i++)
        CHECK(f_open(&r[i], auth_log, FA_READ) == FR_OK);
    CHECK(f_open(&r[LOGREADERS_MAX], auth_log, FA_READ) == FR_TOO_MANY_OPEN_FILES);
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "written all the same");
    settle();
    CHECK_EQ(state(NULL), LOGFILE_WRITING);
    fsck_disk_unmount();                        // the readers are never closed
    mount_card();
    CHECK_EQ(logreaders_count(), 0);
    CHECK(file_has(auth_log, "written all the same"));
    for (int i = 0; i < LOGREADERS_MAX; i++)
        CHECK(f_open(&r[i], auth_log, FA_READ) == FR_OK);
    for (int i = 0; i < LOGREADERS_MAX; i++)
        CHECK(f_close(&r[i]) == FR_OK);
    finish();
}

// Before a reset (wdog_reboot()), a paused writer tries once more: what waits in RAM reaches the
// card if the cause has gone, without waiting for the next retry.
static void flush_tries_when_paused(BYTE fmt) {
    start(fmt, SECTORS);
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "before");
    settle();
    static DIR dirs[FF_FS_LOCK];
    char name[16];
    int held = 0;
    for (int i = 0; i < FF_FS_LOCK; i++) {
        snprintf(name, sizeof(name), "/f%d", i);
        CHECK(f_mkdir(name) == FR_OK);
        held += f_opendir(&dirs[i], name) == FR_OK;
    }
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "logged while paused");
    settle();
    bool temp = false;
    CHECK_EQ(state(&temp), LOGFILE_STOPPED);
    CHECK(temp);
    for (int i = 0; i < held; i++)
        f_closedir(&dirs[i]);
    logfile_flush();                            // no poll, no wait: the reset follows
    CHECK(file_has(auth_log, "logged while paused"));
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

// A reader on the file layer (a module moved already) has auth.log open: the writer's append
// lets it read on, and the rotation ends it (FS_REVOKED) and goes ahead. With the reader's file in
// the layer's table, the writer's open, remove and rename look the file up for the log's rule
// (src/fs/fs.c) before FatFs's wraps do (logreaders.c).
static void layer_reader(BYTE fmt) {
    start(fmt, SECTORS);
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "before");
    settle();
    static fs_file_t r;
    CHECK_EQ(fs_open(&r, &FS_USER, auth_log, FS_O_READ), FS_OK);
    CHECK_EQ(logreaders_holding(), 1);
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "while read");
    settle();
    CHECK_EQ(state(NULL), LOGFILE_WRITING);
    CHECK(file_has(auth_log, "while read"));
    CHECK_EQ(logreaders_holding(), 0);          // it gave its slot back
    char buf[16];
    size_t got = 0;
    CHECK_EQ(fs_read(&r, buf, sizeof(buf), &got), FS_OK);
    CHECK(got > 0);
    const char *why = NULL;
    CHECK(logfile_fat_rotate_file(auth_log, &why));
    CHECK(file_has(LOGFILE_DIR "/auth.log.1", "while read"));
    CHECK_EQ(fs_read(&r, buf, sizeof(buf), &got), FS_REVOKED);
    CHECK_EQ(got, 0);
    CHECK_EQ(fs_close(&r), FS_OK);
    CHECK_EQ(logreaders_count(), 0);
    finish();
}

// /sys/log is protected: the writer changes it as the firmware (FS_SYSTEM), which the layer lets
// through; a user's cred is refused there.
static void writes_as_the_system(void) {
    start(FM_EXFAT, SECTORS);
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
static void rotation_time_kept(void) {
    start(FM_EXFAT, SECTORS);
    int64_t t = 0;
    CHECK(!logfile_fat_load_rotated(&t));
    const char *why = NULL;
    CHECK(logfile_fat_save_rotated(1765500000, &why));
    CHECK(logfile_fat_load_rotated(&t));
    CHECK_EQ(t, 1765500000);
    CHECK(logfile_fat_save_rotated(42, &why));
    CHECK(logfile_fat_load_rotated(&t));
    CHECK_EQ(t, 42);
    FIL f;
    UINT w;
    CHECK(f_open(&f, LOGFILE_DIR "/.rotated", FA_CREATE_ALWAYS | FA_WRITE) == FR_OK);
    CHECK(f_write(&f, "12ab\n", 5, &w) == FR_OK && w == 5);
    CHECK(f_close(&f) == FR_OK);
    t = 7;
    CHECK(!logfile_fat_load_rotated(&t));
    CHECK_EQ(t, 7);
    finish();
}

TEST(a_reader_on_the_layer_reads_on_and_a_rotation_ends_it) {
    layer_reader(FM_EXFAT);
}

TEST(the_writer_changes_the_protected_log_directory_as_the_system) {
    writes_as_the_system();
}

TEST(the_rotation_time_is_kept_on_the_card) {
    rotation_time_kept();
}

TEST(a_logger_flood_from_three_shells_keeps_the_login) {
    flood(false);                               // the premise
    flood(true);
}

TEST(a_reader_holds_no_slot_and_the_files_are_written) {
    reader_open_at_flush(FM_EXFAT);
}

TEST(a_reader_is_found_however_it_spells_the_file) {
    spellings(FM_EXFAT);
}

TEST(a_rotation_with_every_slot_taken_ends_released_readers) {
    rotation_with_every_slot_taken(FM_EXFAT);
}

TEST(a_rotation_ends_the_readers_of_what_it_moves) {
    rotation_ends_readers(FM_EXFAT);
}

TEST(the_size_cap_rotates_with_a_reader_on_dot_one) {
    size_cap_with_reader(FM_EXFAT);
}

TEST(rewriting_truncating_removing_or_renaming_ends_readers) {
    other_changes_end_readers(FM_EXFAT);
}

TEST(a_full_readers_table_refuses_and_a_remount_frees_it) {
    readers_table_full_and_remount(FM_EXFAT);
}

TEST(flush_before_a_reset_tries_when_paused) {
    flush_tries_when_paused(FM_EXFAT);
}

TEST(every_lock_entry_held_pauses_the_files) {
    lock_entries_full(FM_EXFAT);
}

TEST(a_full_card_pauses_the_files) {
    card_full(FM_EXFAT);
}

TEST(a_file_at_the_size_cap_goes_to_dot_one) {
    size_cap(FM_EXFAT);
}

TEST_MAIN(
    RUN(a_reader_holds_no_slot_and_the_files_are_written);
    RUN(a_reader_is_found_however_it_spells_the_file);
    RUN(a_rotation_with_every_slot_taken_ends_released_readers);
    RUN(a_rotation_ends_the_readers_of_what_it_moves);
    RUN(the_size_cap_rotates_with_a_reader_on_dot_one);
    RUN(rewriting_truncating_removing_or_renaming_ends_readers);
    RUN(a_full_readers_table_refuses_and_a_remount_frees_it);
    RUN(flush_before_a_reset_tries_when_paused);
    RUN(every_lock_entry_held_pauses_the_files);
    RUN(a_full_card_pauses_the_files);
    RUN(a_file_at_the_size_cap_goes_to_dot_one);
    RUN(a_logger_flood_from_three_shells_keeps_the_login);
    RUN(a_reader_on_the_layer_reads_on_and_a_rotation_ends_it);
    RUN(the_writer_changes_the_protected_log_directory_as_the_system);
    RUN(the_rotation_time_is_kept_on_the_card);
)
