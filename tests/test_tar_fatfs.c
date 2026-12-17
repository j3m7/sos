// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// tar xf on real FatFs (#557, F077): the host-compiled ff.c, built with lib/fatfs's ffconf.h as
// the firmware is (FF_USE_CHMOD 1), over an exFAT RAM disk (tests/fsck_disk.c). The
// extracted directories carry the archive's dates through f_utime(), the files through the date
// pinned as their .part closes (src/fs/fat/fattime.c, #681), and the gzipped archive's trailer is
// checked on the way. tests/test_tar.c covers the rest of tar on
// the layer's backend in memory (fs_mem.c); here only what it can't show: FatFs's own dates.

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ff.h"
#include "f_util.h"
#include "pico/stdlib.h"

#include "core/heap.h"
#include "core/log.h"
#include "files/bigjob.h"
#include "files/partname.h"
#include "files/sdcard.h"
#include "files/tar.h"
#include "fsck_disk.h"
#include "fs/fs_fat.h"
#include "shell/shell.h"
#include "test.h"

#ifndef ARCHIVES_DIR
#error "ARCHIVES_DIR: tests/data/archives"
#endif

// --- what tar needs around it ---------------------------------------------------------------

static uint64_t now, tick = 1000;

uint64_t time_us_64(void) {
    return now += tick;
}

const char *FRESULT_str(FRESULT i) {
    static char buf[32];
    snprintf(buf, sizeof(buf), "FatFs error %d", (int)i);
    return buf;
}

bool sdcard_mount(shell_t *sh) {
    (void)sh;
    return true;
}

bool sdcard_mounted(void) {
    return true;
}

uint32_t sdcard_generation(void) {
    return 1;
}

size_t heap_free(void) {
    return 300 * 1024;
}

static char out[8192];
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
    char buf[512];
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

// The shell's line identity (shell_core.c): the shell itself here, as one line per shell.
const void *shell_job_owner(shell_t *sh) {
    return sh;
}

void shell_bigjob_busy(shell_t *sh, const char *prefix, const char *other) {
    shell_eprintf(sh, "%sbusy: %s is running in another shell\n", prefix, other);
}

void shell_printf(shell_t *sh, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vout(sh, fmt, ap);
    va_end(ap);
}

bool shell_input_piped(const shell_t *s) {
    (void)s;
    return false;
}

// No terminal: tar's progress line (#679) is test_tar's; its log line isn't kept here.
bool shell_has_terminal(shell_t *s) {
    (void)s;
    return false;
}

unsigned shell_width(shell_t *s) {
    (void)s;
    return 80;
}

void shell_term_ctl(shell_t *s, const char *seq) {
    (void)s;
    (void)seq;
}

void log_msg(int priority, const char *fmt, ...) {
    (void)priority;
    (void)fmt;
}

bool shell_output_piped(const shell_t *s) {
    (void)s;
    return false;
}

int shell_read_in(shell_t *s, void *buf, size_t len) {
    (void)s;
    (void)buf;
    (void)len;
    return SHELL_IN_END;
}

static int failed_calls;

void shell_job_failed(shell_t *s) {
    (void)s;
    failed_calls++;
}

// files.c's cat-files (a file form's producer): nothing here has stages to tell.
void shell_file_mark(shell_t *s, const char *name, bool many) {
    (void)s;
    (void)name;
    (void)many;
}

bool shell_file_skip(shell_t *s) {
    (void)s;
    return false;
}

int shell_write_space(shell_t *sh) {
    (void)sh;
    return 4096;
}

void shell_job_ready(shell_t *s) { (void)s; }  // the main loop's sleep (#1079): none here

void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) {
    for (int steps = 0; step(sh, arg, false); steps++)
        if (steps >= 100000) {
            CHECK(!"the job never ended");
            return;
        }
}

static const shell_io_t io_console = {.name = "console", .console = true};
static shell_t sh;

static void run(const char *line) {
    char buf[1024];
    char *argv[16];
    int argc = 0;
    snprintf(buf, sizeof(buf), "%s", line);
    for (char *w = strtok(buf, " "); w && argc < 15; w = strtok(NULL, " "))
        argv[argc++] = w;
    argv[argc] = NULL;
    out_len = 0;
    out[0] = '\0';
    tar_commands[0].runv(&sh, argc, argv);
}

// --- the card -------------------------------------------------------------------------------

// `name` from tests/data/archives copied to `path` on the mounted disk.
static void put_fixture(const char *path, const char *name) {
    char src[512];
    snprintf(src, sizeof(src), "%s/%s", ARCHIVES_DIR, name);
    FILE *f = fopen(src, "rb");
    CHECK(f != NULL);
    if (!f)
        return;
    static uint8_t buf[1 << 20];
    size_t n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    FIL fp;
    UINT bw = 0;
    CHECK(f_open(&fp, path, FA_WRITE | FA_CREATE_ALWAYS) == FR_OK);
    CHECK(f_write(&fp, buf, (UINT)n, &bw) == FR_OK && bw == n);
    CHECK(f_close(&fp) == FR_OK);
}

// The fixtures' date (tests/data/archives/make-archive-fixtures.sh): 2026-03-04 05:06:07 UTC,
// which FAT keeps as 05:06:06 (seconds / 2).
#define ARCHIVE_DATE ((2026 - 1980) << 9 | 3 << 5 | 4)
#define ARCHIVE_TIME (5 << 11 | 6 << 5 | 3)
// get_fattime() in tests/fsck_disk.c: what FatFs dates a file it writes.
#define NOW_DATE     ((2026 - 1980) << 9 | 11 << 5 | 27)

static void check_dated(const char *path, BYTE attr) {
    FILINFO fi;
    CHECK(f_stat(path, &fi) == FR_OK);
    CHECK((fi.fattrib & AM_DIR) == attr);
    CHECK_EQ(fi.fdate, ARCHIVE_DATE);
    CHECK_EQ(fi.ftime, ARCHIVE_TIME);
    if (fi.fdate != ARCHIVE_DATE || fi.ftime != ARCHIVE_TIME)
        fprintf(stderr, "  %s: %04x %04x\n", path, fi.fdate, fi.ftime);
}

static void extract_dated(BYTE fmt, const char *fixture, const char *archive) {
    fsck_disk_t *disk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, fmt, 1, 0);
    CHECK(disk != NULL);
    if (!disk)
        return;
    CHECK(fsck_disk_mount(disk));
    memset(&sh, 0, sizeof(sh));
    sh.io = &io_console;
    strcpy(sh.cwd, "/");
    failed_calls = 0;

    put_fixture(archive, fixture);
    char line[128];
    snprintf(line, sizeof(line), "tar xf %s", archive);
    run(line);
    CHECK(strstr(out, "5 files, 4 directories, 0 skipped: ") != NULL);
    if (!strstr(out, "5 files, 4 directories, 0 skipped: "))
        fprintf(stderr, "  output: \"%s\"\n", out);
    CHECK_EQ(failed_calls, 0);

    check_dated("/dir/lines.txt", 0);
    check_dated("/dir/random.bin", 0);
    check_dated("/dir/sub/empty", 0);
    check_dated("/dir/sub", AM_DIR);
    check_dated("/dir", AM_DIR);
    FILINFO fi;     // the archive itself, written here: today's date
    CHECK(f_stat(archive, &fi) == FR_OK && fi.fdate == NOW_DATE);

    fsck_disk_unmount();
    fsck_disk_free(disk);
}

TEST(xf_dates_files_and_directories_on_exfat) {
    extract_dated(FM_EXFAT, "tar/gnu.tar", "/g.tar");
}

TEST(xf_of_a_gzipped_archive_dates_them_too) {
    extract_dated(FM_EXFAT, "tar/gnu.tar.gz", "/g.tgz");
}

// Every write followed by a sync (files_sync_if_due(), once a second: the clock here jumps 2 s a
// call), so the close has nothing new to write: the file is dated all the same (#681).
TEST(xf_dates_a_file_synced_just_before_its_close) {
    tick = 2000000;
    extract_dated(FM_EXFAT, "tar/gnu.tar", "/g.tar");
    tick = 1000;
}

// A name of 254 characters (the longest a path under "/" holds: PATH_LEN 256): its "<name>.part"
// would be 259, past FatFs's 255, so the temporary is cut (files/partname.h). tar cf archives
// it, tar xf restores it, and nothing is left behind.
static void long_name_round_trip(BYTE fmt) {
    fsck_disk_t *disk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, fmt, 1, 0);
    CHECK(disk != NULL);
    if (!disk)
        return;
    CHECK(fsck_disk_mount(disk));
    memset(&sh, 0, sizeof(sh));
    sh.io = &io_console;
    strcpy(sh.cwd, "/");
    failed_calls = 0;

    char name[300] = "/";
    memset(name + 1, 'n', 254);
    name[255] = '\0';
    FIL f;
    UINT bw;
    CHECK(f_open(&f, name, FA_WRITE | FA_CREATE_NEW) == FR_OK);
    CHECK(f_write(&f, "long\n", 5, &bw) == FR_OK && bw == 5);
    CHECK(f_close(&f) == FR_OK);

    char line[600];
    snprintf(line, sizeof(line), "tar cf /a.tar %s", name);
    run(line);
    CHECK(strstr(out, "0 skipped") != NULL);
    CHECK(f_unlink(name) == FR_OK);
    // Its temporary there already, someone's: skipped, both names whole on the line (#886: the
    // reason was cut at 256 bytes).
    char temp[300], want[700];
    CHECK(part_name(temp, sizeof(temp), name));
    CHECK(f_open(&f, temp, FA_WRITE | FA_CREATE_NEW) == FR_OK);
    CHECK(f_close(&f) == FR_OK);
    run("tar xf /a.tar");
    snprintf(want, sizeof(want), "tar: %s: %s exists (move or remove it)\n", name + 1, temp + 1);
    CHECK(strstr(out, want) != NULL);
    if (!strstr(out, want))
        fprintf(stderr, "  output: \"%s\"\n", out);
    CHECK(strstr(out, "1 skipped") != NULL);
    CHECK(f_unlink(temp) == FR_OK);
    failed_calls = 0;
    run("tar xf /a.tar");
    CHECK(strstr(out, "1 files, 0 directories, 0 skipped") != NULL);
    if (!strstr(out, "0 skipped"))
        fprintf(stderr, "  output: \"%s\"\n", out);
    CHECK_EQ(failed_calls, 0);
    char got[8] = "";
    UINT br = 0;
    CHECK(f_open(&f, name, FA_READ) == FR_OK);
    CHECK(f_read(&f, got, sizeof(got), &br) == FR_OK && br == 5 && !memcmp(got, "long\n", 5));
    f_close(&f);
    DIR d;                                  // only the archive and the file: no temporary left
    FILINFO fi;
    int n = 0;
    CHECK(f_opendir(&d, "/") == FR_OK);
    while (f_readdir(&d, &fi) == FR_OK && fi.fname[0])
        n++;
    f_closedir(&d);
    CHECK_EQ(n, 2);

    // Over the file that is there now, -f: it goes aside to the name cut to 248 + ".old" while
    // the new one takes its place (#883: refused as too long, after the whole extraction).
    CHECK(f_open(&f, name, FA_WRITE | FA_CREATE_ALWAYS) == FR_OK);
    CHECK(f_write(&f, "older and longer\n", 17, &bw) == FR_OK && bw == 17);
    CHECK(f_close(&f) == FR_OK);
    run("tar xf /a.tar -f");
    CHECK(strstr(out, "1 files, 0 directories, 0 skipped") != NULL);
    if (!strstr(out, "0 skipped"))
        fprintf(stderr, "  output: \"%s\"\n", out);
    FILINFO st;
    CHECK(f_stat(name, &st) == FR_OK && st.fsize == 5);
    n = 0;
    CHECK(f_opendir(&d, "/") == FR_OK);
    while (f_readdir(&d, &fi) == FR_OK && fi.fname[0])
        n++;
    f_closedir(&d);
    CHECK_EQ(n, 2);

    fsck_disk_unmount();
    fsck_disk_free(disk);
}

TEST(a_254_character_name_round_trips_through_tar) {
    long_name_round_trip(FM_EXFAT);
}

// An archive whose directory leaves no byte for the temporary's name (#882): "/<249 d>/a" is
// 252 bytes, under PATH_LEN, but "<dir>/" is 251 and ".part" needs 5 more, past 253. tar cf
// refuses it up front as too long and writes nothing.
TEST(tar_cf_refuses_an_archive_with_no_room_for_its_temporary) {
    fsck_disk_t *disk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, FM_EXFAT, 1, 0);
    CHECK(disk != NULL);
    if (!disk)
        return;
    CHECK(fsck_disk_mount(disk));
    memset(&sh, 0, sizeof(sh));
    sh.io = &io_console;
    strcpy(sh.cwd, "/");
    failed_calls = 0;

    char dir[300] = "/";
    memset(dir + 1, 'd', 249);
    dir[250] = '\0';
    CHECK(f_mkdir(dir) == FR_OK);
    CHECK(f_mkdir("/src") == FR_OK);
    char line[600];
    snprintf(line, sizeof(line), "tar cf %s/a /src", dir);
    run(line);
    CHECK(strstr(out, "tar: path too long\n") != NULL);
    if (!strstr(out, "tar: path too long\n"))
        fprintf(stderr, "  output: \"%s\"\n", out);
    CHECK_EQ(failed_calls, 1);
    DIR d;                                  // nothing written in the directory
    FILINFO fi;
    CHECK(f_opendir(&d, dir) == FR_OK);
    CHECK(f_readdir(&d, &fi) == FR_OK && fi.fname[0] == '\0');
    f_closedir(&d);

    fsck_disk_unmount();
    fsck_disk_free(disk);
}

TEST_MAIN(
    fs_init(&fs_fat_backend);   // the helpers on the layer (files.c, samepath.c) reach FatFs
    RUN(a_254_character_name_round_trips_through_tar);
    RUN(tar_cf_refuses_an_archive_with_no_room_for_its_temporary);
    RUN(xf_dates_files_and_directories_on_exfat);
    RUN(xf_of_a_gzipped_archive_dates_them_too);
    RUN(xf_dates_a_file_synced_just_before_its_close);
)
