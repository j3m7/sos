// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// File functions for wolfSSH's SFTP server (see src/ssh/sftp_wolf.c), on the SD card through the
// file layer (src/fs), as the credential of the session being served (docs/design/users.md §7).

#ifndef SOS_SFTP_FS_H
#define SOS_SFTP_FS_H

#include <stdbool.h>
#include <stdint.h>

#include "fs/fs.h"

// The open flags wolfSSH builds from the SFTP request (sftp_wolf.c's WOLFSSH_O_*): the values of
// FatFs's FA_* flags, as wolfSSH's FatFs port had them, so that their combinations mean what they
// meant (tests/test_sftp_fs.c passes FA_* names and checks they match). CREAT is FA_CREATE_NEW |
// FA_OPEN_ALWAYS and TRUNC FA_CREATE_ALWAYS, as in the port, and APPEND holds FA_OPEN_ALWAYS's
// bit too; sftp_fs.c turns them into the layer's FS_O_* flags.
#define SFTP_FS_READ    0x01            // FA_READ
#define SFTP_FS_WRITE   0x02            // FA_WRITE
#define SFTP_FS_CREAT   0x14            // FA_CREATE_NEW | FA_OPEN_ALWAYS
#define SFTP_FS_TRUNC   0x08            // FA_CREATE_ALWAYS
#define SFTP_FS_APPEND  0x30            // FA_OPEN_APPEND
// The SFTP EXCL open flag, in a bit no FA_* uses (they end at 0x30): wolfSSH's FatFs port mapped
// it to FA_OPEN_EXISTING, 0, so it was lost (#521).
#define SFTP_FS_EXCL 0x40

// A write past the end leaves a gap, which SFTP says reads as zeros. FatFs's extending seek
// allocated clusters without writing them (and without TRIM), so the gap read back whatever the
// card held there before, deleted files included: it is written with zeros instead, up to this
// much; a larger gap is refused (#521, audit F116). Clients write in order; only a resumed or odd
// transfer leaves one at all.
#define SFTP_FS_GAP_MAX (1024 * 1024)

// The session being served. wolfSSH's file calls carry none, so the SSH server (sshd.c) names it
// around each SFTP step: its user's uid, and whether its login is still valid (a key listed for
// that user, checked at the start of the step). Every call in a step is then made as that user's
// credential (files_cred_of(uid): no shell), and fails in a step
// for a login that isn't valid. With none named the calls are made as FS_USER, the unprivileged
// credential. One step at a time: the server serves one session at a time, from the main loop.
void sftp_fs_serving(uint16_t uid, bool login_valid);
void sftp_fs_serving_end(void);
// A change to a protected path (path_is_protected(): /var/conf, /sys and the like) by a root session
// being served is reported to this function, for the record of changes
// (users.md §8.4): what was done ("opened to write": the open is the last point at which the
// file is known, what is written to it is not; "removed", "renamed", "renamed into", "made
// directory", "removed directory"), the path, and for a rename the other end (else NULL). A rename
// is reported once, with the protected end first: "renamed" has the path it left and `to` the one
// it went to; "renamed into" a protected destination, and `to` the source it came from (from a
// path that is not protected, or from a protected one: the destination first when both are).
// sshd.c sets it; with none set nothing is reported.
typedef void (*sftp_fs_change_fn)(const char *what, const char *path, const char *to);
void sftp_fs_set_change_hook(sftp_fs_change_fn fn);
// The credential the calls are made with now: the session's, FS_USER with none named, NULL for a
// session whose login isn't valid (nothing is served then).
const fs_cred_t *sftp_fs_cred(void);

// A layer refusal for want of a right (FS_ACCES, FS_NOEXEC): the calls below return WS_PERMISSIONS
// for it, which the patched wolfsftp.c (wolfsftp-permission-denied.patch) answers with
// SSH_FX_PERMISSION_DENIED, where any other failure stays -1 ("no such file" for an opendir, a
// plain failure for the rest).
bool sftp_fs_refused(fs_err_t err);

// `flags` are the SFTP_FS_* above. Returns a descriptor, or -1 (WS_PERMISSIONS: refused for want
// of a right). Each open file is a heap block
// (the layer's fs_file_t), at most SFTP_MAX_OPEN with the directory handles (sftp_fs.c).
int sftp_fs_open(const char *path, int flags);
// The same, where a file the open makes takes `mode` (the client's, 0644 when it sent none) under
// the mask: made private (0600), then widened to it (permissions.md §3). A file that is there
// keeps its mode. sftp_fs_open() is this with 0644.
int sftp_fs_open_mode(const char *path, int flags, unsigned mode);
// Read/write at `offset` (the SFTP request's: two words, low first, as wolfSSH's word32[2]);
// bytes done, or -1.
int sftp_fs_pread(int fd, unsigned char *buf, int len, const unsigned int *offset);
int sftp_fs_pwrite(int fd, const unsigned char *buf, int len, const unsigned int *offset);
int sftp_fs_close(int fd);
// Directory handles (OPENDIR, CLOSE), opened through the file layer as the session's credential.
// Each holds one of the layer's handle records (FS_HANDLES, fs.h) while open, so they are
// counted: SFTP_MAX_DIRS_SESSION per session (`session` names it: wolfSSH's WOLFSSH), and
// SFTP_MAX_DIRS in all, within SFTP_MAX_OPEN with the open files (sftp_fs.c). opendir returns 0, or
// -1 (refused, or the layer failed); closedir gives one of the session's places back. The handle
// stays where it was opened until it is closed (the layer knows it by its address): sftp_wolf.c
// keeps it in a heap block of its own. dirs_full is true when one more of `session`'s would be
// refused by a limit: wolfSSH (the patched wolfsftp.c) asks it before opening, and refuses with
// FAILURE "Too Many Open Directory Handles".
bool sftp_fs_dirs_full(const void *session);
int sftp_fs_opendir(fs_dir_t *dir, const char *path, const void *session);  // or WS_PERMISSIONS
// STAT and LSTAT: the layer's fs_stat() as the session's credential. 0, WS_PERMISSIONS for a refusal,
// or -1.
int sftp_fs_stat(const char *path, fs_stat_t *st);
// FSTAT: of the open file, whatever its name is by now (fs_fstat()). 0 or -1.
int sftp_fs_fstat(int fd, fs_stat_t *st);
// SFTP's one stat buffer, for a caller that makes no other of these calls while it reads it.
fs_stat_t *sftp_fs_scratch(void);
int sftp_fs_closedir(fs_dir_t *dir, const void *session);
int sftp_fs_dirs_open(void);        // directory handles open, all sessions (tests)

// remove and rename: 0, WS_PERMISSIONS for a refusal, or -1.
int sftp_fs_remove(const char *path);
int sftp_fs_rename(const char *from, const char *to);
int sftp_fs_mkdir(const char *path);
// mkdir with the client's mode (0755 when it sent none), under the mask, as sftp_fs_open_mode().
int sftp_fs_mkdir_mode(const char *path, unsigned mode);
int sftp_fs_rmdir(const char *path);

// SETSTAT and FSETSTAT (sftp_wolf.c, #676). Sizes, modes, owners and modification times are set;
// access times are accepted and ignored (one time per entry). Every one is the layer's own test
// of owners and modes for the path (a handle's: the one it was opened with), and the path must
// exist as an entry: not the root, nor a path ending in "." or "..". Each returns 0, or -1 on
// failure. A mode is the owner's and root's to set, exactly as sent (an explicit chmod widens
// past the mask); an owner root's alone, but the owner and group the file has pass for anyone.
// Root's changes of owner are recorded, and of a mode where the file isn't root's or its path is
// protected (users.md §8.4, groups.md §5).
// The checks alone: an entry there.
int sftp_fs_setstat_check(const char *path);
int sftp_fs_fsetstat_check(int fd);
int sftp_fs_chmod(const char *path, unsigned mode);
int sftp_fs_fchmod(int fd, unsigned mode);
int sftp_fs_chown(const char *path, uint32_t uid, uint32_t gid);
int sftp_fs_fchown(int fd, uint32_t uid, uint32_t gid);
// To `size` bytes: shorter cuts the file; longer adds zeros, up to SFTP_FS_GAP_MAX.
int sftp_fs_truncate(const char *path, uint64_t size);
int sftp_fs_ftruncate(int fd, uint64_t size);
// The modification time (Unix time). A handle's file is synced first, so its close doesn't stamp
// it again; a later write does, as on Unix. A time the card can't hold (fs_time_ok(): after
// 2038) is accepted and leaves the date as it was.
int sftp_fs_settime(const char *path, uint32_t mtime);
int sftp_fs_fsettime(int fd, uint32_t mtime);

#endif
