// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What an SFTP RMDIR or REMOVE with an empty path does to the card. wolfSSH resolves "" against
// the session's start path, which server.c sets to "/", so the request reaches
// sftp_fs_rmdir("/") or sftp_fs_remove("/") (test_wolfssh_host checks that resolution). Upstream
// wolfSSH on a POSIX filesystem removes its (empty) start directory for RMDIR "" (#296). Here
// the real src/ssh/sftp_fs.c and src/files/files.c run over real FatFs (ff.c, built for the host)
// on a RAM disk, FAT32 and exFAT: both calls must fail and leave the card as it was. "/" is not a
// protected path, so the guard is FatFs itself (f_unlink() refuses the root: FR_INVALID_NAME).

#include <stdarg.h>
#include <stdint.h>

#include "ff.h"
#include "f_util.h"
#include "pico/stdlib.h"

#include "files/path.h"
#include "files/sdcard.h"
#include "shell/shell.h"
#include "ssh/sftp_fs.h"
#include "fsck_disk.h"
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
void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) { (void)sh; (void)step; (void)arg; }

// --- helpers -------------------------------------------------------------------------------------

#define SECTORS (1u << 18)      // 128 MB

static bool exists(const char *path) {
    FILINFO fi;
    return f_stat(path, &fi) == FR_OK;
}

static bool root_listable(void) {
    DIR d;
    if (f_opendir(&d, "/") != FR_OK)
        return false;
    f_closedir(&d);
    return true;
}

// A card with a file and an empty directory at the root, mounted; the snapshot marks it.
static fsck_disk_t *card(BYTE fmt) {
    fsck_disk_t *d = fsck_disk_format(SECTORS, fmt, 1, 0);
    CHECK(d != NULL);
    CHECK(fsck_disk_mount(d));
    CHECK(fsck_disk_put_file("/keep.txt", 100, 1));
    CHECK(f_mkdir("/empty") == FR_OK);
    fsck_disk_unmount();
    fsck_disk_snapshot(d);
    CHECK(fsck_disk_mount(d));
    return d;
}

// --- tests ---------------------------------------------------------------------------------------

static void empty_path_changes_nothing(BYTE fmt) {
    fsck_disk_t *d = card(fmt);

    // "/" is not a protected path: what refuses it is FatFs, which won't unlink the root.
    CHECK(!path_is_protected("/"));
    CHECK_EQ(f_unlink("/"), FR_INVALID_NAME);
    CHECK(sftp_fs_rmdir("/") != 0);         // RMDIR ""
    CHECK(sftp_fs_remove("/") < 0);         // REMOVE ""
    CHECK(root_listable());
    CHECK(exists("/keep.txt"));
    CHECK(exists("/empty"));

    fsck_disk_unmount();
    CHECK(fsck_disk_changed(d, NULL, 0) == 0);  // not a sector written

    // The control: the same calls do remove what a real path names.
    CHECK(fsck_disk_mount(d));
    CHECK(sftp_fs_rmdir("/empty") == 0);
    CHECK(!exists("/empty"));
    CHECK(sftp_fs_remove("/keep.txt") == 0);
    CHECK(!exists("/keep.txt"));
    fsck_disk_unmount();
    fsck_disk_free(d);
}

// The same calls on an empty card: the root is still not removable, even with nothing in it.
static void empty_card(BYTE fmt) {
    fsck_disk_t *d = fsck_disk_format(SECTORS, fmt, 1, 0);
    CHECK(d != NULL);
    fsck_disk_snapshot(d);
    CHECK(fsck_disk_mount(d));

    CHECK(sftp_fs_rmdir("/") != 0);
    CHECK(sftp_fs_remove("/") < 0);
    CHECK(root_listable());

    fsck_disk_unmount();
    CHECK(fsck_disk_changed(d, NULL, 0) == 0);
    fsck_disk_free(d);
}

TEST(fat32_empty_path_changes_nothing) { empty_path_changes_nothing(FM_FAT32); }
TEST(exfat_empty_path_changes_nothing) { empty_path_changes_nothing(FM_EXFAT); }
TEST(fat32_empty_card_root_stays) { empty_card(FM_FAT32); }
TEST(exfat_empty_card_root_stays) { empty_card(FM_EXFAT); }

TEST_MAIN(
    RUN(fat32_empty_path_changes_nothing);
    RUN(exfat_empty_path_changes_nothing);
    RUN(fat32_empty_card_root_stays);
    RUN(exfat_empty_card_root_stays);
)
