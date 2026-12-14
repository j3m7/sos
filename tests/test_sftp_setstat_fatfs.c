// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// SFTP SETSTAT and FSETSTAT's times and sizes (src/ssh/sftp_fs.c, #676) over real FatFs (ff.c,
// built for the host) on an exFAT RAM disk. What matters is the order scp uses: write,
// FSETSTAT with the source's time, close. FatFs stamps a modified file with the current time when
// it is synced or closed, so the time set must survive the close; a write after it stamps the file
// again, as on Unix.

#include <stdarg.h>
#include <stdint.h>
#include <string.h>

#include "ff.h"
#include "f_util.h"
#include "pico/stdlib.h"

#include "files/sdcard.h"
#include "shell/shell.h"
#include "ssh/sftp_fs.h"
#include "time/timeconv.h"
#include "fsck_disk.h"
#include "fs/fs_fat.h"
#include "test.h"

// --- what files.c and sftp_fs.c use besides FatFs -----------------------------------------------

uint64_t time_us_64(void) {
    return 0;
}

const char *FRESULT_str(FRESULT i) {
    (void)i;
    return "error";
}
bool sdcard_mount(shell_t *sh) { (void)sh; return true; }
bool sdcard_mounted(void) { return true; }
uint32_t sdcard_generation(void) { return 1; }
void shell_write(shell_t *sh, const char *buf, size_t len) { (void)sh; (void)buf; (void)len; }
void shell_printf(shell_t *sh, const char *fmt, ...) { (void)sh; (void)fmt; }
#include "shell_pipe_stub.h"
int shell_write_space(shell_t *sh) { (void)sh; return 1024; }
void shell_job_ready(shell_t *sh) { (void)sh; }  // the main loop's sleep (#1079): none here

void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) { (void)sh; (void)step; (void)arg; }

// --- helpers -------------------------------------------------------------------------------------

#define SECTORS (1u << 18)      // 128 MB
#define T_SRC 1700000000u       // 2023-11-14 22:13:20 UTC: the "source file's" time

static fsck_disk_t *card(BYTE fmt) {
    fsck_disk_t *d = fsck_disk_format(SECTORS, fmt, 1, 0);
    CHECK(d != NULL);
    CHECK(fsck_disk_mount(d));
    return d;
}

static bool stamped(const char *path, uint32_t t) {
    uint16_t fdate, ftime;
    FILINFO fi;
    return timeconv_to_fat(t, &fdate, &ftime) && f_stat(path, &fi) == FR_OK &&
           fi.fdate == fdate && fi.ftime == ftime;
}

static FSIZE_t size_of(const char *path) {
    FILINFO fi;
    CHECK(f_stat(path, &fi) == FR_OK);
    return fi.fsize;
}

static int put(int fd, const char *s, unsigned int at) {
    const unsigned int ofst[2] = {at, 0};
    return sftp_fs_pwrite(fd, (const unsigned char *)s, (int)strlen(s), ofst);
}

// --- tests ---------------------------------------------------------------------------------------

static void scp_upload_keeps_the_time(BYTE fmt) {
    fsck_disk_t *d = card(fmt);
    int fd = sftp_fs_open("/up.bin", FA_WRITE | FA_CREATE_ALWAYS);
    CHECK(fd >= 0);
    CHECK_EQ(put(fd, "hello", 0), 5);
    CHECK_EQ(sftp_fs_fsettime(fd, T_SRC), 0);
    CHECK_EQ(sftp_fs_close(fd), 0);
    CHECK(stamped("/up.bin", T_SRC));
    CHECK_EQ(size_of("/up.bin"), 5);

    // The control: a write after the time stamps the file again at its close.
    fd = sftp_fs_open("/up.bin", FA_WRITE);
    CHECK_EQ(sftp_fs_fsettime(fd, T_SRC), 0);
    CHECK_EQ(put(fd, "!", 5), 1);
    CHECK_EQ(sftp_fs_close(fd), 0);
    CHECK(!stamped("/up.bin", T_SRC));

    // By path, on a file and a directory.
    CHECK_EQ(sftp_fs_settime("/up.bin", T_SRC + 2), 0);
    CHECK(stamped("/up.bin", T_SRC + 2));
    CHECK(f_mkdir("/dir") == FR_OK);
    CHECK_EQ(sftp_fs_settime("/dir", T_SRC), 0);
    CHECK(stamped("/dir", T_SRC));
    fsck_disk_unmount();
    fsck_disk_free(d);
}

static void sizes(BYTE fmt) {
    fsck_disk_t *d = card(fmt);
    CHECK(fsck_disk_put_file("/f.bin", 100000, 1));
    CHECK_EQ(sftp_fs_truncate("/f.bin", 10), 0);
    CHECK_EQ(size_of("/f.bin"), 10);
    CHECK_EQ(sftp_fs_truncate("/f.bin", 70000), 0);         // extended with zeros
    CHECK_EQ(size_of("/f.bin"), 70000);
    FIL f;
    UINT n;
    unsigned char buf[16];
    CHECK(f_open(&f, "/f.bin", FA_READ) == FR_OK);
    CHECK(f_lseek(&f, 69990) == FR_OK);
    CHECK(f_read(&f, buf, sizeof(buf), &n) == FR_OK);
    CHECK_EQ(n, 10);
    for (UINT i = 0; i < n; i++)
        CHECK_EQ(buf[i], 0);
    CHECK(f_close(&f) == FR_OK);

    int fd = sftp_fs_open("/f.bin", FA_READ | FA_WRITE);
    CHECK_EQ(sftp_fs_ftruncate(fd, 0), 0);
    CHECK_EQ(sftp_fs_close(fd), 0);
    CHECK_EQ(size_of("/f.bin"), 0);
    fsck_disk_unmount();
    fsck_disk_free(d);
}

TEST(exfat_scp_upload_keeps_the_time) { scp_upload_keeps_the_time(FM_EXFAT); }
TEST(exfat_sizes) { sizes(FM_EXFAT); }

TEST_MAIN(
    fs_init(&fs_fat_backend);   // the helpers on the layer (files.c, samepath.c) reach FatFs
    RUN(exfat_scp_upload_keeps_the_time);
    RUN(exfat_sizes);
)
