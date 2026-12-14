// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Readers never hold the log files off (fs/fat/logreaders.h).
//
// FatFs (FF_FS_LOCK) keeps one slot per open file; f_open() for writing is FR_LOCKED while any
// FIL has it open, f_unlink() and f_rename() too. Every read-only f_open() is recorded here, with
// the file's directory entry, which is what FatFs keys the slot on: (volume, mount id, the
// entry's sector and offset). Recording costs no card access, and the reader keeps its slot as
// FatFs gave it.
//
// The log writer decides, never the reader's path. Before the writer opens, removes, renames or
// cuts a file in /sys/log (path_is_in_log_dir() of the writer's own path, which SOS spells), the
// file's entry is looked up from that path, and every reader recorded with the same entry gives
// its slot back: FatFs's own f_close() is run on a stand-in FIL that carries only the reader's
// volume, mount id and lock id (nothing modified: its sync writes nothing), so the reader's FIL
// is never touched, and it reads on, as f_read()/f_lseek() check only the volume (validate()).
// However the reader spelled the file (a drive prefix, case, "..", doubled slashes), the entry
// is the file's own, so it can't be missed.
//
// The log files always win over their readers. An append (FA_OPEN_APPEND | FA_WRITE, the
// writer's) only adds clusters after what any reader has seen: its readers read on. Anything
// that would free or rewrite the file's clusters under them (f_unlink(), f_rename() — the
// rotation —, f_truncate(), an open for writing other than an append) also REVOKES them: a
// revoked reader's next f_read(), f_lseek() or f_gets() fails with FILES_ROTATED ("the log file
// was rotated: open it again"), so it never reads clusters that may hold another file by then.
// A reader loses its place, never the writer its file: no rotation waits, the size cap holds,
// and writing never stops for a reader.
//
// A record ends at f_close() (fclose_wrap.c): a reader still holding its slot is closed by
// FatFs as usual; one that gave it back is only marked closed. One left by a FIL that is never
// closed holds its place in the table until the next mount (a new mount id: it no longer
// matches, and its place is free; FatFs clears its own slots at a mount too). With every place
// taken, a read-only open is refused (FR_TOO_MANY_OPEN_FILES), so no reader ever goes
// unrecorded.
//
// Everything here runs on core 0, as all FatFs calls do (Lua's file calls are made for it there):
// nothing here happens in the middle of another FatFs call.

#include "fs/fat/logreaders.h"

#include <stddef.h>
#include <string.h>

#include "fs/fat/fresult.h"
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

typedef enum {
    HOLDING,                    // has its lock slot, as FatFs gave it
    RELEASED,                   // gave it back to the writer; reads on
    REVOKED,                    // gave it back; the file was rotated, removed or rewritten
} state_t;

typedef struct {
    FIL *fp;                    // NULL: free
    UINT lockid;                // FatFs's slot while HOLDING
    state_t state;
    entry_t e;
} reader_t;

static reader_t readers[LOGREADERS_MAX];
static int used;                // places with an fp (live or stale): a quick "none"
static FIL scratch;             // the probe and the stand-in; core 0 only (above). Not on the
                                // stack: a FIL is ~600 bytes

static entry_t entry_of(const FIL *fp) {
    entry_t e = {fp->obj.fs, fp->obj.id, fp->dir_sect, (UINT)(fp->dir_ptr - fp->obj.fs->win)};
    return e;
}

// The entry of the file at `path`: the file opened to read on the scratch FIL, and closed. The
// probe takes no slot of its own when the file has readers holding theirs (FatFs counts it on
// their entry).
static FRESULT probe(const TCHAR *path, entry_t *e) {
    FRESULT fr = __real_f_open(&scratch, path, FA_READ);
    if (fr != FR_OK)
        return fr;
    *e = entry_of(&scratch);
    __real_f_close(&scratch);
    return FR_OK;
}

void logreaders_entry_of(const FIL *fp, LBA_t *sect, UINT *ofs) {
    entry_t e = entry_of(fp);
    *sect = e.sect;
    *ofs = e.ofs;
}

FRESULT logreaders_entry_at(const TCHAR *path, LBA_t *sect, UINT *ofs) {
    entry_t e;
    FRESULT fr = probe(path, &e);
    if (fr == FR_OK) {
        *sect = e.sect;
        *ofs = e.ofs;
    }
    return fr;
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
        n += live(&readers[i]) && readers[i].state != REVOKED;
    return n;
}

int logreaders_holding(void) {
    int n = 0;
    for (int i = 0; i < LOGREADERS_MAX; i++)
        n += live(&readers[i]) && readers[i].state == HOLDING;
    return n;
}

// Give a reader's slot back without touching its FIL: FatFs's f_close() on a stand-in with its
// volume, mount id and lock id, nothing modified.
static void give_back(reader_t *r) {
    memset(&scratch.obj, 0, sizeof(scratch.obj));
    scratch.obj.fs = r->e.fs;
    scratch.obj.id = r->e.id;
    scratch.obj.lockid = r->lockid;
    scratch.flag = 0;
    __real_f_close(&scratch);
    r->lockid = 0;
    r->state = RELEASED;
}

// The readers of `e`'s file give their slots back; with `revoke`, they also read no more.
static void end_holds(const entry_t *e, bool revoke) {
    for (int i = 0; i < LOGREADERS_MAX; i++) {
        reader_t *r = &readers[i];
        if (!live(r) || !same(&r->e, e))
            continue;
        if (r->state == HOLDING)
            give_back(r);
        if (revoke)
            r->state = REVOKED;
    }
}

// Revoke every reader that gave its slot back. Only writer_at() releases readers, so all of them
// read log files.
static void revoke_released(void) {
    for (int i = 0; i < LOGREADERS_MAX; i++) {
        reader_t *r = &readers[i];
        if (live(r) && r->state == RELEASED)
            r->state = REVOKED;
    }
}

// Before the writer changes the file at `path` (its own spelling): its readers, if it has any.
// Only looked up while there are readers: no cost otherwise (the probe: probe()). When the probe
// can't open the file for another reason than its absence (every slot taken, and its readers
// all released: no entry to count on), a change that frees clusters fails closed: every released
// reader is revoked, since nothing else stops the change under them (FatFs has no
// lock for them). A HOLDING reader is never missed that way: its entry takes the probe.
static void writer_at(const TCHAR *path, bool revoke) {
    if (!logreaders_count() || !path_is_in_log_dir(path))
        return;
    entry_t e;
    FRESULT fr = probe(path, &e);
    if (fr != FR_OK) {
        if (revoke && fr != FR_NO_FILE && fr != FR_NO_PATH && fr != FR_INVALID_NAME)
            revoke_released();
        return;
    }
    end_holds(&e, revoke);
}

FRESULT __wrap_f_open(FIL *fp, const TCHAR *path, BYTE mode) {
    reader_t *old = find(fp);
    if (old)                    // a FIL reused without f_close(): its record goes
        forget(old);
    bool write = mode & (FA_WRITE | FA_CREATE_ALWAYS | FA_CREATE_NEW);
    if (write) {
        bool append = (mode & FA_OPEN_APPEND) == FA_OPEN_APPEND &&
                      !(mode & (FA_CREATE_ALWAYS | FA_CREATE_NEW));
        writer_at(path, !append);
        return __real_f_open(fp, path, mode);
    }
    reader_t *r = NULL;
    for (int i = 0; i < LOGREADERS_MAX && !r; i++) {
        if (readers[i].fp && !live(&readers[i]))
            forget(&readers[i]);            // of an earlier mount
        if (!readers[i].fp)
            r = &readers[i];
    }
    if (!r)
        return FR_TOO_MANY_OPEN_FILES;      // never a reader the writer can't find
    FRESULT fr = __real_f_open(fp, path, mode);
    if (fr != FR_OK)
        return fr;
    *r = (reader_t){fp, fp->obj.lockid, HOLDING, entry_of(fp)};
    used++;
    return FR_OK;
}

bool logreaders_close(FIL *fp) {
    reader_t *r = find(fp);
    if (!r)
        return false;
    bool held = r->state == HOLDING;
    forget(r);
    if (held)
        return false;           // FatFs closes it as usual
    fp->obj.fs = NULL;          // closed: nothing was written, its slot already given back
    return true;
}

FRESULT __wrap_f_unlink(const TCHAR *path) {
    writer_at(path, true);
    return __real_f_unlink(path);
}

FRESULT __wrap_f_rename(const TCHAR *path_old, const TCHAR *path_new) {
    writer_at(path_old, true);
    return __real_f_rename(path_old, path_new);
}

// A file open for writing has no reader holding a slot (FatFs refused the open otherwise); any
// that gave theirs back are revoked.
FRESULT __wrap_f_truncate(FIL *fp) {
    if (logreaders_count() && fp && fp->obj.fs && !find(fp)) {
        entry_t e = entry_of(fp);
        end_holds(&e, true);
    }
    return __real_f_truncate(fp);
}

// A revoked reader's file may be gone: nothing more is read through it.
static bool revoked(const FIL *fp) {
    const reader_t *r = find(fp);
    return r && r->state == REVOKED;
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
