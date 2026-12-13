// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// File functions for wolfSSH's SFTP server on the SD card. Compared with wolfSSH's FatFs port:
// reads and writes go to the requested offset, "create" doesn't fail on an existing file, open
// files are allocated as needed (and count as busy for `sd format`/`sd unmount`), and a file being
// written is synced about once a second (files_sync_if_due()), so `ls` shows an upload's progress
// and a reset loses at most the last second of it.

#include "ssh/sftp_fs.h"

#include <stdlib.h>
#include <string.h>

#include "pico/stdlib.h"

#include "ff.h"

#include "core/heaptag.h"
#include "files/files.h"
#include "files/samepath.h"
#include "time/timeconv.h"

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssh/error.h>              // WS_PERMISSIONS

// sftp_fs.h's open flags are FatFs's, as wolfSSH's FatFs port passed them.
_Static_assert(SFTP_FS_READ == FA_READ && SFTP_FS_WRITE == FA_WRITE, "SFTP_FS_READ, _WRITE");
_Static_assert(SFTP_FS_CREAT == (FA_CREATE_NEW | FA_OPEN_ALWAYS), "SFTP_FS_CREAT");
_Static_assert(SFTP_FS_TRUNC == FA_CREATE_ALWAYS && SFTP_FS_APPEND == FA_OPEN_APPEND,
               "SFTP_FS_TRUNC, _APPEND");
_Static_assert(!(SFTP_FS_EXCL & (FA_READ | FA_WRITE | FA_CREATE_NEW | FA_CREATE_ALWAYS |
                                 FA_OPEN_ALWAYS | FA_OPEN_APPEND)), "SFTP_FS_EXCL");

#define SFTP_MAX_OPEN 8         // across all SFTP sessions (FatFs allows FF_FS_LOCK = 16 in all)
// Directory handles hold a FatFs lock slot too, and count in the same SFTP_MAX_OPEN with the
// files. A client can't fill it with listings: at most this many in all, and per session.
#define SFTP_MAX_DIRS 4
#define SFTP_MAX_DIRS_SESSION 2

static FIL *open_files[SFTP_MAX_OPEN];
// When each handle was opened or last synced (files_sync_if_due()). Set at every open: a
// read-only handle never reaches the sync (its f_write() fails), so setting it costs nothing but
// spares open() a branch. A parallel array keeps the heap blocks FatFs-sized.
static uint64_t synced_at[SFTP_MAX_OPEN];
static files_hold_t holds[SFTP_MAX_OPEN];     // files_hold()'s, per handle
static bool appending[SFTP_MAX_OPEN];         // opened with APPEND: every write goes at the end
// The path each handle was opened with: FSETSTAT's checks and f_utime() take a path (#676).
static char *paths[SFTP_MAX_OPEN];
// The session each open directory handle belongs to (NULL: free).
static const void *dir_session[SFTP_MAX_DIRS];

static int files_open(void) {
    int n = 0;
    for (int fd = 0; fd < SFTP_MAX_OPEN; fd++)
        n += open_files[fd] != NULL;
    return n;
}

static int dirs_open(const void *session) {
    int n = 0;
    for (int i = 0; i < SFTP_MAX_DIRS; i++)
        n += dir_session[i] && (!session || dir_session[i] == session);
    return n;
}


// wolfSSH passes FA_* bits built from the SFTP open flags: READ/WRITE, CREAT = FA_CREATE_NEW |
// FA_OPEN_ALWAYS, TRUNC = FA_CREATE_ALWAYS, APPEND = FA_OPEN_APPEND, and EXCL = SFTP_FS_EXCL
// (sftp_wolf.c; wolfSSH's port maps it to 0, so it was lost: #521, audit F118). Turn them
// into one FatFs open mode: FA_CREATE_NEW on its own would fail for a file that exists, which
// is just what CREAT with EXCL asks for. EXCL without CREAT (FA_CREATE_NEW) means nothing, as
// with O_EXCL: it would otherwise create a file on a read-only open, past the write check.
static BYTE fatfs_mode(int flags) {
    BYTE mode = (BYTE)(flags & (FA_READ | FA_WRITE));
    if ((flags & SFTP_FS_EXCL) && (flags & FA_CREATE_NEW))
        mode |= FA_CREATE_NEW;      // create; fail if it exists
    else if ((flags & FA_OPEN_APPEND) == FA_OPEN_APPEND)
        mode |= FA_OPEN_APPEND;
    else if (flags & FA_CREATE_ALWAYS)
        mode |= FA_CREATE_ALWAYS;   // truncate (and create)
    else if (flags & FA_OPEN_ALWAYS)
        mode |= FA_OPEN_ALWAYS;     // create if missing
    return mode;
}

int sftp_fs_open(const char *path, int flags) {
    if (!(flags & (FA_READ | FA_WRITE)))
        return -1;
    // Checked on the mode FatFs gets: any bit that may change the card needs the right.
    BYTE mode = fatfs_mode(flags);
    if ((mode & (FA_WRITE | FA_CREATE_ALWAYS | FA_OPEN_ALWAYS | FA_CREATE_NEW)) &&
        !files_write_allowed(NULL, path))
        return -1;
    if (files_open() + dirs_open(NULL) >= SFTP_MAX_OPEN)
        return -1;                  // too many open handles
    for (int fd = 0; fd < SFTP_MAX_OPEN; fd++) {
        if (open_files[fd])
            continue;
        // DMA target: a FIL (psram.md §3.2)
        FIL *f = heap_alloc_in(HEAP_NET, HEAP_INTERNAL, sizeof(FIL));
        char *p = heap_alloc(HEAP_NET, strlen(path) + 1);
        if (!f || !p || f_open(f, path, mode) != FR_OK) {
            heap_release(HEAP_NET, f);
            heap_release(HEAP_NET, p);
            return -1;
        }
        strcpy(p, path);
        open_files[fd] = f;
        paths[fd] = p;
        appending[fd] = (mode & FA_OPEN_APPEND) == FA_OPEN_APPEND;
        synced_at[fd] = time_us_64();
        holds[fd] = files_hold();
        return fd;
    }
    return -1;                      // too many open files
}

static FIL *get(int fd) {
    return (fd >= 0 && fd < SFTP_MAX_OPEN) ? open_files[fd] : NULL;
}

// SFTP offsets are 64-bit: ofst[0] is the low word, ofst[1] the high one.
static bool offset_of(const unsigned int *ofst, FSIZE_t *pos) {
    *pos = (FSIZE_t)ofst[0];
#if FF_FS_EXFAT
    *pos |= (FSIZE_t)ofst[1] << 32;
#else
    if (ofst[1])
        return false;
#endif
    return true;
}

// Positioned exactly there: f_lseek() returns FR_OK short of the request when it runs out of
// clusters on a full card, and the write would land elsewhere (#521,
// audit F115).
static bool seek(FIL *f, FSIZE_t pos) {
    return f_tell(f) == pos || (f_lseek(f, pos) == FR_OK && f_tell(f) == pos);
}

int sftp_fs_pread(int fd, unsigned char *buf, int len, const unsigned int *offset) {
    FIL *f = get(fd);
    FSIZE_t pos;
    UINT n;
    if (!f || len < 0 || !offset_of(offset, &pos))
        return -1;
    // At or past the end: nothing, and no seek, which on a handle open for writing as well
    // would extend the file (#521, audit F114).
    if (pos >= f_size(f))
        return 0;
    if (!seek(f, pos) || f_read(f, buf, (UINT)len, &n) != FR_OK)
        return -1;
    return (int)n;
}

// Zeros from the end of the file up to pos (a gap a write leaves): true if all were written.
static bool fill_gap(FIL *f, FSIZE_t pos) {
    static const uint8_t zeros[512];
    FSIZE_t size = f_size(f);
    if (pos - size > SFTP_FS_GAP_MAX || !seek(f, size))
        return false;
    while (f_tell(f) < pos) {
        FSIZE_t left = pos - f_tell(f);
        UINT want = left < sizeof(zeros) ? (UINT)left : (UINT)sizeof(zeros), n;
        if (f_write(f, zeros, want, &n) != FR_OK || n != want)
            return false;
    }
    return true;
}

int sftp_fs_pwrite(int fd, const unsigned char *buf, int len, const unsigned int *offset) {
    FIL *f = get(fd);
    FSIZE_t pos;
    UINT n;
    if (!f || len < 0 || !offset_of(offset, &pos))
        return -1;
    // APPEND: at the end, whatever offset the client sends (wolfsftp.c always passes one: the
    // port has no plain write; #521, audit F117).
    if (appending[fd])
        pos = f_size(f);
    else if (pos > f_size(f) && !fill_gap(f, pos))
        return -1;
    // Then, if bytes landed, a sync when the last one is a second old; its failure is the
    // write's. wolfsftp.c calls this once per SFTP write request (again only after a short write).
    if (!seek(f, pos) || f_write(f, buf, (UINT)len, &n) != FR_OK ||
        (n && files_sync_if_due(f, &synced_at[fd]) != FR_OK))
        return -1;
    return (int)n;
}

// The entry at path is (want_dir) or isn't a directory: REMOVE must not take a directory nor
// RMDIR a file; FatFs's f_unlink() takes either (#521, audit F119).
static bool is_kind(const char *path, bool want_dir) {
    FILINFO fi;
    return f_stat(path, &fi) == FR_OK && !(fi.fattrib & AM_DIR) == !want_dir;
}

// The rest return what the callers in wolfsftp.c test for: remove and rename fail on < 0;
// mkdir and rmdir on != 0, with WS_PERMISSIONS reported to the client as "permission denied".
// (wolfSSH's FatFs port returned FatFs codes, which are > 0 on failure, so a failed remove or
// rename was reported as done.)

int sftp_fs_remove(const char *path) {
    if (!files_write_allowed(NULL, path) || !is_kind(path, false))
        return -1;
    return f_unlink(path) == FR_OK ? 0 : -1;
}

int sftp_fs_rename(const char *from, const char *to) {
    if (!files_write_allowed(NULL, from) || !files_write_allowed(NULL, to))
        return -1;
    // A directory moved into itself would be lost (#492). The same entry under another spelling
    // (a change of case) is a rename in place, as FatFs does it.
    samepath_t same = samepath_move(from, to);
    if (same == SAMEPATH_INSIDE || same == SAMEPATH_TOO_LONG)
        return -1;
    return f_rename(from, to) == FR_OK ? 0 : -1;
}

int sftp_fs_mkdir(const char *path) {
    if (!files_write_allowed(NULL, path))
        return WS_PERMISSIONS;
    return f_mkdir(path) == FR_OK ? 0 : -1;
}

int sftp_fs_rmdir(const char *path) {
    if (!files_write_allowed(NULL, path))
        return WS_PERMISSIONS;
    if (!is_kind(path, true))
        return -1;
    return f_unlink(path) == FR_OK ? 0 : -1;
}

int sftp_fs_close(int fd) {
    FIL *f = get(fd);
    if (!f)
        return -1;
    FRESULT fr = f_close(f);
    heap_release(HEAP_NET, f);
    heap_release(HEAP_NET, paths[fd]);
    open_files[fd] = NULL;
    paths[fd] = NULL;
    files_release(holds[fd]);
    return fr == FR_OK ? 0 : -1;
}

bool sftp_fs_dirs_full(const void *session) {
    return !session || dirs_open(session) >= SFTP_MAX_DIRS_SESSION ||
           dirs_open(NULL) >= SFTP_MAX_DIRS || files_open() + dirs_open(NULL) >= SFTP_MAX_OPEN;
}

int sftp_fs_opendir(fs_dir_t *dir, const char *path, const void *session) {
    if (sftp_fs_dirs_full(session))
        return -1;
    for (int i = 0; i < SFTP_MAX_DIRS; i++) {
        if (dir_session[i])
            continue;
        // FS_USER: SFTP's cred (ext4.md §4.1); a listing reads, which no rule limits yet.
        if (fs_opendir(dir, &FS_USER, path) != FS_OK)
            return -1;
        dir_session[i] = session;
        return 0;
    }
    return -1;                      // SFTP_MAX_DIRS open
}

int sftp_fs_closedir(fs_dir_t *dir, const void *session) {
    for (int i = 0; i < SFTP_MAX_DIRS; i++) {
        if (dir_session[i] == session) {
            dir_session[i] = NULL;
            break;
        }
    }
    return fs_closedir(dir) == FS_OK ? 0 : -1;
}

int sftp_fs_dirs_open(void) {
    return dirs_open(NULL);
}

// --- SETSTAT and FSETSTAT (#676) ---------------------------------------------------------------

// The path may be changed and exists (FatFs's f_stat() can't stat the root: refused too).
static bool changeable(const char *path) {
    FILINFO fi;
    return path && files_write_allowed(NULL, path) && f_stat(path, &fi) == FR_OK;
}

int sftp_fs_setstat_check(const char *path) {
    return changeable(path) ? 0 : -1;
}

int sftp_fs_fsetstat_check(int fd) {
    return get(fd) && changeable(paths[fd]) ? 0 : -1;
}

int sftp_fs_ftruncate(int fd, uint64_t size) {
    FIL *f = get(fd);
    if (!f || !changeable(paths[fd]))
        return -1;
    unsigned int ofst[2] = {(unsigned int)size, (unsigned int)(size >> 32)};
    FSIZE_t pos;
    if (!offset_of(ofst, &pos))
        return -1;
    // A handle opened for reading only fails here: f_write() and f_truncate() refuse it.
    if (pos > f_size(f))
        return fill_gap(f, pos) ? 0 : -1;
    return seek(f, pos) && f_truncate(f) == FR_OK ? 0 : -1;
}

int sftp_fs_truncate(const char *path, uint64_t size) {
    int fd = sftp_fs_open(path, FA_WRITE);      // an existing file only
    if (fd < 0)
        return -1;
    int r = sftp_fs_ftruncate(fd, size);
    return sftp_fs_close(fd) == 0 ? r : -1;
}

// A time FAT can't hold (before 1980; 0 or 1 from reproducible-build trees) is accepted and the
// date left as it is, as tar does: failing it would fail the whole request, after the size and
// mode were applied, and scp -p would say so.
int sftp_fs_settime(const char *path, uint32_t mtime) {
    FILINFO fi;
    memset(&fi, 0, sizeof(fi));
    if (!changeable(path))
        return -1;
    if (!timeconv_to_fat(mtime, &fi.fdate, &fi.ftime))
        return 0;
    return f_utime(path, &fi) == FR_OK ? 0 : -1;
}

int sftp_fs_fsettime(int fd, uint32_t mtime) {
    FIL *f = get(fd);
    if (!f || !changeable(paths[fd]))
        return -1;
    uint16_t fdate, ftime;
    if (!timeconv_to_fat(mtime, &fdate, &ftime))
        return 0;
    // Written data's own stamp first, or the close would put the current time over this one.
    if (f_sync(f) != FR_OK)
        return -1;
    return sftp_fs_settime(paths[fd], mtime);
}
