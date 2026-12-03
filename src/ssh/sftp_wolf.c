// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// wolfSSH's SFTP server (src/wolfsftp.c in wolfSSH) with SOS's file functions.
//
// wolfSSH's FatFs port (wolfssh/port.h) maps file I/O to ff_open/ff_pread/ff_pwrite/ff_close,
// which ignore the request's file offset (any out-of-order or resumed transfer reads or writes
// the wrong place), keep a static pool of open files, and turn "create" into FA_CREATE_NEW
// (overwriting an existing file fails); its remove and rename return FatFs codes, which the
// callers read as success when they fail. port.h has include guards, so including it first and
// then redefining those macros makes wolfsftp.c use src/ssh/sftp_fs.c instead. The one patch to
// wolfsftp.c is for attribute changes (below). Every change also passes files_write_allowed()
// (src/files/files.h).

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssh/ssh.h>
#include <wolfssh/internal.h>
#include <wolfssh/wolfsftp.h>

#include "ssh/sftp_fs.h"

#undef WOLFSSH_O_EXCL
#define WOLFSSH_O_EXCL              SFTP_FS_EXCL    // the port's is 0: lost (#521, F118)
#undef WOPEN
#undef WPREAD
#undef WPWRITE
#undef WCLOSE
#undef WREMOVE
#undef WRENAME
#undef WMKDIR
#undef WRMDIR
#undef WOPENDIR
#undef WCLOSEDIR
#define WOPEN(fs, f, m, p)          sftp_fs_open((f), (m))
#define WPREAD(fs, fd, b, s, o)     sftp_fs_pread((fd), (b), (s), (o))
#define WPWRITE(fs, fd, b, s, o)    sftp_fs_pwrite((fd), (b), (s), (o))
#define WCLOSE(fs, fd)              sftp_fs_close((fd))
// Changes go through files_write_allowed() (src/files/files.h) and report failures as wolfsftp.c
// expects (the port returned FatFs codes, > 0 on failure, where it tests for < 0).
#define WREMOVE(fs, p)              sftp_fs_remove((p))
#define WRENAME(fs, o, n)           sftp_fs_rename((o), (n))
#define WMKDIR(fs, p, m)            sftp_fs_mkdir((p))
#define WRMDIR(fs, p)               sftp_fs_rmdir((p))
// Directory handles are counted per session and in all (sftp_fs.h). Every use in wolfsftp.c is
// inside a function with the session at hand as `ssh` (OPENDIR, CLOSE, the end of the session).
#define WOPENDIR(fs, h, c, d)       sftp_fs_opendir((c), (d), ssh)
#define WCLOSEDIR(fs, d)            sftp_fs_closedir((d), ssh)
// Asked by OPENDIR before it opens (the patched wolfsftp.c): a directory over the limits is
// refused with FAILURE, as at wolfSSH's own cap, not as a directory that couldn't be opened.
#define WOLFSSH_SFTP_DIRS_FULL(ssh) sftp_fs_dirs_full(ssh)
// Attribute changes (SETSTAT, FSETSTAT): wolfSSH 1.6.0 compiles them out for FatFs, so every one
// failed and every scp upload printed "remote fsetstat: Failure" (#676). The patched wolfsftp.c
// (cmake/wolfsftp_patch.cmake) brings them back under WOLFSSH_FATFS_SETSTAT, with these: sizes
// and modification times are set; owner and permission changes are accepted and ignored (FAT has
// neither), once the path has passed files_write_allowed(). See src/ssh/sftp_fs.h.
#define WOLFSSH_FATFS_SETSTAT
#define WTRUNCATE(fs, f, sz)        sftp_fs_truncate((f), (sz))
#define WFTRUNCATE(fs, fd, sz)      sftp_fs_ftruncate((fd), (sz))
#define WSETTIME(fs, f, a, m)       sftp_fs_settime((f), (m))
#define WFSETTIME(fs, fd, a, m)     sftp_fs_fsettime((fd), (m))
#define WCHOWN(fs, f, u, g)         sftp_fs_setstat_check((f))
#define WFCHOWN(fs, fd, u, g)       sftp_fs_fsetstat_check((fd))
// Permissions: wolfsftp.c's SFTP_SetMode() and SFTP_SetModeHandle() are left out for FatFs, so
// these stand in for them (the port's ff_chmod() would turn a mode of exactly 0444 into FAT's
// read-only flag, which SOS's commands don't show or honour).
static int SFTP_SetMode(void *fs, char *name, word32 mode) {
    (void)fs;
    (void)mode;
    return sftp_fs_setstat_check(name) == 0 ? WS_SUCCESS : WS_BAD_FILE_E;
}
static int SFTP_SetModeHandle(void *fs, WFD handle, word32 mode) {
    (void)fs;
    (void)mode;
    return sftp_fs_fsetstat_check(handle) == 0 ? WS_SUCCESS : WS_BAD_FILE_E;
}

#ifndef PRINTF
#define PRINTF(...) ((void)0)       // the port's unused ff_open() traces with it
#endif

// wolfSSH's src/wolfsftp.c with SOS's patch, made in the build directory (SOS_WOLFSFTP_C, set by
// cmake/wolfsftp_patch.cmake).
#include SOS_WOLFSFTP_C
