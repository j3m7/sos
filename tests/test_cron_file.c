// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/cron/cron_file.c: cron_port.h's files (/var/conf/cron.tab and its .part and .old) through
// the file layer's FatFs backend, on a real FatFs exFAT image: each call's result as cron.c reads
// it (a length, CRON_FILE_NONE, -1 with its words, NULL or why a write failed), and the cred every
// call asks with, FS_CONSOLE (the table is the console's, in protected /var/conf).

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "cron/cron_port.h"
#include "ff.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "fs/fs_fat.h"
#include "fsck_disk.h"

#include "test.h"

#define TAB "/var/conf/cron.tab"

static bool card = true;
bool sdcard_mounted(void) {
    return card;
}
uint32_t sdcard_generation(void) {
    return 1;
}

// Every cred cron_file.c gives the layer: the calls that name a path, wrapped (-Wl,--wrap).
static unsigned calls, console_calls;

static void asked(const fs_cred_t *who) {
    calls++;
    if (who == &FS_CONSOLE)
        console_calls++;
}

fs_err_t __real_fs_open(fs_file_t *f, const fs_cred_t *who, const char *path, unsigned flags);
fs_err_t __wrap_fs_open(fs_file_t *f, const fs_cred_t *who, const char *path, unsigned flags);
fs_err_t __wrap_fs_open(fs_file_t *f, const fs_cred_t *who, const char *path, unsigned flags) {
    asked(who);
    return __real_fs_open(f, who, path, flags);
}
fs_err_t __real_fs_mkdir(const fs_cred_t *who, const char *path);
fs_err_t __wrap_fs_mkdir(const fs_cred_t *who, const char *path);
fs_err_t __wrap_fs_mkdir(const fs_cred_t *who, const char *path) {
    asked(who);
    return __real_fs_mkdir(who, path);
}
fs_err_t __real_fs_rename(const fs_cred_t *who, const char *from, const char *to, unsigned flags);
fs_err_t __wrap_fs_rename(const fs_cred_t *who, const char *from, const char *to, unsigned flags);
fs_err_t __wrap_fs_rename(const fs_cred_t *who, const char *from, const char *to,
                          unsigned flags) {
    asked(who);
    return __real_fs_rename(who, from, to, flags);
}
fs_err_t __real_fs_remove(const fs_cred_t *who, const char *path);
fs_err_t __wrap_fs_remove(const fs_cred_t *who, const char *path);
fs_err_t __wrap_fs_remove(const fs_cred_t *who, const char *path) {
    asked(who);
    return __real_fs_remove(who, path);
}

static fsck_disk_t *disk;

// An empty exFAT card, mounted, the layer on it.
static void fresh(void) {
    if (disk) {
        fsck_disk_unmount();
        fsck_disk_free(disk);
    }
    disk = fsck_disk_format(131072, FM_EXFAT, 1, 0);
    CHECK(disk != NULL);
    CHECK(fsck_disk_mount(disk));
    fs_init(&fs_fat_backend);
    card = true;
    calls = console_calls = 0;
}

// What path holds, read straight through FatFs: its length, or -1 if it isn't there.
static int on_card(const char *path, char *buf, size_t size) {
    FIL f;
    if (f_open(&f, path, FA_READ) != FR_OK)
        return -1;
    UINT got = 0;
    FRESULT fr = f_read(&f, buf, (UINT)size, &got);
    f_close(&f);
    return fr == FR_OK ? (int)got : -1;
}

TEST(read_missing) {
    fresh();
    char buf[64];
    const char *why = NULL;
    CHECK_EQ(cron_port_read(TAB, buf, sizeof(buf), &why), CRON_FILE_NONE);     // no /var
    CHECK(why == NULL);
    CHECK_EQ(f_mkdir("/var"), FR_OK);
    CHECK_EQ(f_mkdir("/var/conf"), FR_OK);
    CHECK_EQ(cron_port_read(TAB, buf, sizeof(buf), &why), CRON_FILE_NONE);     // no file
    CHECK(why == NULL);
    // A directory by the name reads as no file, as FatFs's f_open() says FR_NO_FILE for it.
    CHECK_EQ(f_mkdir(TAB), FR_OK);
    CHECK_EQ(cron_port_read(TAB, buf, sizeof(buf), &why), CRON_FILE_NONE);
    CHECK(why == NULL);
}

TEST(write_and_read) {
    fresh();
    const char *text = "1 on every day at 03:15 echo hi\n";
    CHECK(cron_port_write(TAB, text, strlen(text)) == NULL);          // /var and /var/conf made
    char buf[128];
    CHECK_EQ(on_card(TAB, buf, sizeof(buf)), (int)strlen(text));
    CHECK(!memcmp(buf, text, strlen(text)));
    const char *why = NULL;
    memset(buf, 0, sizeof(buf));
    CHECK_EQ(cron_port_read(TAB, buf, sizeof(buf), &why), (int)strlen(text));
    CHECK(!strcmp(buf, text));
    // Written again, shorter: the file is emptied first.
    CHECK(cron_port_write(TAB, "x\n", 2) == NULL);
    CHECK_EQ(on_card(TAB, buf, sizeof(buf)), 2);
    CHECK_EQ(cron_port_read(TAB, buf, sizeof(buf), &why), 2);
    // Empty.
    CHECK(cron_port_write(TAB, "", 0) == NULL);
    CHECK_EQ(cron_port_read(TAB, buf, sizeof(buf), &why), 0);
    CHECK(why == NULL);
}

TEST(read_too_long) {
    fresh();
    CHECK(cron_port_write(TAB, "0123456789", 10) == NULL);
    char buf[16];
    const char *why = NULL;
    CHECK_EQ(cron_port_read(TAB, buf, 9, &why), -1);
    CHECK(why && !strcmp(why, "too long"));
    why = NULL;
    CHECK_EQ(cron_port_read(TAB, buf, 10, &why), 10);
    CHECK(why == NULL);
}

TEST(write_refused) {
    fresh();
    CHECK(cron_port_write(TAB, "x\n", 2) == NULL);
    card = false;
    const char *why = cron_port_write(TAB, "y\n", 2);
    CHECK(why && !strcmp(why, "no card"));
    fresh();
    // /var a file: its mkdir says it exists, so /var/conf is the one that can't be made.
    FIL f;
    CHECK_EQ(f_open(&f, "/var", FA_WRITE | FA_CREATE_NEW), FR_OK);
    CHECK_EQ(f_close(&f), FR_OK);
    why = cron_port_write(TAB, "x\n", 2);
    CHECK(why && !strcmp(why, "/var/conf can't be made"));
    // The target a directory: it can't be opened to write.
    fresh();
    CHECK_EQ(f_mkdir("/var"), FR_OK);
    CHECK_EQ(f_mkdir("/var/conf"), FR_OK);
    CHECK_EQ(f_mkdir(TAB), FR_OK);
    why = cron_port_write(TAB, "x\n", 2);
    CHECK(why && !strcmp(why, "can't be written"));
}

TEST(rename_and_unlink) {
    fresh();
    CHECK_EQ(cron_port_rename(TAB ".part", TAB), CRON_FILE_NONE);     // no /var
    CHECK_EQ(cron_port_unlink(TAB ".old"), CRON_FILE_NONE);
    CHECK(cron_port_write(TAB ".part", "new\n", 4) == NULL);
    CHECK_EQ(cron_port_rename(TAB, TAB ".old"), CRON_FILE_NONE);      // no cron.tab
    CHECK_EQ(cron_port_unlink(TAB ".old"), CRON_FILE_NONE);
    CHECK_EQ(cron_port_rename(TAB ".part", TAB), 0);
    char buf[16];
    CHECK_EQ(on_card(TAB, buf, sizeof(buf)), 4);
    CHECK_EQ(on_card(TAB ".part", buf, sizeof(buf)), -1);
    // A name that is taken: -1.
    CHECK(cron_port_write(TAB ".part", "newer\n", 6) == NULL);
    CHECK_EQ(cron_port_rename(TAB ".part", TAB), -1);
    CHECK_EQ(on_card(TAB, buf, sizeof(buf)), 4);
    CHECK_EQ(cron_port_unlink(TAB ".part"), 0);
    CHECK_EQ(on_card(TAB ".part", buf, sizeof(buf)), -1);
    // A directory that isn't empty can't be removed: -1.
    CHECK_EQ(cron_port_unlink("/var/conf"), -1);
}

// The table is the console's: every call asks as FS_CONSOLE, which may change /var/conf.
TEST(asks_as_console) {
    fresh();
    char buf[16];
    const char *why = NULL;
    CHECK(cron_port_write(TAB ".part", "1\n", 2) == NULL);
    CHECK_EQ(cron_port_rename(TAB, TAB ".old"), CRON_FILE_NONE);
    CHECK_EQ(cron_port_rename(TAB ".part", TAB), 0);
    CHECK_EQ(cron_port_unlink(TAB ".old"), CRON_FILE_NONE);
    CHECK_EQ(cron_port_read(TAB, buf, sizeof(buf), &why), 2);
    CHECK_EQ(calls, 7u);                // mkdir twice, open, rename twice, remove, open
    CHECK_EQ(console_calls, calls);
    // As an SSH session the same change is refused: the cred is what lets cron write here.
    CHECK_EQ(fs_remove(&FS_USER, TAB), FS_ACCES);
}

TEST_MAIN(RUN(read_missing); RUN(write_and_read); RUN(read_too_long); RUN(write_refused);
          RUN(rename_and_unlink); RUN(asks_as_console);)
