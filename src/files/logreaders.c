// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Readers of the log files hold no FatFs lock slot (files/logreaders.h).
//
// FatFs (FF_FS_LOCK) keeps one slot per open file; f_open() for writing is FR_LOCKED while any
// FIL has it open, f_unlink() and f_rename() too. A read-only FIL doesn't need its slot to read:
// f_read()/f_lseek() check only the volume (validate()). So after a read-only open of a log
// file, the slot is given back the way f_close() gives it back (its sync writes nothing for a
// file not written), the FIL is made valid again and marked with lockid 0, which FatFs never
// gives an open file (inc_share() numbers slots from 1). The reader is recorded here, with the
// file's directory entry, which is what FatFs keys the slot on: (volume, mount id, the entry's
// sector and offset).
//
// The log files always win over their readers. Whatever would free or rewrite a file's clusters
// under a reader (f_unlink(), f_rename() — the rotation —, f_truncate(), an open for writing
// other than an append) first REVOKES every reader of that file, then goes ahead: a revoked
// reader's next f_read(), f_lseek() or f_gets() fails with FILES_ROTATED ("the log file was
// rotated: open it again"), so it never reads clusters that may hold another file by then. A
// reader loses its place, never the writer its file: no rotation waits, the size cap holds, and
// writing never stops. The writer's append (FA_OPEN_APPEND | FA_WRITE) only adds clusters after
// what any reader has seen, so readers stay.
//
// A record ends at f_close() (fclose_wrap.c). One left by a FIL that is never closed holds its
// place in the table until the next mount (a new mount id: it no longer matches, and its place
// is free); its FIL is never written to. With every place taken, a read-only open of a log file
// is refused (FR_TOO_MANY_OPEN_FILES) rather than given a lock slot, so no reader ever holds the
// writer off.
//
// Everything here runs on core 0, as all FatFs calls do (Lua's file calls are made for it there):
// a revocation never happens in the middle of another FatFs call.

#include "files/logreaders.h"

#include <stddef.h>
#include <string.h>

#include "files/fresult.h"
#include "files/path.h"

FRESULT __real_f_open(FIL *fp, const TCHAR *path, BYTE mode);
FRESULT __real_f_close(FIL *fp);
FRESULT __real_f_unlink(const TCHAR *path);
FRESULT __real_f_rename(const TCHAR *path_old, const TCHAR *path_new);
FRESULT __real_f_truncate(FIL *fp);
FRESULT __real_f_read(FIL *fp, void *buff, UINT btr, UINT *br);
FRESULT __real_f_lseek(FIL *fp, FSIZE_t ofs);
TCHAR *__real_f_gets(TCHAR *buff, int len, FIL *fp);
FRESULT __wrap_f_open(FIL *fp, const TCHAR *path, BYTE mode);
FRESULT __wrap_f_unlink(const TCHAR *path);
FRESULT __wrap_f_rename(const TCHAR *path_old, const TCHAR *path_new);
FRESULT __wrap_f_truncate(FIL *fp);
FRESULT __wrap_f_read(FIL *fp, void *buff, UINT btr, UINT *br);
FRESULT __wrap_f_lseek(FIL *fp, FSIZE_t ofs);
TCHAR *__wrap_f_gets(TCHAR *buff, int len, FIL *fp);

typedef struct {
    FATFS *fs;
    WORD id;                    // the volume's mount id when opened
    LBA_t sect;                 // the directory entry: its sector
    UINT ofs;                   // ... and its offset in the sector
} entry_t;

typedef struct {
    FIL *fp;                    // NULL: free
    bool revoked;               // the file was rotated, removed or rewritten under it
    entry_t e;
} reader_t;

static reader_t readers[LOGREADERS_MAX];
static int used;                // places with an fp (live, revoked or stale): a quick "none"

static entry_t entry_of(const FIL *fp) {
    entry_t e = {fp->obj.fs, fp->obj.id, fp->dir_sect, (UINT)(fp->dir_ptr - fp->obj.fs->win)};
    return e;
}

// Still about the mounted volume (a remount gives the volume a new id).
static bool live(const reader_t *r) {
    return r->fp && r->e.fs && r->e.fs->fs_type && r->e.fs->id == r->e.id;
}

static bool same(const entry_t *a, const entry_t *b) {
    return a->fs == b->fs && a->id == b->id && a->sect == b->sect && a->ofs == b->ofs;
}

static void forget(reader_t *r) {
    if (r->fp)
        used--;
    *r = (reader_t){0};
}

static reader_t *find(const FIL *fp) {
    if (!used || !fp)
        return NULL;
    for (int i = 0; i < LOGREADERS_MAX; i++)
        if (readers[i].fp == fp)
            return &readers[i];
    return NULL;
}

int logreaders_count(void) {
    int n = 0;
    for (int i = 0; i < LOGREADERS_MAX; i++)
        n += live(&readers[i]) && !readers[i].revoked;
    return n;
}

// Revoke the readers of `e`'s file.
static void revoke_entry(const entry_t *e) {
    for (int i = 0; i < LOGREADERS_MAX; i++) {
        reader_t *r = &readers[i];
        if (live(r) && !r->revoked && same(&r->e, e))
            r->revoked = true;
    }
}

// Revoke the readers of the file at `path`, if it has any. Only looked up while there are
// readers: no cost otherwise.
static void revoke_path(const TCHAR *path) {
    if (!logreaders_count())
        return;
    static FIL probe;           // core 0 only (above); not on the stack: a FIL is ~600 bytes
    if (__real_f_open(&probe, path, FA_READ) != FR_OK)
        return;                 // not there, a directory, or open for writing: FatFs decides
    entry_t e = entry_of(&probe);
    __real_f_close(&probe);
    revoke_entry(&e);
}

FRESULT __wrap_f_open(FIL *fp, const TCHAR *path, BYTE mode) {
    reader_t *old = find(fp);
    if (old)                    // a FIL reused without f_close(): its record goes
        forget(old);
    bool write = mode & (FA_WRITE | FA_CREATE_ALWAYS | FA_CREATE_NEW);
    bool append = (mode & FA_OPEN_APPEND) == FA_OPEN_APPEND &&
                  !(mode & (FA_CREATE_ALWAYS | FA_CREATE_NEW));
    if (write && !append)
        revoke_path(path);
    if (write || !path_is_in_log_dir(path))
        return __real_f_open(fp, path, mode);
    reader_t *r = NULL;
    for (int i = 0; i < LOGREADERS_MAX && !r; i++) {
        if (readers[i].fp && !live(&readers[i]))
            forget(&readers[i]);            // of an earlier mount
        if (!readers[i].fp)
            r = &readers[i];
    }
    if (!r)
        return FR_TOO_MANY_OPEN_FILES;      // never a lock slot that would hold the writer off
    FRESULT fr = __real_f_open(fp, path, mode);
    if (fr != FR_OK)
        return fr;
    entry_t e = entry_of(fp);
    FATFS *fs = fp->obj.fs;
    if (__real_f_close(fp) != FR_OK) {      // gives the slot back; nothing to write
        fp->obj.fs = NULL;
        return FR_INT_ERR;
    }
    fp->obj.fs = fs;
    fp->obj.lockid = 0;
    *r = (reader_t){fp, false, e};
    used++;
    return FR_OK;
}

bool logreaders_close(FIL *fp) {
    reader_t *r = find(fp);
    if (!r)
        return false;
    forget(r);
    fp->obj.fs = NULL;          // closed: nothing was written, no slot to give back
    return true;
}

FRESULT __wrap_f_unlink(const TCHAR *path) {
    revoke_path(path);
    return __real_f_unlink(path);
}

FRESULT __wrap_f_rename(const TCHAR *path_old, const TCHAR *path_new) {
    revoke_path(path_old);
    return __real_f_rename(path_old, path_new);
}

FRESULT __wrap_f_truncate(FIL *fp) {
    if (logreaders_count() && fp && fp->obj.fs && !find(fp)) {
        entry_t e = entry_of(fp);
        revoke_entry(&e);
    }
    return __real_f_truncate(fp);
}

// A revoked reader's file may be gone: nothing more is read through it.
static bool revoked(const FIL *fp) {
    const reader_t *r = find(fp);
    return r && r->revoked;
}

FRESULT __wrap_f_read(FIL *fp, void *buff, UINT btr, UINT *br) {
    if (revoked(fp)) {
        *br = 0;
        return FILES_ROTATED;
    }
    return __real_f_read(fp, buff, btr, br);
}

FRESULT __wrap_f_lseek(FIL *fp, FSIZE_t ofs) {
    if (revoked(fp))
        return FILES_ROTATED;
    return __real_f_lseek(fp, ofs);
}

TCHAR *__wrap_f_gets(TCHAR *buff, int len, FIL *fp) {
    if (revoked(fp)) {          // as at a read error: NULL, f_error() set
        fp->err = (BYTE)FILES_ROTATED;
        return NULL;
    }
    return __real_f_gets(buff, len, fp);
}

bool logreaders_rotated(const FIL *fp) {
    return revoked(fp);
}
