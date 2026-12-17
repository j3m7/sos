// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// wolfSSH's SFTP server (src/wolfsftp.c in wolfSSH) with SOS's file functions.
//
// wolfSSH is built with its user file system (WOLFSSH_USER_FILESYSTEM, config/user_settings.h):
// with NO_FILESYSTEM as well, wolfssh/port.h then defines no file macro at all, and this file
// defines every one wolfsftp.c uses, before it includes wolfsftp.c. Everything goes through the
// file layer (src/fs), as the credential of the session being served (sftp_fs.h, users.md §7):
// files and the changes by way of src/ssh/sftp_fs.c (positioned reads and writes, overwriting,
// the write check: what wolfSSH's FatFs port, used until #1196, got wrong), directories and
// attributes from here. Every change also passes the layer's write rule, fs_may_change(), in
// sftp_fs.c.
//
// What a client sees is what the FatFs port showed (listing, attributes, sizes, times, status
// codes), with two changes the user decided on 2026-12-12 (ext4.md §8, SFTP), as the layer has
// no FAT attributes and no "no date" apart from 0 (over FatFs; over ext4 0 is 1970-01-01, a
// date: fs_dated()): see sftp_attrs() below.

#include <errno.h>
#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssh/ssh.h>
#include <wolfssh/internal.h>
#include <wolfssh/wolfsftp.h>

#include "fs/fs.h"
#include "ssh/sftp_fs.h"
#include "time/timeconv.h"

#ifndef WOLFSSH_USER_FILESYSTEM
#error "wolfSSH's SFTP server is built with its user file system (config/user_settings.h)"
#endif

// --- what port.h's own ports define ------------------------------------------------------------

// The guess port.h makes without autoconf (its SFTP block, which NO_FILESYSTEM leaves out). Only
// the client's get and put read it.
#ifndef SIZEOF_OFF_T
#if defined(SIZEOF_LONG) && SIZEOF_LONG == 8
#define SIZEOF_OFF_T 8
#else
#define SIZEOF_OFF_T 4
#endif
#endif

// port.h's, from the same block: the two words of a split file offset as one value (SETSTAT's
// and FSETSTAT's sizes; reads and writes take the two words to sftp_fs.c).
static inline int wResolveOffset(const unsigned int *shortOffset, word64 maxOffset,
                                 word64 *offset) {
    word64 combined;
    if (shortOffset == NULL || offset == NULL)
        return -1;
    combined = ((word64)shortOffset[1] << 32) | (word64)shortOffset[0];
    if (combined > maxOffset)
        return -1;
    *offset = combined;
    return 0;
}

// --- files: sftp_fs.c --------------------------------------------------------------------------

#define WFD int
#define WOLFSSH_O_RDONLY            SFTP_FS_READ
#define WOLFSSH_O_WRONLY            SFTP_FS_WRITE
#define WOLFSSH_O_RDWR              (SFTP_FS_READ | SFTP_FS_WRITE)
#define WOLFSSH_O_CREAT             SFTP_FS_CREAT
#define WOLFSSH_O_TRUNC             SFTP_FS_TRUNC
#define WOLFSSH_O_APPEND            SFTP_FS_APPEND
#define WOLFSSH_O_EXCL              SFTP_FS_EXCL    // the FatFs port's was 0: lost (#521, F118)
#define WOPEN(fs, f, m, p)          sftp_fs_open((f), (m))
#define WPREAD(fs, fd, b, s, o)     sftp_fs_pread((fd), (b), (s), (o))
#define WPWRITE(fs, fd, b, s, o)    sftp_fs_pwrite((fd), (b), (s), (o))
#define WCLOSE(fs, fd)              sftp_fs_close((fd))
// Changes go through the write rule (fs_may_change(), in sftp_fs.c) and report failures as
// wolfsftp.c expects (the FatFs port returned FatFs codes, > 0 on failure, where it tests for < 0).
#define WREMOVE(fs, p)              sftp_fs_remove((p))
#define WRENAME(fs, o, n)           sftp_fs_rename((o), (n))
#define WMKDIR(fs, p, m)            sftp_fs_mkdir((p))      // no mode on the card yet
#define WRMDIR(fs, p)               sftp_fs_rmdir((p))
// The start directory when the server has set none. Never asked: pico-sshd's server.c sets "/"
// for every session (wolfSSH_SFTP_SetDefaultPath()), and the layer has no current directory.
#define WGETCWD(fs, r, rSz)         sftp_getcwd((r), (rSz))
static char *sftp_getcwd(char *r, size_t rSz) {
    if (rSz < 2)
        return NULL;
    memcpy(r, "/", 2);
    return r;
}

// SOS serves SFTP and runs no SFTP client: wolfSSH's client get and put (wolfSSH_SFTP_Get(),
// _Put()) are compiled and never called, so never linked. Their local file fails at the open.
#define WFILE                       int
#define WFOPEN(fs, f, fn, m)        ((void)(f), (void)(fn), (void)(m), -1)
#define WFCLOSE(fs, f)              ((void)(f))
#define WFREAD(fs, b, s, a, f)      ((void)(b), (void)(s), (void)(a), (void)(f), 0)
#define WFWRITE(fs, b, s, a, f)     ((void)(b), (void)(s), (void)(a), (void)(f), 0)
#define WFSEEK(fs, s, o, w)         ((void)(s), (void)(o), (void)(w), -1)

// Attribute changes (SETSTAT, FSETSTAT, #676): sizes and modification times are set; owner and
// permission changes are accepted and ignored (FAT has neither), once the path has passed
// the write rule (fs_may_change()). See src/ssh/sftp_fs.h.
#define WTRUNCATE(fs, f, sz)        sftp_fs_truncate((f), (sz))
#define WFTRUNCATE(fs, fd, sz)      sftp_fs_ftruncate((fd), (sz))
#define WSETTIME(fs, f, a, m)       sftp_fs_settime((f), (m))
#define WFSETTIME(fs, fd, a, m)     sftp_fs_fsettime((fd), (m))
#define WCHOWN(fs, f, u, g)         sftp_fs_setstat_check((f))
#define WFCHOWN(fs, fd, u, g)       sftp_fs_fsetstat_check((fd))
// Permissions: these stand in for wolfsftp.c's SFTP_SetMode() and SFTP_SetModeHandle() (which
// would call a chmod). The FatFs port's ff_chmod() turned a mode of exactly 0444 into FAT's
// read-only flag, which SOS's commands don't show or honour; it was never used.
#define WOLFSSH_SFTP_SETMODE
#define WOLFSSH_SFTP_SETMODEHANDLE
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

// --- directories: the file layer ---------------------------------------------------------------

// An open directory handle. wolfSSH opens a WDIR on its stack and then copies it into its list
// of handles, and a layer handle must not move while it is open (the layer knows it by its
// address): so a WDIR is a pointer to this, on the heap from OPENDIR to CLOSE. The entry
// fs_readdir() last gave is kept here too, off the stack, with the name wolfsftp.c reads.
struct dirent {
    const char *d_name;                 // wolfsftp.c reads only this: its strlen and bytes
};

typedef struct {
    fs_dir_t dir;
    fs_stat_t st;                       // the entry last read
    struct dirent ent;                  // ent.d_name is st.name
} sftp_dir_t;

#define WDIR sftp_dir_t *

// Directory handles are counted per session and in all (sftp_fs.h). Every use in wolfsftp.c is
// inside a function with the session at hand as `ssh` (OPENDIR, CLOSE, the end of the session).
// OPENDIR closes nothing after a failed open: the block is freed here then.
static int sftp_opendir(sftp_dir_t **d, const char *path, const void *session) {
    sftp_dir_t *nd = WMALLOC(sizeof(*nd), NULL, DYNTYPE_SFTP);
    *d = nd;
    if (!nd)
        return -1;
    memset(nd, 0, sizeof(*nd));
    if (sftp_fs_opendir(&nd->dir, path, session) != 0) {
        WFREE(nd, NULL, DYNTYPE_SFTP);
        *d = NULL;
        return -1;
    }
    return 0;
}

static int sftp_closedir(sftp_dir_t **d, const void *session) {
    sftp_dir_t *od = *d;
    if (!od)
        return -1;
    int r = sftp_fs_closedir(&od->dir, session);
    WFREE(od, NULL, DYNTYPE_SFTP);
    *d = NULL;
    return r;
}

// The next entry, or NULL: at the end with errno left alone, on a failure with errno set, which
// wolfsftp.c (under WOLFSSH_SFTP_ERRNO) answers with FAILURE, as the FatFs port's f_readdir()
// failure was answered; the end is EOF, as before.
static struct dirent *sftp_readdir(sftp_dir_t *d) {
    if (!d) {
        errno = EBADF;
        return NULL;
    }
    // A directory opened while the session's login was good is read no further once it isn't:
    // the handle carries no credential of its own, so the session being served is asked again.
    if (!sftp_fs_cred()) {
        errno = EACCES;
        return NULL;
    }
    if (fs_readdir(&d->dir, &d->st) != FS_OK) {
        errno = EIO;
        return NULL;
    }
    if (!d->st.name[0])
        return NULL;
    d->ent.d_name = d->st.name;
    return &d->ent;
}

#define WOPENDIR(fs, h, c, d)       sftp_opendir((c), (d), ssh)
#define WCLOSEDIR(fs, d)            sftp_closedir((d), ssh)
#define WREADDIR(fs, d)             sftp_readdir(*(d))
#define WOLFSSH_SFTP_ERRNO
// Asked by OPENDIR before it opens (the patched wolfsftp.c): a directory over the limits is
// refused with FAILURE, as at wolfSSH's own cap, not as a directory that couldn't be opened.
#define WOLFSSH_SFTP_DIRS_FULL(ssh) sftp_fs_dirs_full(ssh)

// --- attributes: the file layer ----------------------------------------------------------------

// What the FatFs port's SetAttrTime() made of a FAT date of 0 (none yet: exFAT clears the date
// and the time while a file is created or emptied): mktime() of 1979-11-30 00:00 UTC. The board
// keeps UTC (src/time/utc_libc.c), where the layer's times are the same as mktime()'s.
#define SFTP_NO_DATE 312768000u

// An entry's attributes as the FatFs port gave them: the size's low 32 bits only (its high word
// was always 0), permissions and the modification time, which is the access time too.
//
// Changed on the user's decision of 2026-12-12 (ext4.md §8, SFTP), as the layer has no FAT
// attributes and only 0 for "no date":
//   - every file is 0100755 (-rwxr-xr-x). The port made a file 0100000, then added 0755 with the
//     archive bit and 0444 with the read-only or system bit: what every file SOS or a computer
//     writes has, the archive bit, gives 0100755; a file without it listed as ---------- or
//     -r--r--r--. Directories are 040755, as before whatever their bits.
//   - no date is SFTP_NO_DATE, which the port gave when the time was 0 too (always, from
//     exFAT); a date of 0 with a time gave that time on 1979-11-30. Over FatFs only: over ext4
//     a time of 0 is a date, 1970-01-01, sent as it is (fs_dated(); decision of 2026-12-14).
static void sftp_attrs(const fs_stat_t *st, WS_SFTP_FILEATRB *atr) {
    WMEMSET(atr, 0, sizeof(WS_SFTP_FILEATRB));
    atr->flags = WOLFSSH_FILEATRB_SIZE | WOLFSSH_FILEATRB_PERM | WOLFSSH_FILEATRB_TIME;
    atr->sz[0] = (word32)st->size;
    atr->sz[1] = 0;
    atr->per = st->kind == FS_KIND_DIR ? 040755 : 0100755;
    atr->mtime = fs_dated(st->mtime) ? (word32)st->mtime : SFTP_NO_DATE;   // ext4: 0 is 1970
    atr->atime = atr->mtime;
}

// fs_stat() for the attributes. Its fs_stat_t (288 bytes) is one static, not on the stack of the
// listing's chain (wolfsftp.c's readdir frame already holds two paths) nor a heap block (which
// could fail where the FatFs port's stat couldn't): SFTP runs on core 0, one request at a time,
// and nothing here is reentered.
static int sftp_stat(const char *path, WS_SFTP_FILEATRB *atr) {
    static fs_stat_t st;
    const fs_cred_t *who = sftp_fs_cred();      // the session being served (sftp_fs.h)
    if (!who || fs_stat(who, path, &st) != FS_OK)
        return WS_BAD_FILE_E;
    sftp_attrs(&st, atr);
    return WS_SUCCESS;
}

// STAT, LSTAT, a listing's entries. As the FatFs port: a name whose next to last character is
// ':', and "/" (any name under 3 characters that starts with '/', which takes in a one-letter
// name at the root), are a directory with no size or time, unread.
static int SFTP_GetAttributes(void *fs, const char *fileName, WS_SFTP_FILEATRB *atr,
                              byte noFollow, void *heap) {
    int sz = (int)WSTRLEN(fileName);
    (void)fs;
    (void)noFollow;                     // the layer follows no link (ext4.md §4.7)
    (void)heap;
    WMEMSET(atr, 0, sizeof(WS_SFTP_FILEATRB));
    if ((sz > 2 && fileName[sz - 2] == ':') || (sz < 3 && fileName[0] == WS_DELIM)) {
        atr->flags |= WOLFSSH_FILEATRB_PERM;
        atr->per |= 040000;
        return WS_SUCCESS;
    }
    return sftp_stat(fileName, atr);
}

// FSTAT: by the name the handle was opened with, as the FatFs port, with no special names.
static int SFTP_GetAttributes_Handle(WOLFSSH *ssh, WFD fd, char *name, WS_SFTP_FILEATRB *atr) {
    (void)ssh;
    (void)fd;
    if (name == NULL || atr == NULL)
        return WS_FATAL_ERROR;
    if (sftp_stat(name, atr) != WS_SUCCESS)    // as the port: atr untouched on a failure
        return WS_FATAL_ERROR;
    return WS_SUCCESS;
}

#ifndef PRINTF
#define PRINTF(...) ((void)0)
#endif

// wolfSSH's src/wolfsftp.c with SOS's patches, made in the build directory (SOS_WOLFSFTP_C, set
// by cmake/wolfssh_patch.cmake).
#include SOS_WOLFSFTP_C
