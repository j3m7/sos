// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The file layer's FatFs backend (fs_fat.h; docs/design/ext4.md §4.2, §4.5): each call is one
// FatFs call, or two where one FRESULT hides two causes, with the result mapped to an fs_err_t.
// The layer has checked everything that is the same over every backend before a call comes here
// (fs.c). What this file adds:
//   - Paths: FatFs reads a path its own way where the layer's rules differ (path_ok()).
//   - Errors: §4.2's table (fs_fat_map()), and the causes asked again: FR_DENIED by a look at
//     the path (fs_fat_denied(), which test_fs_fat checks directly), FR_INVALID_NAME by the
//     name's length, a short f_write() as FS_NOSPC.
//   - The lock: FatFs's FF_FS_LOCK refuses conflicts itself while phase 2 runs (own_lock,
//     fs_backend.h); logreaders.c's link-time wraps keep the log readers' rule under it, for the
//     layer's opens as for everyone's. The open-file table's key is where the file's directory
//     entry is, as both know a file (key_from()).
//   - Times: UTC seconds from FAT's dates; a close with a time pins it for FatFs's own write of
//     the entry, inside the one call (§4.6 rule 3).
// Handles hold FatFs's FIL and DIR (decision 14). Every FatFs call here is the linked one: in
// the firmware f_open, f_close, f_read, f_lseek, f_unlink, f_rename and f_truncate go through
// logreaders.c's and fclose_wrap.c's wraps (CMakeLists.txt), and get_fattime through fattime.c's.

#include "fs/fs_fat.h"
#include "fs/fs_fat_int.h"

#include <limits.h>
#include <string.h>

#include "ff.h"

#include "fs/fat/fattime.h"
#include "fs/fat/ffx.h"
#include "fs/fat/freecount.h"
#include "fs/fat/fresult.h"
#include "fs/fat/logreaders.h"
#include "files/sdcard.h"
#include "fs/fs_fat_denied.h"
#include "time/timeconv.h"

// A directory handle's state: FatFs's DIR, and a place past the directory's end that a seek
// asked for (dir_seek()).
typedef struct {
    DIR dir;
    uint64_t end_pos;                   // with `ended`: what dir_tell() gives
    bool ended;                         // reads as the end until the next seek or rewind
} fat_dir_t;

_Static_assert(sizeof(FIL) <= sizeof(fs_file_store_t), "a FIL fits a file handle (FS_FILE_STORE)");
_Static_assert(_Alignof(FIL) <= _Alignof(fs_file_store_t), "and is aligned for it");
_Static_assert(sizeof(fat_dir_t) <= sizeof(fs_dir_store_t), "a DIR fits a directory handle");
_Static_assert(_Alignof(fat_dir_t) <= _Alignof(fs_dir_store_t), "and is aligned for it");
_Static_assert(sizeof(((FILINFO *)0)->fname) <= sizeof(((fs_stat_t *)0)->name),
               "a FatFs name fits fs_stat_t's");
_Static_assert(FF_MAX_SS == 512 && FF_MIN_SS == 512, "key_from(): an entry's offset is 9 bits");

static FIL *fil(fs_file_store_t *s) {
    return (FIL *)(void *)s;
}

static const FIL *cfil(const fs_file_store_t *s) {
    return (const FIL *)(const void *)s;
}

static fat_dir_t *fdir(fs_dir_store_t *s) {
    return (fat_dir_t *)(void *)s;
}

static const fat_dir_t *cfdir(const fs_dir_store_t *s) {
    return (const fat_dir_t *)(const void *)s;
}

// --- paths and errors -----------------------------------------------------------------------

static bool is_sep(char c) {
    return c == '/' || c == '\\';
}

// The layer's paths are absolute (fs_backend.h). FatFs would take one without a leading separator
// as relative to its current directory (FF_FS_RPATH), a ':' anywhere as naming a drive
// (get_ldnumber() looks through the whole path for one: FR_INVALID_DRIVE, which reads as no
// card), and a control character as the path's end. Each is FS_INVAL here, as in fs_mem.c.
static bool path_ok(const char *path) {
    if (!is_sep(*path))
        return false;
    for (const unsigned char *p = (const unsigned char *)path; *p; p++)
        if (*p < 0x20 || *p == ':')
            return false;
    return true;
}

// Whether a name in `path` is over FatFs's 255 UTF-16 units (FF_MAX_LFN), a character above
// U+FFFF (four bytes of UTF-8) counting 2, as fs_mem.c counts: FR_INVALID_NAME says this and a
// bad character alike.
static bool name_too_long(const char *path) {
    unsigned units = 0;
    for (const unsigned char *p = (const unsigned char *)path;; p++) {
        if (!*p || is_sep((char)*p)) {
            if (units > FF_MAX_LFN)
                return true;
            if (!*p)
                return false;
            units = 0;
        } else if ((*p & 0xC0) != 0x80) {          // a character starts here
            units += (*p & 0xF8) == 0xF0 ? 2 : 1;
        }
    }
}

// FRESULT to fs_err_t (ext4.md §4.2). FR_DENIED and FR_INVALID_NAME are asked again by map_at()
// and map_name() where the call has a path; without one, FR_DENIED is a handle used against its
// mode, which the layer refuses before it gets here.
fs_err_t fs_fat_map(FRESULT fr) {
    switch (fr) {
    case FR_OK:                  return FS_OK;
    case FR_DISK_ERR:            return FS_IO;
    case FR_INT_ERR:             return FS_CORRUPT;
    // No card mounted: FatFs's volume is unregistered (f_unmount(), FR_NOT_ENABLED), or the
    // card stopped answering or has no volume when FatFs mounts it again by itself.
    case FR_NOT_READY:
    case FR_NOT_ENABLED:
    case FR_NO_FILESYSTEM:
    case FR_INVALID_DRIVE:       return FS_NOCARD;
    case FR_NO_FILE:             return FS_NOENT;
    case FR_NO_PATH:             return FS_NOPATH;
    case FR_INVALID_NAME:        return FS_INVAL;
    case FR_DENIED:              return FS_ACCES;
    case FR_EXIST:               return FS_EXIST;
    case FR_INVALID_OBJECT:      return FS_STALE;
    case FR_WRITE_PROTECTED:     return FS_ACCES;
    case FILES_FULL:             return FS_NOSPC;   // FR_MKFS_ABORTED: a short write, carried
    case FILES_ROTATED:          return FS_REVOKED; // FR_TIMEOUT: logreaders.c's wraps
    case FR_LOCKED:              return FS_BUSY;
    case FR_NOT_ENOUGH_CORE:     return FS_NOMEM;
    case FR_TOO_MANY_OPEN_FILES: return FS_NFILE;
    case FR_INVALID_PARAMETER:   return FS_INVAL;
    }
    return FS_IO;
}

static fs_err_t map_name(FRESULT fr, const char *path) {
    return fr == FR_INVALID_NAME && name_too_long(path) ? FS_NAMETOOLONG : fs_fat_map(fr);
}

// A result of a call that removes `path` (`removing`), or makes or writes it: FR_DENIED's cause
// found by a look at the path. Both "no room" causes are FS_NOSPC (decision 16), so no count of
// free space is needed to choose.
static fs_err_t map_at(FRESULT fr, bool removing, const char *path) {
    if (fr != FR_DENIED)
        return map_name(fr, path);
    switch (fs_fat_denied(removing, path)) {
    case FS_FAT_DENIED_NOTEMPTY: return FS_NOTEMPTY;
    case FS_FAT_DENIED_ISDIR:    return FS_ISDIR;
    case FS_FAT_DENIED_NOROOM:   return FS_NOSPC;
    case FS_FAT_DENIED_READONLY:
    case FS_FAT_DENIED_UNKNOWN:  break;
    }
    return FS_ACCES;
}

// The open-file table's key: where the file's directory entry is, the sector and the offset in
// it (logreaders.c), as FatFs's lock knows an open file however its path was spelled. hi is the
// sector's low 32 bits; lo the offset (under 512: 9 bits) with the sector's bits from 32 up above
// it. Exact for any sector under 2^55, so a card of any size keys without folding: two files
// never share a key. A mount gives other files the same places, but the layer empties its table
// when the card id moves on.
static fs_key_t key_from(LBA_t sect, UINT ofs) {
    uint64_t s = (uint64_t)sect;
    return (fs_key_t){ .hi = (uint32_t)s, .lo = (uint32_t)ofs | (uint32_t)(s >> 32) << 9 };
}

// A FAT date and time (UTC on SOS's cards) in seconds since 1970, as lua_host.c converts them;
// a date of 0 is none (a file created and not yet closed: exFAT's f_open() clears it).
static int64_t fat_seconds(WORD fdate, WORD ftime) {
    if (!fdate)
        return 0;
    return timeconv_from_tm(80 + (fdate >> 9), ((fdate >> 5) & 15) - 1, fdate & 31, ftime >> 11,
                            (ftime >> 5) & 63, (ftime & 31) * 2);
}

// FILINFO to fs_stat_t. A directory's size is 0, as f_stat() and f_readdir() give it today
// (get_fileinfo()); an open directory's is fs_dir_size(). No identity: FILINFO carries no
// cluster (decision 23; fs_file_id() has it). Mode and owner are fixed (§4.5).
static void from_info(const FILINFO *fi, fs_stat_t *st) {
    bool dir = fi->fattrib & AM_DIR;
    st->kind = dir ? FS_KIND_DIR : FS_KIND_FILE;
    st->size = dir ? 0 : fi->fsize;
    st->mtime = fat_seconds(fi->fdate, fi->ftime);
    st->id = (fs_id_t){ 0, 0 };
    st->mode = dir ? 0755 : 0644;
    st->uid = st->gid = 0;
    memcpy(st->name, fi->fname, strlen(fi->fname) + 1);
}

// --- files ----------------------------------------------------------------------------------

// Whether `path` is a file, for an append without create (fat_open()). Not inlined: its FILINFO
// is on the stack only while it runs, not under f_open().
static __attribute__((noinline)) fs_err_t existing_file(const char *path) {
    FILINFO fi;
    FRESULT fr = f_stat(path, &fi);
    if (fr != FR_OK)
        return map_name(fr, path);
    return fi.fattrib & AM_DIR ? FS_ISDIR : FS_OK;
}

// The flags as FatFs's modes: CREATE alone is FA_OPEN_ALWAYS, with EXCL FA_CREATE_NEW, with
// TRUNC FA_CREATE_ALWAYS. APPEND is FA_OPEN_APPEND, which holds FA_OPEN_ALWAYS: without CREATE
// it must not make the file, so a writer checks the file is there first, and a reader seeks to
// the end after the open. The writer keeps FA_OPEN_APPEND rather than a seek of its own, since
// logreaders.c's wrap tells an append from a rewrite by it: the log's readers read on.
static fs_err_t fat_open(fs_file_store_t *s, const char *path, unsigned flags, fs_key_t *key) {
    if (!path_ok(path))
        return FS_INVAL;
    FIL *fp = fil(s);
    BYTE mode = 0;
    bool seek_end = false;
    if (flags & FS_O_READ)
        mode |= FA_READ;
    if (flags & FS_O_WRITE)
        mode |= FA_WRITE;
    if (flags & FS_O_CREATE) {
        if (flags & FS_O_EXCL)
            mode |= FA_CREATE_NEW;
        else if (flags & FS_O_TRUNC)
            mode |= FA_CREATE_ALWAYS;
        else if (flags & FS_O_APPEND)
            mode |= FA_OPEN_APPEND;
        else
            mode |= FA_OPEN_ALWAYS;
    } else if ((flags & FS_O_APPEND) && (flags & FS_O_WRITE)) {
        fs_err_t err = existing_file(path);
        if (err != FS_OK)
            return err;
        mode |= FA_OPEN_APPEND;
    } else if (flags & FS_O_APPEND) {
        seek_end = true;
    }
    FRESULT fr = f_open(fp, path, mode);
    if (fr == FR_OK && seek_end) {
        fr = f_lseek(fp, f_size(fp));
        if (fr != FR_OK)
            f_close(fp);
    }
    // f_open() of a directory is FR_NO_FILE: asked again, it is FS_ISDIR, as over ext4.
    if (fr == FR_NO_FILE && existing_file(path) == FS_ISDIR)
        return FS_ISDIR;
    // FatFs's lock answers before FA_CREATE_NEW looks: a file open elsewhere is there, so a
    // create that must be new is FS_EXIST, as over ext4.
    if (fr == FR_LOCKED && (flags & FS_O_EXCL))
        return FS_EXIST;
    if (fr != FR_OK)
        return map_at(fr, false, path);
    LBA_t sect;
    UINT ofs;
    logreaders_entry_of(fp, &sect, &ofs);
    *key = key_from(sect, ofs);
    return FS_OK;
}

static fs_err_t fat_read(fs_file_store_t *s, void *buf, size_t n, size_t *got) {
    UINT br = 0;
    FRESULT fr = f_read(fil(s), buf, n > UINT_MAX ? UINT_MAX : (UINT)n, &br);
    *got = br;
    return fs_fat_map(fr);
}

// f_write() says a full card by writing short with FR_OK (fat/fresult.h's FILES_FULL).
static fs_err_t fat_write(fs_file_store_t *s, const void *buf, size_t n, size_t *put) {
    if (n > UINT_MAX)
        return FS_INVAL;
    *put = 0;
    if (n == 0)
        return FS_OK;           // f_write() marks the file changed even so: no change, no stamp
    UINT bw = 0;
    FRESULT fr = f_write(fil(s), buf, (UINT)n, &bw);
    *put = bw;
    if (fr != FR_OK)
        return fs_fat_map(fr);
    return bw < n ? FS_NOSPC : FS_OK;
}

// Past the end of a file open to write, f_lseek() extends it, and stops short with FR_OK when the
// card is full; open only to read, it stops at the end, which is no error.
static fs_err_t fat_seek(fs_file_store_t *s, uint64_t pos) {
    FIL *fp = fil(s);
    FRESULT fr = f_lseek(fp, (FSIZE_t)pos);
    if (fr != FR_OK)
        return fs_fat_map(fr);
    return f_tell(fp) < pos && (fp->flag & FA_WRITE) ? FS_NOSPC : FS_OK;
}

static uint64_t fat_tell(const fs_file_store_t *s) {
    return f_tell(cfil(s));
}

static uint64_t fat_size(const fs_file_store_t *s) {
    return f_size(cfil(s));
}

// The first data cluster, 0 while the file is empty (decision 23): what lua_held.c and
// script_fs.c compare today.
static fs_err_t fat_file_id(const fs_file_store_t *s, fs_id_t *id) {
    *id = (fs_id_t){ (uint32_t)cfil(s)->obj.sclust, 0 };
    return FS_OK;
}

static fs_err_t fat_truncate(fs_file_store_t *s) {
    return fs_fat_map(f_truncate(fil(s)));
}

static fs_err_t fat_sync(fs_file_store_t *s) {
    return fs_fat_map(f_sync(fil(s)));
}

// With a time, as tar.c closes an extracted file (#681): FatFs writes the entry, and its date,
// only for a file changed since its last sync, so a write of nothing marks it changed, and the
// date is pinned for get_fattime() during the close alone. A date FAT can't hold: a plain close,
// dated by the clock if the file was written. In the firmware f_close() is fclose_wrap.c's,
// which lets go of the file's lock even when the sync fails (#494).
static fs_err_t fat_close(fs_file_store_t *s, const int64_t *mtime) {
    FIL *fp = fil(s);
    uint16_t fdate, ftime;
    if (!mtime || !timeconv_to_fat(*mtime, &fdate, &ftime))
        return fs_fat_map(f_close(fp));
    UINT bw;
    f_write(fp, "", 0, &bw);
    fattime_pin((uint32_t)fdate << 16 | ftime);
    FRESULT fr = f_close(fp);
    fattime_pin(0);
    return fs_fat_map(fr);
}

// --- names and directories ------------------------------------------------------------------

// f_stat() refuses a directory named by itself (the root, or a path ending in "." or ".."):
// FatFs reads no entry for it. f_opendir() opens one, and the answer is the memory backend's: a
// directory, unnamed, with no date (exFAT's root has none; for another, none was read). Not
// inlined: its DIR is not on the stack with fat_stat()'s FILINFO.
static __attribute__((noinline)) fs_err_t stat_origin(const char *path, fs_stat_t *st) {
    DIR d;
    FRESULT fr = f_opendir(&d, path);
    if (fr != FR_OK)
        return map_name(fr, path);
    f_closedir(&d);
    *st = (fs_stat_t){ .kind = FS_KIND_DIR, .mode = 0755 };
    return FS_OK;
}

// The FILINFO is on this call's stack, about 290 bytes (decision 24: measured, ext4.md §10).
static fs_err_t fat_stat(const char *path, fs_stat_t *st) {
    if (!path_ok(path))
        return FS_INVAL;
    FILINFO fi;
    FRESULT fr = f_stat(path, &fi);
    if (fr == FR_INVALID_NAME && !name_too_long(path))
        return stat_origin(path, st);
    if (fr != FR_OK)
        return map_name(fr, path);
    from_info(&fi, st);
    return FS_OK;
}

static fs_err_t fat_opendir(fs_dir_store_t *s, const char *path) {
    if (!path_ok(path))
        return FS_INVAL;
    fat_dir_t *d = fdir(s);
    d->ended = false;
    d->end_pos = 0;
    return map_name(f_opendir(&d->dir, path), path);
}

static fs_err_t fat_readdir(fs_dir_store_t *s, fs_stat_t *st) {
    fat_dir_t *d = fdir(s);
    st->name[0] = 0;
    if (d->ended)
        return FS_OK;
    FILINFO fi;
    FRESULT fr = f_readdir(&d->dir, &fi);
    if (fr != FR_OK)
        return fs_fat_map(fr);
    if (fi.fname[0])
        from_info(&fi, st);
    return FS_OK;
}

// What walk_dir_size() (files/walk.c) gives: exFAT keeps a directory's size in its entry, which
// f_opendir() read (sclust 0: the root, whose size FatFs doesn't keep).
static uint64_t fat_dir_size(const fs_dir_store_t *s) {
    const DIR *dp = &cfdir(s)->dir;
    return dp->obj.fs && dp->obj.fs->fs_type == FS_EXFAT && dp->obj.sclust ? dp->obj.objsize : 0;
}

// The directory's first cluster, as f_opendir() read it: 0 for the root (decision 23). It stays
// when the directory grows (a contiguous one turned into a FAT chain keeps its first cluster).
static fs_err_t fat_dir_id(const fs_dir_store_t *s, fs_id_t *id) {
    *id = (fs_id_t){ (uint32_t)cfdir(s)->dir.obj.sclust, 0 };
    return FS_OK;
}

// The byte offset of the next entry to read: f_readdir() leaves the DIR past the entry set it
// returned.
static uint64_t fat_dir_tell(const fs_dir_store_t *s) {
    const fat_dir_t *d = cfdir(s);
    return d->ended ? d->end_pos : d->dir.dptr;
}

// By the directory's cluster chain (ffx_dir_seek(), #1036), not by reading the entries before
// the place. A place at or past the directory's last cluster (a directory made again shorter
// than when the place was told) is FR_INT_ERR, after which the DIR is unusable until rewound,
// as lua_held.c's seek_place() did before it moved onto the layer; it then reads as ended, as a place past the last entry
// within the last cluster reads, and as the memory backend has it.
static fs_err_t fat_dir_seek(fs_dir_store_t *s, uint64_t pos) {
    fat_dir_t *d = fdir(s);
    d->ended = false;
    if (pos == 0)
        return fs_fat_map(f_rewinddir(&d->dir));
    FRESULT fr = pos > UINT32_MAX ? FR_INT_ERR : ffx_dir_seek(&d->dir, (DWORD)pos);
    if (fr != FR_INT_ERR)
        return fs_fat_map(fr);
    fr = f_rewinddir(&d->dir);
    if (fr != FR_OK)
        return fs_fat_map(fr);
    d->ended = true;
    d->end_pos = pos;
    return FS_OK;
}

static fs_err_t fat_closedir(fs_dir_store_t *s) {
    fat_dir_t *d = fdir(s);
    d->ended = false;
    return fs_fat_map(f_closedir(&d->dir));
}

static fs_err_t fat_mkdir(const char *path) {
    if (!path_ok(path))
        return FS_INVAL;
    return map_at(f_mkdir(path), false, path);
}

static fs_err_t fat_remove(const char *path) {
    if (!path_ok(path))
        return FS_INVAL;
    return map_at(f_unlink(path), true, path);
}

// FR_DENIED: the new name couldn't be made (its directory full, or the card), as `mv` asks.
static fs_err_t fat_rename(const char *from, const char *to) {
    if (!path_ok(from) || !path_ok(to))
        return FS_INVAL;
    FRESULT fr = f_rename(from, to);
    if (fr == FR_INVALID_NAME && name_too_long(from))
        return FS_NAMETOOLONG;
    return map_at(fr, false, to);
}

// f_utime() and FILINFO's layout depend on FF_USE_CHMOD: a target that found another ffconf.h
// than lib/fatfs/source's would see 0 here and a different FILINFO than ff.c (tar.c checked it
// before it moved onto the layer, #1196).
_Static_assert(FF_USE_CHMOD == 1,
               "FatFs must be built with lib/fatfs/source/ffconf.h (FF_USE_CHMOD 1)");

// FAT's dates: 2-second steps from 1980 to 2107; another is FS_INVAL (§4.4).
static fs_err_t fat_set_times(const char *path, int64_t mtime) {
    if (!path_ok(path))
        return FS_INVAL;
    FILINFO fi;
    if (!timeconv_to_fat(mtime, &fi.fdate, &fi.ftime))
        return FS_INVAL;
    return map_name(f_utime(path, &fi), path);
}

static bool fat_time_ok(int64_t mtime) {
    WORD fdate, ftime;
    return timeconv_to_fat(mtime, &fdate, &ftime);
}

// Mode and owner are fixed over FatFs (§4.5): the name must be there, and nothing changes.
static fs_err_t exists(const char *path) {
    if (!path_ok(path))
        return FS_INVAL;
    FILINFO fi;
    return map_name(f_stat(path, &fi), path);
}

static fs_err_t fat_set_mode(const char *path, unsigned mode) {
    (void)mode;
    return exists(path);
}

static fs_err_t fat_set_owner(const char *path, uint16_t uid, uint16_t gid) {
    (void)uid;
    (void)gid;
    return exists(path);
}

// As `sd` and sdcard_info() count them: the volume's clusters, and the free ones by
// freecount_get(), which feeds the watchdog while it reads. FatFs keeps the free count once it
// has it and updates it as clusters are taken and freed, so only the first call after a mount
// reads the allocation bitmap (a sector per 4096 clusters, about 1,024 on a 128 GB card); every
// later one reads nothing.
static fs_err_t fat_space(uint64_t *total, uint64_t *free_bytes) {
    DWORD free_clusters;
    FATFS *fs;
    FRESULT fr = freecount_get("", &free_clusters, &fs);
    if (fr != FR_OK)
        return fs_fat_map(fr);
    uint64_t cluster = (uint64_t)fs->csize * FF_MAX_SS;
    *total = (uint64_t)(fs->n_fatent - 2) * cluster;
    *free_bytes = (uint64_t)free_clusters * cluster;
    return FS_OK;
}

static fs_card_t fat_card_id(void) {
    return sdcard_generation();
}

// logreaders.c's lookup: the file opened to read and closed again. A file open to write is
// FR_LOCKED (FS_BUSY): the layer asks only before it changes a path in /sys/log, which FatFs's
// lock would refuse for such a file anyway.
static fs_err_t fat_key_of(const char *path, fs_key_t *key) {
    if (!path_ok(path))
        return FS_INVAL;
    LBA_t sect;
    UINT ofs;
    FRESULT fr = logreaders_entry_at(path, &sect, &ofs);
    if (fr != FR_OK)
        return map_name(fr, path);
    *key = key_from(sect, ofs);
    return FS_OK;
}

const fs_backend_t fs_fat_backend = {
    .own_lock = true,
    .kind = "exFAT",                    // what format makes (fat/cardfs.c)
    .format_work = FS_FAT_FORMAT_WORK,
    .no_card = { "The physical drive cannot work", 3 },     // FRESULT_str(FR_NOT_READY)
    .mount = fs_fat_mount,
    .unmount = fs_fat_unmount,
    .format = fs_fat_format,
    .volume = fs_fat_volume,
    .card_event = fs_fat_card_event,
    .open = fat_open,
    .read = fat_read,
    .write = fat_write,
    .seek = fat_seek,
    .tell = fat_tell,
    .size = fat_size,
    .file_id = fat_file_id,
    .truncate = fat_truncate,
    .sync = fat_sync,
    .close = fat_close,
    .stat = fat_stat,
    .opendir = fat_opendir,
    .readdir = fat_readdir,
    .dir_size = fat_dir_size,
    .dir_id = fat_dir_id,
    .dir_tell = fat_dir_tell,
    .dir_seek = fat_dir_seek,
    .closedir = fat_closedir,
    .mkdir = fat_mkdir,
    .remove = fat_remove,
    .rename = fat_rename,
    .set_times = fat_set_times,
    .time_ok = fat_time_ok,
    .set_mode = fat_set_mode,
    .set_owner = fat_set_owner,
    .space = fat_space,
    .card_id = fat_card_id,
    .key_of = fat_key_of,
    .name_fold = fs_fat_name_fold,
};
