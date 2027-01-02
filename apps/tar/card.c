// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The card for tar and unzip as programs: the firmware's file layer (fs/fs.h, files/files.h) and what extracting changes
// (files/extract_card.h), each by a program's calls (files/openfiles_abi.h). tar.c, unzip.c and the rest are the firmware's
// sources as they are; so here every function keeps its firmware's promise, but for one thing: between two calls, and only there,
// another user's command may run. A look and the change that depends on it are therefore one call, or the change names what it saw.
//
// The calls are made as they are and not through the C library, whose paths end at 255 bytes: an archive's may have 511.

#include <stdio.h>
#include <string.h>

#include "apps/tar/host.h"
#ifdef GZIP
#include "files/asdir.h"
#endif
#include "files/extract_card.h"
#include "files/files.h"
#include "files/openfiles_abi.h"
#include "fs/fs.h"
#ifdef PKG
#include "pkg/host.h"
#endif

#ifdef __arm__                          // the host tests have their own (tests/tar_program.c)
int sos(int number, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d) {
    register uintptr_t r0 __asm__("r0") = a;
    register uintptr_t r1 __asm__("r1") = b;
    register uintptr_t r2 __asm__("r2") = c;
    register uintptr_t r3 __asm__("r3") = d;
    register int r12 __asm__("r12") = number;
    __asm__ volatile("svc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3), "r"(r12) : "memory");
    return (int)r0;
}
#endif

static int on(int number, const char *path, uintptr_t c, uintptr_t d) {
    return sos(number, (uintptr_t)path, strlen(path), c, d);
}

// --- the card it began on ---

static uint32_t card;                   // the first one that an answer named; 0: none yet
static bool other_card;                 // another one since

static bool same_card(uint32_t now) {
    if (!card)
        card = now;
    other_card |= now != card;
    return !other_card;
}

// What was open before a change of the card answers afterwards as on a card that fails: asked whether it is that.
static bool moved_card(void) {
    sos_stat_t st;
    return other_card || (sos(SOS_CALL_STAT, (uintptr_t)"/", 1, (uintptr_t)&st, sizeof st) >= 0 && !same_card(st.card));
}

// Before anything is opened: what is opened later and answers without naming its card is on this one or fails.
void card_begin(void) { (void)moved_card(); }

// FS_NOCARD: another card than it began on.
static fs_err_t err_of(int answer) {
    static const struct { int16_t number; uint8_t err; } ERRORS[] = {
        { SOS_ENOENT, FS_NOENT }, { SOS_EEXIST, FS_EXIST }, { SOS_ENOTDIR, FS_NOTDIR }, { SOS_EISDIR, FS_ISDIR },
        { SOS_ENOTEMPTY, FS_NOTEMPTY }, { SOS_EACCES, FS_ACCES }, { SOS_EBUSY, FS_BUSY }, { SOS_ENOSPC, FS_NOSPC },
        { SOS_ENFILE, FS_NFILE }, { SOS_EMFILE, FS_NFILE }, { SOS_ENAMETOOLONG, FS_NAMETOOLONG }, { SOS_EINVAL, FS_INVAL },
        { SOS_ENOMEM, FS_NOMEM }, { SOS_ESTALE, FS_REVOKED }, { SOS_EROFS, FS_ROFS },
    };
    if (answer >= 0)
        return FS_OK;
    if ((answer == -SOS_EIO || answer == -SOS_ESTALE || answer == -SOS_EBADF) && moved_card())
        return FS_NOCARD;
    for (size_t i = 0; i < sizeof ERRORS / sizeof *ERRORS; i++)
        if (ERRORS[i].number == -answer)
            return ERRORS[i].err;
    return FS_IO;
}

// fs.c's words.
const char *fs_strerror(fs_err_t err) {
    static const char *const words[] = {
        [FS_OK] = "Succeeded", [FS_NOENT] = "no such file", [FS_NOPATH] = "no such directory", [FS_EXIST] = "already exists",
        [FS_NOTDIR] = "not a directory", [FS_ISDIR] = "is a directory", [FS_NOTEMPTY] = "directory not empty",
        [FS_ACCES] = "permission denied", [FS_BUSY] = "in use by another command", [FS_NOSPC] = "the card is full",
        [FS_NFILE] = "too many files open at once", [FS_NAMETOOLONG] = "name too long", [FS_INVAL] = "invalid name",
        [FS_IO] = "the card failed a read or write (sd shows the counts)",
        [FS_NOCARD] = FILES_CARD_CHANGED,
        [FS_NOMEM] = "not enough memory for the file system", [FS_STALE] = "The file/directory object is invalid",
        [FS_REVOKED] = "the file was changed or removed meanwhile: open it again",
        [FS_ROFS] = "the card is read-only after an error: sd unmount, then sd mount",
    };
    return (size_t)err < sizeof words / sizeof *words && words[err] ? words[err] : "Unknown";
}

// --- files ---

// A handle here: the call's number and one in part.cookie (0: closed), and in flags what MADE says.
#define MADE 0x80u                      // by files_open_new()

static int number_of(const fs_file_t *f) {
    return (int)f->part.cookie - 1;
}

static fs_err_t status(int number, uintptr_t what, uintptr_t len, sos_stat_t *st) {
    int n = number == SOS_CALL_FSTAT ? sos(number, what, (uintptr_t)st, sizeof *st, 0)
                                     : sos(number, what, len, (uintptr_t)st, sizeof *st);
    if (n < 0)
        return err_of(n);
    return st->bytes == sizeof *st && same_card(st->card) ? FS_OK : FS_NOCARD;
}

static fs_err_t stat_at(const char *path, sos_stat_t *st) {
    return status(SOS_CALL_STAT, (uintptr_t)path, strlen(path), st);
}

static uint8_t kind_of(uint32_t mode) {
    switch (mode & 0170000u) {
    case SOS_S_IFREG: return FS_KIND_FILE;
    case SOS_S_IFDIR: return FS_KIND_DIR;
    case SOS_S_IFLNK: return FS_KIND_LINK;
    default:          return FS_KIND_OTHER;
    }
}

// The calls have one number for a file that isn't there and for a directory on the way.
static bool parent_missing(const char *path) {
    const char *slash = strrchr(path, '/');
    sos_stat_t st;
    return slash && slash > path && sos(SOS_CALL_STAT, (uintptr_t)path, (uintptr_t)(slash - path), (uintptr_t)&st, sizeof st) == -SOS_ENOENT;
}

static fs_err_t open_with(fs_file_t *f, const char *path, uint32_t flags, uint32_t mode) {
    int n = on(SOS_CALL_OPEN, path, flags, mode);
    memset(f, 0, sizeof *f);
    f->part.cookie = n < 0 ? 0 : (uint32_t)n + 1;
    fs_err_t err = err_of(n);
    return err == FS_NOENT && parent_missing(path) ? FS_NOPATH : err;
}
static fs_err_t open_as(fs_file_t *f, const char *path, uint32_t flags) { return open_with(f, path, flags, FS_MODE_FILE_PRIVATE); }

// The calls take seconds of 32 bits: a date outside them must not become another one. The card holds fewer still, and says so.
static const fs_time_t *sayable(const fs_time_t *date) {
    return date && date->sec >= 0 && date->sec <= UINT32_MAX ? date : NULL;
}

#ifdef PKG
fs_err_t fs_open(fs_file_t *f, const fs_cred_t *who, const char *path, unsigned flags) {
    (void)who;
    uint32_t how = flags & FS_O_WRITE ? SOS_O_WRONLY : SOS_O_RDONLY;
    how |= (flags & FS_O_CREATE ? SOS_O_CREAT : 0u) | (flags & FS_O_EXCL ? SOS_O_EXCL : 0u);
    fs_err_t err = open_with(f, path, how, flags & FS_O_PRIVATE ? FS_MODE_FILE_PRIVATE : FS_MODE_FILE);
    if (err != FS_OK || !(flags & FS_O_CREATE))
        return err;
    sos_stat_t st;                          // the open doesn't say on which card it is
    err = status(SOS_CALL_FSTAT, (uintptr_t)number_of(f), 0, &st);
    if (err != FS_OK)
        (void)fs_close(f);
    return err;
}
#else
// Only to read: what these programs write, files_open_new() makes.
fs_err_t fs_open(fs_file_t *f, const fs_cred_t *who, const char *path, unsigned flags) {
#ifdef GZIP
    clock_fresh();                          // each file's time is shown
#endif
    (void)who;
    if (flags != FS_O_READ)
        return FS_INVAL;
    return open_as(f, path, SOS_O_RDONLY);
}
#endif

fs_err_t fs_read(fs_file_t *f, void *buf, size_t n, size_t *got) {
    *got = 0;
    while (*got < n) {
        int r = sos(SOS_CALL_READ, (uintptr_t)number_of(f), (uintptr_t)buf + *got, n - *got, 0);
        if (r < 0)
            return err_of(r);
        if (!r)
            break;
        *got += (size_t)r;
    }
    return FS_OK;
}

fs_err_t fs_write(fs_file_t *f, const void *buf, size_t n, size_t *put) {
    *put = 0;
    while (*put < n) {
        int r = sos(SOS_CALL_WRITE, (uintptr_t)number_of(f), (uintptr_t)buf + *put, n - *put, 0);
        if (r <= 0)
            return r ? err_of(r) : FS_NOSPC;
        *put += (size_t)r;
    }
    return FS_OK;
}

fs_err_t fs_seek(fs_file_t *f, uint64_t pos) {
    int64_t at = (int64_t)pos;
    return err_of(sos(SOS_CALL_LSEEK, (uintptr_t)number_of(f), (uintptr_t)&at, SOS_SEEK_SET, 0));
}

fs_err_t fs_file_id(const fs_file_t *f, fs_id_t *id) {
    sos_stat_t st;
    fs_err_t err = status(SOS_CALL_FSTAT, (uintptr_t)number_of(f), 0, &st);
    if (err == FS_OK)
        *id = (fs_id_t){ st.ino, st.gen };
    return err;
}

uint64_t fs_size(const fs_file_t *f) {
    sos_stat_t st;
    return status(SOS_CALL_FSTAT, (uintptr_t)number_of(f), 0, &st) == FS_OK ? st.size : 0;
}

fs_err_t files_sync_if_due(fs_file_t *f, uint64_t *synced_at) {
    uint64_t now = time_us_64();
    if (now - *synced_at < SYNC_EVERY_US)
        return FS_OK;
    *synced_at = now;
    return err_of(sos(SOS_CALL_FSYNC, (uintptr_t)number_of(f), 0, 0, 0));
}

// Which file the last one made was, asked as it was closed still private. Only such a one is changed by its name afterwards
// (extract_far_mode(), files_install_part()): a file that gets its mode as it is closed saves the call.
static fs_id_t private_one;

static fs_err_t close_as(fs_file_t *f, const fs_time_t *date, uint32_t mode) {
    if (!f->part.cookie)
        return FS_STALE;
    uintptr_t n = (uintptr_t)number_of(f);
    fs_err_t err = FS_OK, closed;
    date = sayable(date);
    if ((f->flags & MADE) && mode == SOS_MODE_KEEP)
        err = fs_file_id(f, &private_one);
    if (date || mode != SOS_MODE_KEEP) {
        int set = sos(SOS_CALL_FSETATTR, n, mode, date ? (uint32_t)date->sec : 0, date ? date->nsec : SOS_UTIME_OMIT);
        if (date && set == -SOS_EINVAL) // as extract_dir_finish()
            set = sos(SOS_CALL_FSETATTR, n, mode, 0, SOS_UTIME_OMIT);
        err = err == FS_OK ? err_of(set) : err;
    }
    f->part.cookie = 0;
    closed = err_of(sos(SOS_CALL_CLOSE, n, 0, 0, 0));
    return err == FS_OK ? closed : err;
}

fs_err_t fs_close(fs_file_t *f) {
#ifdef GZIP
    clock_fresh();
#endif
    return close_as(f, NULL, SOS_MODE_KEEP);
}
fs_err_t fs_close_at(fs_file_t *f, fs_time_t date) { return close_as(f, &date, SOS_MODE_KEEP); }
fs_err_t fs_close_as(fs_file_t *f, const fs_cred_t *who, const fs_time_t *date, unsigned mode) {
    (void)who;
    return close_as(f, date, mode);
}

static void fill(fs_stat_t *to, const sos_stat_t *st) {
    to->size = st->size;
    to->mtime = (fs_time_t){ st->mtime, st->mtime_nsec };
    to->id = (fs_id_t){ st->ino, st->gen };
    to->mode = (uint16_t)(st->mode & 07777u);
    to->uid = (uint16_t)st->uid;
    to->gid = (uint16_t)st->gid;
    to->kind = kind_of(st->mode);
}

fs_err_t fs_stat(const fs_cred_t *who, const char *path, fs_stat_t *to) {
    (void)who;
    sos_stat_t st;
    fs_err_t err = stat_at(path, &st);
    if (err == FS_OK) {
        fill(to, &st);
        to->name[0] = '\0';             // nobody here asks
    }
    return err;
}

fs_err_t fs_fstat(const fs_file_t *f, fs_stat_t *to) {
    sos_stat_t st;
    fs_err_t err = status(SOS_CALL_FSTAT, (uintptr_t)number_of(f), 0, &st);
    memset(to, 0, sizeof *to);
    if (err == FS_OK)
        fill(to, &st);
    return err;
}

// --- directories ---

#define DIRS 2                          // openfiles.h: a program's

static struct {
    bool open;
    int number, at, end;
    _Alignas(4) char buf[1024];
    char path[SOS_PATH_LONG + 2];       // with a '/'
} dirs[DIRS];

static int root = -1;                   // "/", open as long as nothing else needs the place: no one unmounts the card

files_hold_t files_hold(void) {
    root = sos(SOS_CALL_OPENDIR, (uintptr_t)"/", 1, 0, 0);
    return 0;
}

void files_release(files_hold_t hold) {
    (void)hold;
    if (root >= 0)
        sos(SOS_CALL_CLOSEDIR, (uintptr_t)root, 0, 0, 0);
    root = -1;
}

bool files_card_changed(files_hold_t hold) {
    (void)hold;
    return other_card;
}

fs_err_t fs_opendir(fs_dir_t *d, const fs_cred_t *who, const char *path) {
    (void)who;
    memset(d, 0, sizeof *d);
    size_t len = strlen(path);
    unsigned i = 0;
    while (i < DIRS && dirs[i].open)
        i++;
    if (i == DIRS)
        return FS_NFILE;
    if (len > SOS_PATH_LONG)
        return FS_NAMETOOLONG;
    int n = on(SOS_CALL_OPENDIR, path, 0, 0);
    if (n == -SOS_EMFILE && root >= 0) {
        files_release(0);
        n = on(SOS_CALL_OPENDIR, path, 0, 0);
    }
    if (n < 0)
        return err_of(n);
    dirs[i].open = true;
    dirs[i].number = n;
    dirs[i].at = dirs[i].end = 0;
    memcpy(dirs[i].path, path, len);
    if (len > 1)
        dirs[i].path[len++] = '/';
    dirs[i].path[len] = '\0';
    d->part.cookie = i + 1;
    return FS_OK;
}

fs_err_t fs_closedir(fs_dir_t *d) {
    unsigned i = d->part.cookie - 1;
    if (i >= DIRS || !dirs[i].open)
        return FS_STALE;
    dirs[i].open = false;
    d->part.cookie = 0;
    return err_of(sos(SOS_CALL_CLOSEDIR, (uintptr_t)dirs[i].number, 0, 0, 0));
}

// The firmware's gives each entry's attributes with its name. Here they are a call of their own, and the name may be gone by then:
// then it was never there. One that may be listed but not looked at has its name and kind, and the open says why it can't be read.
fs_err_t fs_readdir(fs_dir_t *d, fs_stat_t *to) {
    unsigned i = d->part.cookie - 1;
    if (i >= DIRS || !dirs[i].open)
        return FS_STALE;
    for (;;) {
        if (dirs[i].at == dirs[i].end) {
            int n = sos(SOS_CALL_READDIR, (uintptr_t)dirs[i].number, (uintptr_t)dirs[i].buf, sizeof dirs[i].buf, 0);
            if (n < 0)
                return err_of(n);
            dirs[i].at = 0;
            dirs[i].end = n;
            if (!n) {
                to->name[0] = '\0';
                return FS_OK;
            }
        }
        const sos_dirent_t *e = (const sos_dirent_t *)(const void *)(dirs[i].buf + dirs[i].at);
        const char *name = (const char *)e + e->name_at;
        dirs[i].at += e->bytes;
        char path[2 * SOS_PATH_LONG + 2];
        size_t dir = strlen(dirs[i].path), n = strlen(name);
        memset(to, 0, sizeof *to);
        memcpy(to->name, name, n + 1);
        to->kind = e->kind == SOS_DT_DIR ? FS_KIND_DIR : e->kind == SOS_DT_REG ? FS_KIND_FILE
                 : e->kind == SOS_DT_LNK ? FS_KIND_LINK : FS_KIND_OTHER;
        if (dir + n > SOS_PATH_LONG)
            return FS_OK;               // tar_create.c says it: too long
        memcpy(path, dirs[i].path, dir);
        memcpy(path + dir, name, n + 1);
        sos_stat_t st;
        fs_err_t err = stat_at(path, &st);
        if (err == FS_NOENT)
            continue;
        if (err == FS_OK)
            fill(to, &st);
        return err == FS_ACCES ? FS_OK : err;
    }
}

// --- what extracting changes ---

fs_err_t extract_dir_make(const fs_cred_t *who, const char *path, bool is_private, fs_id_t *id, fs_err_t *look) {
    (void)who;
    sos_stat_t st;
    int n = on(SOS_CALL_MKDIR_STAT, path, (is_private ? FS_MODE_DIR_PRIVATE : FS_MODE_DIR) | sizeof st << 16, (uintptr_t)&st);
    *look = err_of(n);
    if (n == (int)sizeof st) {
        *id = (fs_id_t){ st.ino, st.gen };
        if (!same_card(st.card)) {      // made on a card that isn't this one's: it goes again
            on(SOS_CALL_RMDIR, path, 0, 0);
            *look = FS_NOCARD;
        }
    }
    return *look;
}

static sos_attr_if_t the_one(const fs_id_t *id) {
    return (sos_attr_if_t){ .ino = id->ino, .gen = id->gen, .card = card, .mode = SOS_MODE_KEEP, .nsec = SOS_UTIME_OMIT };
}

static int set_if(const char *path, const sos_attr_if_t *a) {
    return on(SOS_CALL_SETATTR_IF, path, (uintptr_t)a, sizeof *a);
}

static extract_ours_t ours_by(fs_err_t err) {
    return err == FS_OK ? EXTRACT_OURS
         : err == FS_REVOKED || err == FS_NOENT || err == FS_NOTDIR ? EXTRACT_OTHER : EXTRACT_UNKNOWN;
}

extract_ours_t extract_dir_finish(const fs_cred_t *who, const char *path, const fs_id_t *id, const fs_time_t *date, unsigned mode) {
    (void)who;
    sos_attr_if_t a = the_one(id);
    date = sayable(date);
    if (date) {
        a.sec = (uint32_t)date->sec;
        a.nsec = date->nsec;
    }
    if (mode != EXTRACT_KEEP_MODE)
        a.mode = mode;
    int n = set_if(path, &a);
    if (date && n == -SOS_EINVAL) {     // a date that the card can't hold: the mode alone
        a.nsec = SOS_UTIME_OMIT;
        n = set_if(path, &a);
    }
    return ours_by(err_of(n));
}

void extract_dir_narrow(const fs_cred_t *who, const char *path, unsigned mode) {
    (void)who;
    sos_stat_t st;
    if (stat_at(path, &st) != FS_OK || kind_of(st.mode) != FS_KIND_DIR || !(st.mode & 07777u & ~mode))
        return;
    fs_id_t id = { st.ino, st.gen };
    sos_attr_if_t a = the_one(&id);
    a.mode = mode;
    a.flags = SOS_ATTR_NARROW;
    set_if(path, &a);                   // refused if it isn't the caller's own: then it stays
}

// The two that name no identity: what is in the way goes, whichever it is by now. But never on another card.
static fs_err_t remove_by(int number, const char *path) {
    sos_stat_t st;
    fs_err_t err = stat_at(path, &st);
    return err == FS_OK ? err_of(on(number, path, 0, 0)) : err;
}

fs_err_t extract_dir_remove(shell_t *sh, const char *path, const char **in_use) {
    (void)sh;
    fs_err_t err = remove_by(SOS_CALL_RMDIR, path);
    *in_use = err == FS_BUSY ? "a directory in use is in the way" : NULL;
    return err;
}

fs_err_t extract_file_remove(const fs_cred_t *who, const char *path) {
    (void)who;
    return remove_by(SOS_CALL_UNLINK, path);
}

// `like`: the name of the file beside `to` whose mode and owner it takes, or NULL.
static fs_err_t rename_as(const char *from, const char *to, uint32_t flags, const char *like) {
    char both[SOS_PATH_LONG + 1 + 256];
    size_t n = strlen(to), m = like ? strlen(like) : 0;
    if (n > SOS_PATH_LONG || m > 255)
        return FS_NAMETOOLONG;
    memcpy(both, to, n);
    memcpy(both + n, like ? like : "", m);
    return err_of(sos(SOS_CALL_RENAME_AS, (uintptr_t)from, strlen(from), (uintptr_t)both,
                      n | flags | SOS_RENAME_PERM(m)));
}
static fs_err_t rename_mine(const char *from, const char *to, uint32_t flags, const char *like) {
    return rename_as(from, to, flags | SOS_RENAME_MINE, like);
}

fs_err_t extract_part_place(const fs_cred_t *who, const char *part, const char *dest, const fs_id_t *id, bool look, bool replace,
                            extract_ours_t *ours) {
    (void)who, (void)id, (void)look;    // the mark knows which file it is
    fs_err_t err = rename_mine(part, dest, replace ? 0 : SOS_RENAME_NEW, NULL);
    if (err == FS_NOENT)                // the file, or the directory it is to come to
        err = parent_missing(dest) ? FS_NOPATH : FS_REVOKED;
    *ours = err == FS_REVOKED ? EXTRACT_OTHER : EXTRACT_OURS;
    return err;
}

void extract_far_mode(const fs_cred_t *who, const char *dest, const fs_id_t *id, unsigned mode) {
    (void)who, (void)id;
    sos_attr_if_t a = the_one(&private_one);
    a.mode = mode;
    set_if(dest, &a);
}

fs_err_t extract_part_drop(const fs_cred_t *who, const char *part, const fs_id_t *id) {
    (void)who, (void)id;
    fs_err_t err = err_of(on(SOS_CALL_KEEP, part, 1, 0));
    return err == FS_REVOKED ? FS_NOENT : err;
}

// --- a file of its own ---

// *made stays empty: no function here goes by it (private_one).
fs_err_t files_open_new(fs_file_t *f, const fs_cred_t *who, const char *path, fs_id_t *made) {
    (void)who;
    *made = (fs_id_t){ 0 };
    fs_err_t err = open_as(f, path, SOS_O_WRONLY | SOS_O_CREAT | SOS_O_EXCL | SOS_O_UNFINISHED);
    if (err == FS_OK) {                 // the open doesn't say on which card it is
        sos_stat_t st;
        err = status(SOS_CALL_FSTAT, (uintptr_t)number_of(f), 0, &st);
        if (err != FS_OK) {
            (void)on(SOS_CALL_KEEP, path, 1, 0);
            (void)fs_close(f);
        }
    }
    f->flags = MADE;
    return err;
}

static bool no_name(fs_err_t err) {
    return err == FS_NOENT || err == FS_NOPATH || err == FS_NOTDIR;
}

bool files_remove_made(shell_t *sh, const char *cmd, const fs_cred_t *who, const char *path, const fs_id_t *made) {
    fs_err_t err = extract_part_drop(who, path, made);
    if (err == FS_OK)
        return true;
    if (no_name(err))
        say_all(sh, cmd, ": ", path, ": the temporary file is gone, or another is in its place", NULL);
    else
        say_all(sh, cmd, ": ", path, " is left: ", fs_strerror(err), NULL);
    return false;
}

void files_part_exists(shell_t *sh, const char *cmd, const char *part) {
    say_all(sh, cmd, ": ", part, ": exists (move or remove it)", NULL);
}

// How it ended. As the firmware's (files.c), whose comment says when `part` stays.
static files_install_t placed(shell_t *sh, const char *cmd, const char *what, const char *part, const char *dest, bool replace,
                              fs_err_t err, const char **why) {
    *why = NULL;
    if (err == FS_OK)
        return FILES_INSTALLED;
    sos_stat_t st;
    fs_err_t at = stat_at(dest, &st);
    bool is_dir = at == FS_OK && kind_of(st.mode) == FS_KIND_DIR;
    *why = is_dir ? fs_strerror(FS_ISDIR) : err == FS_EXIST && !replace ? "exists (-f replaces it)" : fs_strerror(err);
    if (!replace || is_dir || no_name(at) || no_name(err) || err == FS_REVOKED || on(SOS_CALL_KEEP, part, 0, 0) < 0)
        return FILES_NOT_INSTALLED;
    say_all(sh, cmd, ": ", dest, ": ", *why, NULL);
    say_all(sh, cmd, ": the ", what, " is in ", part, NULL);
    *why = "not replaced";
    return FILES_KEPT;
}

files_install_t files_install_part(shell_t *sh, const char *cmd, const char *what, const char *part, const fs_id_t *made,
                                   const char *dest, bool replace, unsigned fresh, const char **why) {
    (void)made;
    const char *slash = strrchr(dest, '/');
    fs_err_t err = replace ? rename_mine(part, dest, 0, slash ? slash + 1 : dest) : FS_NOENT;
    if (err == FS_NOENT) {              // none there to replace, or to be like
        sos_attr_if_t a = the_one(&private_one);
        a.mode = fresh & ~FS_UMASK;
        err = err_of(set_if(part, &a));
        if (err == FS_OK)
            err = rename_mine(part, dest, SOS_RENAME_NEW, NULL);
    }
    return placed(sh, cmd, what, part, dest, replace, err, why);
}

#ifdef GZIP
// The mode and the owner by the open input, not by a name; between the two calls nobody's file takes the place of ours.
files_install_t files_install_part_as(shell_t *sh, const char *cmd, const char *what, const char *part, const fs_id_t *made,
                                      const char *dest, bool replace, const files_perm_t *from, const char **why) {
    (void)made;
    fs_err_t err = err_of(on(SOS_CALL_TAKE_PERM, part, (uintptr_t)number_of(from->of), 0));
    if (err == FS_OK)
        err = rename_mine(part, dest, replace ? 0 : SOS_RENAME_NEW, NULL);
    return placed(sh, cmd, what, part, dest, replace, err, why);
}

fs_err_t files_remove_same(const fs_cred_t *who, const char *path, const files_seen_t *seen) {
    (void)who;
    sos_file_same_t is = { seen->id.ino, seen->id.gen, card, seen->mtime.nsec, seen->mtime.sec, seen->size };
    return err_of(on(SOS_CALL_UNLINK_IF, path, (uintptr_t)&is, sizeof is));
}

fs_err_t files_may_pass(const char *dir) { return err_of(on(SOS_CALL_ACCESS, dir, SOS_X_OK, 0)); }

// SOS has what an output is given its mode by, and the removal of a file that is as it was: asked before any work is done. No file is either.
bool card_serves(void) {
    sos_file_same_t none = { .card = 1 };
    int r = sos(SOS_CALL_UNLINK_IF, (uintptr_t)"/", 1, (uintptr_t)&none, sizeof none);
    return r != -SOS_ENOSYS && r != -SOS_EINVAL && sos(SOS_CALL_TAKE_PERM, (uintptr_t)"/", 1, (uintptr_t)-1, 0) != -SOS_ENOSYS;
}
#endif

#ifdef PKG
fs_err_t fs_sync(fs_file_t *f) { return err_of(sos(SOS_CALL_FSYNC, (uintptr_t)number_of(f), 0, 0, 0)); }

// A change by name alone: never on another card than the one it began on, as far as a look just before can tell.
static fs_err_t by_name(int number, const char *path, uintptr_t c, uintptr_t d) {
    if (moved_card())
        return FS_NOCARD;
    fs_err_t err = err_of(on(number, path, c, d));
    return err == FS_NOENT && parent_missing(path) ? FS_NOPATH : err;
}

fs_err_t fs_mkdir_flags(const fs_cred_t *who, const char *path, unsigned flags) {
    (void)who;
    return by_name(SOS_CALL_MKDIR, path, flags & FS_O_PRIVATE ? FS_MODE_DIR_PRIVATE : FS_MODE_DIR, 0);
}
fs_err_t fs_mkdir(const fs_cred_t *who, const char *path) { return fs_mkdir_flags(who, path, 0); }

fs_err_t fs_remove(const fs_cred_t *who, const char *path) {
    (void)who;
    fs_err_t err = by_name(SOS_CALL_UNLINK, path, 0, 0);
    return err == FS_ISDIR ? by_name(SOS_CALL_RMDIR, path, 0, 0) : err;
}

static fs_err_t rename_over(const char *from, const char *to, uint32_t flags, const char *like) {
    return moved_card() ? FS_NOCARD : rename_as(from, to, flags, like);
}

fs_err_t fs_rename(const fs_cred_t *who, const char *from, const char *to, unsigned flags) {
    (void)who;
    return rename_over(from, to, flags & FS_RENAME_REPLACE ? 0 : SOS_RENAME_NEW, NULL);
}

fs_err_t pkg_put_program(const fs_cred_t *who, const char *from, const char *to) {
    sos_stat_t st;
    fs_err_t err = stat_at(to, &st);
    if (err != FS_OK)
        return err == FS_NOENT ? fs_rename(who, from, to, 0) : err;
    if (kind_of(st.mode) != FS_KIND_FILE)
        return fs_rename(who, from, to, FS_RENAME_REPLACE);
    uint32_t mode = st.mode & 0755u;
    bool closed = mode != 0755u, group = !who->uid && !st.uid && st.gid;
    if (!group) {
        err = closed ? by_name(SOS_CALL_CHMOD, from, mode, 0) : FS_OK;
        return err == FS_OK ? fs_rename(who, from, to, FS_RENAME_REPLACE) : err;
    }
    // The group is the old one's to give, and with it comes its mode: no more than a new one's first.
    if ((st.mode & 07777u) != mode)
        err = by_name(SOS_CALL_CHMOD, to, mode, 0);
    const char *slash = strrchr(to, '/');
    return err == FS_OK ? rename_over(from, to, 0, slash ? slash + 1 : to) : err;
}
#endif
