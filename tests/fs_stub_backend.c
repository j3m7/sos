// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// TEMPORARY: deleted with tests/stubs/ff.h (#1198).
//
// The file layer's backend over the tests' FatFs stand-in (fs_stub_backend.h). Each call is
// src/fs/fs_fat.c's, over the test's own f_*() instead of FatFs, and with what a stand-in has in
// place of FatFs's internals:
//   - The key for the open-file table: the stand-in FIL's `slot`, the test's file, which is the
//     same for every handle of one file (FatFs's is where the file's entry is).
//   - A close with a time: where the test links src/fs/fat/fattime.c (test_tar), its f_close()
//     dates the file by fattime_pinned() as FatFs's get_fattime() does, and the date is pinned
//     for the close as fs_fat.c pins it, with no second lookup of the name (#681). Elsewhere the
//     stand-ins date nothing at a close, so the time is set after it with f_utime() on the path
//     the handle keeps.
//   - A directory place: the stand-in DIR's `next`, from which every stand-in's f_readdir()
//     reads on; the start is f_readdir(dp, NULL), FatFs's f_rewinddir().
//   - f_lseek(), f_truncate() and f_utime() are not in every test: a test that reaches them
//     through the layer defines them, and one that doesn't gets FS_IO with a message here.
//   - No identity (fs_file_id() and fs_dir_id() give 0), no directory size, no space: the
//     stand-ins keep none.
//   - The case fold for names (fs_name_fold()): ASCII letters to upper case, as fs_mem.c's. The
//     stand-ins have no up-case table (FatFs's ffunicode.c isn't linked), and no test that uses
//     them folds a name through the layer.

#include "fs_stub_backend.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>

#include "ff.h"

#include "fs/fat/fattime.h"
#include "fs/fat/fresult.h"
#include "files/sdcard.h"
#include "fs/fs_fat_denied.h"
#include "time/timeconv.h"

#pragma weak f_lseek
#pragma weak f_truncate
#pragma weak f_utime
#pragma weak fattime_pin                // src/fs/fat/fattime.c, where the test links it

#define NAME_MAX_UNITS 255              // FatFs's FF_MAX_LFN
#define STUB_PATH_MAX 512

// A file handle's state: the stand-in's FIL, and the path for a close with a time.
typedef struct {
    FIL fil;
    char path[STUB_PATH_MAX];
} stub_file_t;

_Static_assert(sizeof(stub_file_t) <= sizeof(fs_file_store_t), "a stub file fits a handle");
_Static_assert(sizeof(DIR) <= sizeof(fs_dir_store_t), "a stand-in DIR fits a directory handle");

static stub_file_t *sfile(fs_file_store_t *s) {
    return (stub_file_t *)(void *)s;
}

static const stub_file_t *csfile(const fs_file_store_t *s) {
    return (const stub_file_t *)(const void *)s;
}

static DIR *sdir(fs_dir_store_t *s) {
    return (DIR *)(void *)s;
}

static const DIR *csdir(const fs_dir_store_t *s) {
    return (const DIR *)(const void *)s;
}

// A stand-in a test didn't define was reached: say which, so the test can define it.
static fs_err_t missing(const char *name) {
    fprintf(stderr, "fs_stub_backend: %s() is not defined by this test\n", name);
    return FS_IO;
}

// --- paths and errors, as fs_fat.c's ------------------------------------------------------------

static bool is_sep(char c) {
    return c == '/' || c == '\\';
}

static bool path_ok(const char *path) {
    if (!is_sep(*path))
        return false;
    for (const unsigned char *p = (const unsigned char *)path; *p; p++)
        if (*p < 0x20 || *p == ':')
            return false;
    return true;
}

static bool name_too_long(const char *path) {
    unsigned units = 0;
    for (const unsigned char *p = (const unsigned char *)path;; p++) {
        if (!*p || is_sep((char)*p)) {
            if (units > NAME_MAX_UNITS)
                return true;
            if (!*p)
                return false;
            units = 0;
        } else if ((*p & 0xC0) != 0x80) {
            units += (*p & 0xF8) == 0xF0 ? 2 : 1;
        }
    }
}

static fs_err_t map(FRESULT fr) {
    switch (fr) {
    case FR_OK:                  return FS_OK;
    case FR_DISK_ERR:            return FS_IO;
    case FR_INT_ERR:             return FS_CORRUPT;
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
    case FILES_FULL:             return FS_NOSPC;
    case FILES_ROTATED:          return FS_REVOKED;
    case FR_LOCKED:              return FS_BUSY;
    case FR_NOT_ENOUGH_CORE:     return FS_NOMEM;
    case FR_TOO_MANY_OPEN_FILES: return FS_NFILE;
    case FR_INVALID_PARAMETER:   return FS_INVAL;
    }
    return FS_IO;
}

static fs_err_t map_name(FRESULT fr, const char *path) {
    return fr == FR_INVALID_NAME && name_too_long(path) ? FS_NAMETOOLONG : map(fr);
}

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

// The stand-in's slot, with hi 1 so that no key is all zeros.
static fs_key_t key_from(const FIL *fp) {
    return (fs_key_t){ .hi = 1, .lo = (uint32_t)fp->slot };
}

static int64_t fat_seconds(uint16_t fdate, uint16_t ftime) {
    if (!fdate)
        return 0;
    return timeconv_from_tm(80 + (fdate >> 9), ((fdate >> 5) & 15) - 1, fdate & 31, ftime >> 11,
                            (ftime >> 5) & 63, (ftime & 31) * 2);
}

static void from_info(const FILINFO *fi, fs_stat_t *st) {
    bool dir = fi->fattrib & AM_DIR;
    st->kind = dir ? FS_KIND_DIR : FS_KIND_FILE;
    st->size = dir ? 0 : fi->fsize;
    st->mtime = fat_seconds(fi->fdate, fi->ftime);
    st->id = (fs_id_t){ 0, 0 };
    st->mode = dir ? 0755 : 0644;
    st->uid = st->gid = 0;
    snprintf(st->name, sizeof st->name, "%s", fi->fname);
}

// --- files ----------------------------------------------------------------------------------

static fs_err_t existing_file(const char *path) {
    FILINFO fi;
    FRESULT fr = f_stat(path, &fi);
    if (fr != FR_OK)
        return map_name(fr, path);
    return fi.fattrib & AM_DIR ? FS_NOENT : FS_OK;
}

static fs_err_t stub_open(fs_file_store_t *s, const char *path, unsigned flags, fs_key_t *key) {
    if (!path_ok(path))
        return FS_INVAL;
    stub_file_t *sf = sfile(s);
    FIL *fp = &sf->fil;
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
    if (seek_end && !f_lseek)
        return missing("f_lseek");
    FRESULT fr = f_open(fp, path, mode);
    if (fr == FR_OK && seek_end) {
        fr = f_lseek(fp, f_size(fp));
        if (fr != FR_OK)
            f_close(fp);
    }
    if (fr != FR_OK)
        return map_at(fr, false, path);
    snprintf(sf->path, sizeof sf->path, "%s", path);
    *key = key_from(fp);
    return FS_OK;
}

static fs_err_t stub_read(fs_file_store_t *s, void *buf, size_t n, size_t *got) {
    UINT br = 0;
    FRESULT fr = f_read(&sfile(s)->fil, buf, n > UINT_MAX ? UINT_MAX : (UINT)n, &br);
    *got = br;
    return map(fr);
}

static fs_err_t stub_write(fs_file_store_t *s, const void *buf, size_t n, size_t *put) {
    if (n > UINT_MAX)
        return FS_INVAL;
    UINT bw = 0;
    FRESULT fr = f_write(&sfile(s)->fil, buf, (UINT)n, &bw);
    *put = bw;
    if (fr != FR_OK)
        return map(fr);
    return bw < n ? FS_NOSPC : FS_OK;
}

static fs_err_t stub_seek(fs_file_store_t *s, uint64_t pos) {
    if (!f_lseek)
        return missing("f_lseek");
    FIL *fp = &sfile(s)->fil;
    FRESULT fr = f_lseek(fp, (FSIZE_t)pos);
    if (fr != FR_OK)
        return map(fr);
    return f_tell(fp) < pos && (fp->mode & FA_WRITE) ? FS_NOSPC : FS_OK;
}

static uint64_t stub_tell(const fs_file_store_t *s) {
    return f_tell(&csfile(s)->fil);
}

static uint64_t stub_size(const fs_file_store_t *s) {
    return f_size(&csfile(s)->fil);
}

static fs_err_t stub_file_id(const fs_file_store_t *s, fs_id_t *id) {
    (void)s;
    *id = (fs_id_t){ 0, 0 };
    return FS_OK;
}

static fs_err_t stub_truncate(fs_file_store_t *s) {
    if (!f_truncate)
        return missing("f_truncate");
    return map(f_truncate(&sfile(s)->fil));
}

static fs_err_t stub_sync(fs_file_store_t *s) {
    return map(f_sync(&sfile(s)->fil));
}

// With a time a FAT date can hold: as fs_fat.c, a write of nothing and the date pinned for the
// close, where the test has fattime.c; else closed, then dated by f_utime(). Another time closes
// plainly, as there.
static fs_err_t stub_close(fs_file_store_t *s, const int64_t *mtime) {
    stub_file_t *sf = sfile(s);
    FILINFO fi;
    bool dated = mtime && timeconv_to_fat(*mtime, &fi.fdate, &fi.ftime);
    if (dated && fattime_pin) {
        UINT bw;
        f_write(&sf->fil, "", 0, &bw);
        fattime_pin((uint32_t)fi.fdate << 16 | fi.ftime);
        FRESULT fr = f_close(&sf->fil);
        fattime_pin(0);
        return map(fr);
    }
    FRESULT fr = f_close(&sf->fil);
    if (fr != FR_OK || !dated)
        return map(fr);
    if (!f_utime)
        return missing("f_utime");
    return map(f_utime(sf->path, &fi));
}

// --- names and directories ------------------------------------------------------------------

// A directory named by itself, which f_stat() refuses as FatFs does: opened to check it, and
// answered unnamed, without a date.
static fs_err_t stat_origin(const char *path, fs_stat_t *st) {
    DIR d;
    FRESULT fr = f_opendir(&d, path);
    if (fr != FR_OK)
        return map_name(fr, path);
    f_closedir(&d);
    *st = (fs_stat_t){ .kind = FS_KIND_DIR, .mode = 0755 };
    return FS_OK;
}

static fs_err_t stub_stat(const char *path, fs_stat_t *st) {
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

static fs_err_t stub_opendir(fs_dir_store_t *s, const char *path) {
    if (!path_ok(path))
        return FS_INVAL;
    return map_name(f_opendir(sdir(s), path), path);
}

static fs_err_t stub_readdir(fs_dir_store_t *s, fs_stat_t *st) {
    st->name[0] = 0;
    FILINFO fi;
    FRESULT fr = f_readdir(sdir(s), &fi);
    if (fr != FR_OK)
        return map(fr);
    if (fi.fname[0])
        from_info(&fi, st);
    return FS_OK;
}

static uint64_t stub_dir_size(const fs_dir_store_t *s) {
    (void)s;
    return 0;
}

static fs_err_t stub_dir_id(const fs_dir_store_t *s, fs_id_t *id) {
    (void)s;
    *id = (fs_id_t){ 0, 0 };
    return FS_OK;
}

static uint64_t stub_dir_tell(const fs_dir_store_t *s) {
    int next = csdir(s)->next;
    return next < 0 ? 0 : (uint64_t)next;
}

static fs_err_t stub_dir_seek(fs_dir_store_t *s, uint64_t pos) {
    if (pos == 0)
        return map(f_readdir(sdir(s), NULL));
    if (pos > INT_MAX)
        return FS_INVAL;
    sdir(s)->next = (int)pos;
    return FS_OK;
}

static fs_err_t stub_closedir(fs_dir_store_t *s) {
    return map(f_closedir(sdir(s)));
}

static fs_err_t stub_mkdir(const char *path) {
    if (!path_ok(path))
        return FS_INVAL;
    return map_at(f_mkdir(path), false, path);
}

static fs_err_t stub_remove(const char *path) {
    if (!path_ok(path))
        return FS_INVAL;
    return map_at(f_unlink(path), true, path);
}

static fs_err_t stub_rename(const char *from, const char *to) {
    if (!path_ok(from) || !path_ok(to))
        return FS_INVAL;
    FRESULT fr = f_rename(from, to);
    if (fr == FR_INVALID_NAME && name_too_long(from))
        return FS_NAMETOOLONG;
    return map_at(fr, false, to);
}

static fs_err_t stub_set_times(const char *path, int64_t mtime) {
    if (!path_ok(path))
        return FS_INVAL;
    FILINFO fi;
    if (!timeconv_to_fat(mtime, &fi.fdate, &fi.ftime))
        return FS_INVAL;
    if (!f_utime)
        return missing("f_utime");
    return map_name(f_utime(path, &fi), path);
}

static fs_err_t exists(const char *path) {
    if (!path_ok(path))
        return FS_INVAL;
    FILINFO fi;
    return map_name(f_stat(path, &fi), path);
}

static fs_err_t stub_set_mode(const char *path, unsigned mode) {
    (void)mode;
    return exists(path);
}

static fs_err_t stub_set_owner(const char *path, uint16_t uid, uint16_t gid) {
    (void)uid;
    (void)gid;
    return exists(path);
}

// The stand-ins keep no free space: tests/stubs/ff.h's f_getfree() says FR_NOT_READY, as no card.
static fs_err_t stub_space(uint64_t *total, uint64_t *free_bytes) {
    (void)total;
    (void)free_bytes;
    DWORD free_clusters;
    FATFS *fs;
    return map(f_getfree("", &free_clusters, &fs));
}

static fs_card_t stub_card_id(void) {
    return sdcard_generation();
}

// As logreaders_entry_at(): the file opened to read and closed again.
static fs_err_t stub_key_of(const char *path, fs_key_t *key) {
    if (!path_ok(path))
        return FS_INVAL;
    FIL f;
    FRESULT fr = f_open(&f, path, FA_READ);
    if (fr != FR_OK)
        return map_name(fr, path);
    *key = key_from(&f);
    f_close(&f);
    return FS_OK;
}

static uint32_t stub_name_fold(uint32_t c) {
    return c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c;
}

const fs_backend_t fs_stub_backend = {
    .own_lock = true,
    .open = stub_open,
    .read = stub_read,
    .write = stub_write,
    .seek = stub_seek,
    .tell = stub_tell,
    .size = stub_size,
    .file_id = stub_file_id,
    .truncate = stub_truncate,
    .sync = stub_sync,
    .close = stub_close,
    .stat = stub_stat,
    .opendir = stub_opendir,
    .readdir = stub_readdir,
    .dir_size = stub_dir_size,
    .dir_id = stub_dir_id,
    .dir_tell = stub_dir_tell,
    .dir_seek = stub_dir_seek,
    .closedir = stub_closedir,
    .mkdir = stub_mkdir,
    .remove = stub_remove,
    .rename = stub_rename,
    .set_times = stub_set_times,
    .set_mode = stub_set_mode,
    .set_owner = stub_set_owner,
    .space = stub_space,
    .card_id = stub_card_id,
    .key_of = stub_key_of,
    .name_fold = stub_name_fold,
};
