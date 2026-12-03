// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// File functions for wolfSSH's SFTP server (see src/ssh/sftp_wolf.c), on the SD card (FatFs).

#ifndef SOS_SFTP_FS_H
#define SOS_SFTP_FS_H

#include <stdbool.h>
#include <stdint.h>

#include "ff.h"

// The SFTP EXCL open flag, in a bit no FA_* uses (they end at 0x30): wolfSSH's port maps it to
// FA_OPEN_EXISTING, 0, so it was lost (sftp_wolf.c redefines WOLFSSH_O_EXCL to this; #521).
#define SFTP_FS_EXCL 0x40

// A write past the end leaves a gap, which SFTP says reads as zeros. FatFs's extending seek
// allocates clusters without writing them (and without TRIM), so the gap would read back
// whatever the card held there before, deleted files included: it is written with zeros
// instead, up to this much; a larger gap is refused (#521, audit F116). Clients write in
// order; only a resumed or odd transfer leaves one at all.
#define SFTP_FS_GAP_MAX (1024 * 1024)

// `flags` are wolfSSH's WOLFSSH_O_* for FatFs (FA_* bits, and SFTP_FS_EXCL). Returns a
// descriptor, or -1.
int sftp_fs_open(const char *path, int flags);
// Read/write at `offset` (the SFTP request's: two words, low first, as wolfSSH's word32[2]);
// bytes done, or -1.
int sftp_fs_pread(int fd, unsigned char *buf, int len, const unsigned int *offset);
int sftp_fs_pwrite(int fd, const unsigned char *buf, int len, const unsigned int *offset);
int sftp_fs_close(int fd);
// Directory handles (OPENDIR, CLOSE). Each holds a FatFs lock slot while open, so they are
// counted: SFTP_MAX_DIRS_SESSION per session (`session` names it: wolfSSH's WOLFSSH), and
// SFTP_MAX_DIRS in all, within SFTP_MAX_OPEN with the open files (sftp_fs.c). opendir returns 0,
// or -1 (refused, or FatFs failed); closedir gives one of the session's places back. wolfSSH
// copies the DIR after the open: the one closed may be another copy of it. dirs_full is true when
// one more of `session`'s would be refused by a limit: wolfSSH (the patched wolfsftp.c) asks it
// before opening, and refuses with FAILURE "Too Many Open Directory Handles".
bool sftp_fs_dirs_full(const void *session);
int sftp_fs_opendir(DIR *dir, const char *path, const void *session);
int sftp_fs_closedir(DIR *dir, const void *session);
int sftp_fs_dirs_open(void);        // directory handles open, all sessions (tests)

int sftp_fs_remove(const char *path);
int sftp_fs_rename(const char *from, const char *to);
int sftp_fs_mkdir(const char *path);
int sftp_fs_rmdir(const char *path);

// SETSTAT and FSETSTAT (sftp_wolf.c, #676). FAT keeps one time per entry, the modification time,
// and has no owner or Unix permissions: sizes and modification times are set; owner and
// permission changes, and access times, are accepted and ignored. Every one passes
// files_write_allowed() for the path (a handle's: the one it was opened with), and the path must
// exist. Each returns 0, or -1 on failure.
int sftp_fs_setstat_check(const char *path);    // for an owner or permission change
int sftp_fs_fsetstat_check(int fd);
// To `size` bytes: shorter cuts the file; longer adds zeros, up to SFTP_FS_GAP_MAX.
int sftp_fs_truncate(const char *path, uint64_t size);
int sftp_fs_ftruncate(int fd, uint64_t size);
// The modification time (Unix time). A handle's file is synced first, so its close doesn't stamp
// it again; a later write does, as on Unix. A time FAT can't hold (before 1980) is accepted and
// leaves the date as it was.
int sftp_fs_settime(const char *path, uint32_t mtime);
int sftp_fs_fsettime(int fd, uint32_t mtime);

#endif
