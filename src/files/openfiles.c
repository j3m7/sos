// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See openfiles.h.

#include "files/openfiles.h"

#include <string.h>

#include "files/path.h"
#include "fs/fs_backend.h"

#define DIRENTS_MAX 32                  // the entries of one readdir

int32_t openfiles_errno(fs_err_t err) {
    switch (err) {
    case FS_OK:          return 0;
    case FS_NOENT:
    case FS_NOPATH:      return SOS_ENOENT;
    case FS_EXIST:       return SOS_EEXIST;
    case FS_NOTDIR:      return SOS_ENOTDIR;
    case FS_ISDIR:       return SOS_EISDIR;
    case FS_NOTEMPTY:    return SOS_ENOTEMPTY;
    case FS_ACCES:
    case FS_NOEXEC:      return SOS_EACCES;
    case FS_BUSY:        return SOS_EBUSY;
    case FS_NOSPC:       return SOS_ENOSPC;
    case FS_NFILE:       return SOS_ENFILE;
    case FS_NAMETOOLONG: return SOS_ENAMETOOLONG;
    case FS_INVAL:       return SOS_EINVAL;
    case FS_NOMEM:       return SOS_ENOMEM;
    case FS_REVOKED:     return SOS_ESTALE;
    case FS_ROFS:        return SOS_EROFS;
    case FS_IO:
    case FS_NOCARD:
    case FS_STALE:
    case FS_CORRUPT:     return SOS_EIO;
    }
    return SOS_EIO;
}

bool openfiles_begin(openfiles_t *c, openfiles_paths_t *paths, const fs_cred_t *who, const char *cwd) {
    memset(c, 0, sizeof *c);
    c->who = who;
    c->paths = paths;
    return path_resolve("/", cwd, paths->cwd, sizeof paths->cwd);
}

// A call's answer from the layer's: 0, or an error's number negated, and the error kept for ans->err.
static int32_t answer(openfiles_t *c, fs_err_t err) {
    c->err = err;
    return -openfiles_errno(err);
}

// What is open holds the files layer (files/holds.h): the card isn't unmounted or formatted under it.
static fs_err_t file_close(openfile_t *n) {
    n->open = false;                    // whatever the close says
    fs_err_t err = fs_close(&n->f);
    files_release(n->hold);
    return err;
}

static fs_err_t dir_close(opendir_t *d) {
    d->open = false;
    fs_err_t err = fs_closedir(&d->d);
    files_release(d->hold);
    return err;
}

static openfile_t *file_of(openfiles_t *c, uint32_t n) {
    uint32_t i = n - SOS_FD_FIRST;      // a number below it becomes a huge one
    return i < OPENFILES_FILES && c->files[i].open ? &c->files[i] : NULL;
}

static opendir_t *dir_of(openfiles_t *c, uint32_t n) {
    return n < OPENFILES_DIRS && c->dirs[n].open ? &c->dirs[n] : NULL;
}

// How a path ends as the program wrote it. path_resolve() drops it, but a path that ends in a slash
// or a dot names a directory and nothing else.
typedef enum { END_NAME, END_SLASH, END_DOT } ending_t;

static ending_t ending_of(const char *path, uint32_t len) {
    if (path[len - 1] == '/')
        return END_SLASH;
    const char *last = strrchr(path, '/');
    last = last ? last + 1 : path;
    return !strcmp(last, ".") || !strcmp(last, "..") ? END_DOT : END_NAME;
}

// The path in data[0..len) made absolute in `out`: 0, or an error's number. "x/../a" is "a" even
// where there is no x: ".." is taken off as text, as the shell's paths are.
static int32_t path_in(const openfiles_t *c, const uint8_t *data, uint32_t len, char *out,
                       ending_t *end) {
    char *path = c->paths->asked;
    _Static_assert(OPENFILES_PATH == SOS_PATH_LONG + 1, "a call's longest path");
    if (len > SOS_PATH_LONG)
        return SOS_ENAMETOOLONG;
    if (!len)
        return SOS_ENOENT;
    memcpy(path, data, len);                    // first: who asks may still write to `data`
    if (memchr(path, 0, len))
        return SOS_EINVAL;
    path[len] = 0;
    *end = ending_of(path, len);
    return path_resolve(c->paths->cwd, path, out, OPENFILES_PATH) ? 0 : SOS_ENAMETOOLONG;
}

// What is at c->paths->path, for a path that ends as `end`: an error too when it must be a directory and isn't.
static fs_err_t stat_as(const openfiles_t *c, ending_t end, fs_stat_t *st) {
    fs_err_t err = fs_stat(c->who, c->paths->path, st);
    return err == FS_OK && end != END_NAME && st->kind != FS_KIND_DIR ? FS_NOTDIR : err;
}

// A new file at c->paths->path, open in *n, with its mode. FS_EXIST when there is one.
static fs_err_t file_make(openfiles_t *c, openfile_t *n, unsigned access, uint32_t asked) {
    unsigned mode = asked & 0777 & ~FS_UMASK;
    fs_err_t err = fs_open(&n->f, c->who, c->paths->path,
                           access | FS_O_CREATE | FS_O_EXCL | FS_O_PRIVATE);
    if (err != FS_OK || mode == FS_MODE_FILE_PRIVATE)
        return err;
    // Private first, so that a failure or a power cut in between never leaves it open to more.
    err = fs_set_mode(c->who, c->paths->path, mode);
    if (err != FS_OK) {
        (void)fs_close(&n->f);
        (void)fs_remove(c->who, c->paths->path);
    }
    return err;
}

// c->paths->path as it is, emptied with `trunc`. The layer empties only where it may create, so a file
// that must be there is looked for first; nothing comes between, all of it is one pass.
static fs_err_t file_there(openfiles_t *c, openfile_t *n, unsigned access, bool trunc) {
    if (!trunc)
        return fs_open(&n->f, c->who, c->paths->path, access);
    fs_stat_t st;
    fs_err_t err = fs_stat(c->who, c->paths->path, &st);
    return err == FS_OK ? fs_open(&n->f, c->who, c->paths->path, access | FS_O_CREATE | FS_O_TRUNC) : err;
}

static void tell(const openfiles_t *c, const char *path) {
    if (c->changes)
        c->changes(c->changes_of, path);
}

// --- unfinished files (openfiles_abi.h, SOS_O_UNFINISHED) ------------------------------------------------

static bool same_file(const fs_id_t *a, const fs_id_t *b) { return a->ino == b->ino && a->gen == b->gen; }

// The mark on the file with this identity, which the layer has just given: NULL, if it has none.
static openfiles_mark_t *mark_of(openfiles_t *c, const fs_id_t *id) {
    for (openfiles_mark_t *m = c->marks; m < c->marks + OPENFILES_MARKS; m++)
        if (m->on && m->card == fs_card_id() && same_file(&m->id, id))
            return m;
    return NULL;
}

// Is the marked file still where it was made? FS_NOENT: no, whatever is there now. Asked in the pass that acts on it.
static fs_err_t mark_there(const openfiles_t *c, const openfiles_mark_t *m) {
    fs_stat_t st;
    if (m->card != fs_card_id())
        return FS_NOENT;
    fs_err_t err = fs_stat(c->who, c->mark_paths[m - c->marks], &st);
    return err == FS_OK && (st.kind != FS_KIND_FILE || !same_file(&st.id, &m->id)) ? FS_NOENT : err;
}

// A free one, or one whose file has gone by another way (a rename over it, another's rm).
static openfiles_mark_t *mark_free(openfiles_t *c) {
    for (openfiles_mark_t *m = c->marks; m < c->marks + OPENFILES_MARKS; m++)
        if (!m->on)
            return m;
    for (openfiles_mark_t *m = c->marks; m < c->marks + OPENFILES_MARKS; m++) {
        fs_err_t err = mark_there(c, m);
        if (err == FS_NOENT || err == FS_NOPATH) {
            m->on = false;
            return m;
        }
    }
    return NULL;
}

// The new file at c->paths->path, open in *n, is unfinished. An error leaves none.
static fs_err_t mark_set(openfiles_t *c, openfiles_mark_t *m, openfile_t *n) {
    fs_err_t err = fs_file_id(&n->f, &m->id);
    if (err != FS_OK) {
        (void)fs_close(&n->f);
        (void)fs_remove(c->who, c->paths->path);
        return err;
    }
    m->card = fs_card_id();
    strcpy(c->mark_paths[m - c->marks], c->paths->path);
    m->on = true;
    return FS_OK;
}

static int32_t do_keep(openfiles_t *c, ending_t end, uint32_t how) {
    fs_stat_t st;
    if (how > 1)
        return -SOS_EINVAL;
    fs_err_t err = stat_as(c, end, &st);
    if (err != FS_OK)
        return answer(c, err);
    openfiles_mark_t *m = mark_of(c, &st.id);
    if (!m)
        return -SOS_ESTALE;
    if (how) {
        tell(c, c->paths->path);
        err = fs_remove(c->who, c->paths->path);
    }
    if (err == FS_OK)                   // else the end tries again
        m->on = false;
    return answer(c, err);
}

static int32_t do_open(openfiles_t *c, ending_t end, uint32_t flags, uint32_t mode) {
    static const uint8_t access_of[] = { FS_O_READ, FS_O_WRITE, FS_O_READ | FS_O_WRITE };
    uint32_t way = flags & 3;
    if (flags & ~(3u | SOS_O_CREAT | SOS_O_EXCL | SOS_O_TRUNC | SOS_O_APPEND | SOS_O_UNFINISHED) || way == 3 ||
        ((flags & SOS_O_UNFINISHED) && (!(flags & SOS_O_EXCL) || !c->mark_paths)) ||
        ((flags & SOS_O_EXCL) && !(flags & SOS_O_CREAT)) ||
        ((flags & (SOS_O_TRUNC | SOS_O_APPEND)) && way == SOS_O_RDONLY))
        return -SOS_EINVAL;
    if (end != END_NAME) {              // a directory's, which isn't opened as a file, nor made here
        fs_stat_t st;
        fs_err_t there = stat_as(c, end, &st);
        return there == FS_OK || (there == FS_NOENT && (flags & SOS_O_CREAT)) ? -SOS_EISDIR
                                                                             : answer(c, there);
    }
    int i = 0;
    while (i < OPENFILES_FILES && c->files[i].open)
        i++;
    if (i == OPENFILES_FILES)
        return -SOS_EMFILE;
    openfiles_mark_t *mark = flags & SOS_O_UNFINISHED ? mark_free(c) : NULL;
    if ((flags & SOS_O_UNFINISHED) && !mark)
        return -SOS_ENFILE;             // not EMFILE, for which the C library closes other files and asks again
    openfile_t *n = &c->files[i];
    memset(n, 0, sizeof *n);
    fs_err_t err = FS_EXIST;
    if (way != SOS_O_RDONLY || (flags & SOS_O_CREAT))
        tell(c, c->paths->path);
    if (flags & SOS_O_CREAT)
        err = file_make(c, n, access_of[way], mode);
    if (err == FS_ISDIR && (flags & SOS_O_EXCL))
        err = FS_EXIST;
    if (err == FS_EXIST && !(flags & SOS_O_EXCL))
        err = file_there(c, n, access_of[way], flags & SOS_O_TRUNC);
    if (err == FS_OK && mark)
        err = mark_set(c, mark, n);
    if (err != FS_OK)
        return answer(c, err);
    n->open = true;
    n->hold = files_hold();
    n->append = flags & SOS_O_APPEND;
    return SOS_FD_FIRST + i;
}

// The size as it is now. Not fs_size(): it says 0 for a handle that has ended, without an error.
static fs_err_t size_of(const openfile_t *n, int64_t *size) {
    fs_stat_t st;
    fs_err_t err = fs_fstat(&n->f, &st);
    *size = (int64_t)st.size;
    return err;
}

static int32_t do_read(openfiles_t *c, openfile_t *n, uint32_t want, uint8_t *data, openfiles_ans_t *ans) {
    int64_t size;
    fs_err_t err = size_of(n, &size);
    if (err == FS_OK && n->pos < size)
        err = fs_seek(&n->f, (uint64_t)n->pos);
    size_t got = 0;
    // At or past the end too: a reader that lost its file is told so there as well.
    if (err == FS_OK)
        err = fs_read(&n->f, data, n->pos < size ? want : 0, &got);
    n->pos += (int64_t)got;
    ans->len = (uint32_t)got;
    ans->end = err == FS_OK && n->pos >= size;
    return got || err == FS_OK ? (int32_t)got : answer(c, err);
}

// False: part of a gap is filled, and there is more. *value comes as -SOS_EBADF.
static bool do_write(openfiles_t *c, openfile_t *n, const uint8_t *data, uint32_t len, int32_t *value) {
    if (!(n->f.flags & FS_O_WRITE))
        return true;                    // *value is -SOS_EBADF
    int64_t size;
    size_t put = 0;
    fs_err_t err = size_of(n, &size);
    if (!len) {
        *value = answer(c, err);
        return true;
    }
    if (err == FS_OK && n->append)
        n->pos = size;
    if (err == FS_OK && (n->pos - size > (int64_t)OPENFILES_GAP_MAX || n->pos > INT64_MAX - len)) {
        *value = -SOS_EFBIG;
        return true;
    }
    if (err == FS_OK && n->pos > size) {
        int64_t to = n->pos - size > (int64_t)SOS_IO_MAX ? size + (int64_t)SOS_IO_MAX : n->pos;
        err = fs_seek(&n->f, (uint64_t)to);         // the layer writes the zeros
        if (err == FS_OK && (int64_t)fs_size(&n->f) != to)
            err = FS_IO;                            // no progress: never tried for ever
        if (err == FS_OK)
            return false;
    }
    if (err == FS_OK)
        err = fs_seek(&n->f, (uint64_t)n->pos);
    if (err == FS_OK)
        err = fs_write(&n->f, data, len, &put);
    n->pos += (int64_t)put;
    *value = put ? (int32_t)put : answer(c, err == FS_OK ? FS_NOSPC : err);
    return true;
}

static int32_t do_lseek(openfiles_t *c, openfile_t *n, const uint32_t *arg, uint8_t *data, uint32_t *len) {
    int64_t base = 0, by = (int64_t)((uint64_t)arg[3] << 32 | arg[2]), to;
    fs_err_t err = FS_OK;
    switch (arg[1]) {
    case SOS_SEEK_SET: break;
    case SOS_SEEK_CUR: base = n->pos; break;
    case SOS_SEEK_END: err = size_of(n, &base); break;
    default:           return -SOS_EINVAL;
    }
    if (err != FS_OK)
        return answer(c, err);
    if (__builtin_add_overflow(base, by, &to) || to < 0)
        return -SOS_EINVAL;
    n->pos = to;
    memcpy(data, &to, sizeof to);
    *len = sizeof to;
    return 0;
}

static int32_t give_stat(openfiles_t *c, fs_err_t err, const fs_stat_t *st, uint32_t room, uint8_t *data,
                         uint32_t *len) {
    if (err != FS_OK)
        return answer(c, err);
    uint32_t kind = st->kind == FS_KIND_DIR  ? SOS_S_IFDIR
                  : st->kind == FS_KIND_FILE ? SOS_S_IFREG
                  : st->kind == FS_KIND_LINK ? SOS_S_IFLNK : 0;
    sos_stat_t out;
    memset(&out, 0, sizeof out);
    uint32_t give = room < sizeof out ? room : (uint32_t)sizeof out;
    out.bytes = give;
    out.mode = kind | st->mode;
    out.size = st->size;
    out.mtime = st->mtime.sec;
    out.mtime_nsec = st->mtime.nsec;
    out.ino = st->id.ino;
    out.gen = st->id.gen;
    out.uid = st->uid;
    out.gid = st->gid;
    out.card = fs_card_id();
    // A program made for another firmware has room for less than this one knows, or for more.
    if (room < SOS_STAT_V1)
        return -SOS_EINVAL;
    memcpy(data, &out, give);
    *len = give;
    return (int32_t)give;
}

static int32_t do_access(openfiles_t *c, ending_t end, uint32_t want) {
    if (want & ~(SOS_R_OK | SOS_W_OK | SOS_X_OK))
        return -SOS_EINVAL;
    fs_stat_t st;
    fs_err_t err = stat_as(c, end, &st);
    if (err == FS_OK && want &&
        !fs_access_ok(c->who, st.uid, st.gid, st.mode, st.kind == FS_KIND_DIR, want))
        err = FS_ACCES;
    return answer(c, err);
}

// A directory that somebody works in doesn't go or move, as for rm and mv (files/rm.h). No check of rights.
static bool works_in(const openfiles_t *c) { return c->busy && c->busy(c->changes_of, c->paths->path); }

// The layer removes a file or an empty directory; C has a call for each.
static int32_t do_remove(openfiles_t *c, ending_t end, bool dir) {
    fs_stat_t st;
    fs_err_t err = stat_as(c, end, &st);
    if (err == FS_OK && (st.kind == FS_KIND_DIR) != dir)
        err = dir ? FS_NOTDIR : FS_ISDIR;
    if (err == FS_OK && end == END_DOT)     // "d/." isn't a name d could be removed by
        err = FS_INVAL;
    if (err == FS_OK && dir && works_in(c))
        err = FS_BUSY;
    if (err == FS_OK)
        err = fs_remove(c->who, c->paths->path);
    return answer(c, err);
}

// SOS_CALL_UNLINK_IF: the look and the removal are one pass.
static int32_t do_unlink_if(openfiles_t *c, uint32_t first, uint32_t len, const uint8_t *data) {
    sos_file_same_t is;
    ending_t end;
    fs_stat_t st;
    const uint32_t n = first > len ? 0 : len - first;
    if (n != sizeof(sos_file_is_t) && n != sizeof is)
        return -SOS_EINVAL;
    memcpy(&is, data + first, n);
    if (!is.card)
        return -SOS_EINVAL;
    int32_t e = path_in(c, data, first, c->paths->path, &end);
    if (e)
        return -e;
    fs_err_t err = stat_as(c, end, &st);
    if (err != FS_OK)
        return answer(c, err);
    if (is.card != fs_card_id() || is.ino != st.id.ino || is.gen != st.id.gen)
        return -SOS_ESTALE;
    if (n == sizeof is && (is.size != st.size || is.mtime != st.mtime.sec || is.mtime_nsec != st.mtime.nsec))
        return -SOS_ESTALE;
    tell(c, c->paths->path);
    return do_remove(c, end, false);
}

static int32_t do_chmod(openfiles_t *c, ending_t end, uint32_t mode) {
    fs_stat_t st;
    fs_err_t err = stat_as(c, end, &st);
    return answer(c, err == FS_OK ? fs_set_mode(c->who, c->paths->path, mode) : err);
}

// SOS_EINVAL, or 0 with *t. The layer looks at the rest of it.
static int32_t date_in(uint32_t sec, uint32_t nsec, fs_time_t *t) {
    *t = nsec == SOS_UTIME_NOW ? fs_now() : (fs_time_t){ .sec = sec, .nsec = nsec };
    return t->nsec > 999999999 ? SOS_EINVAL : 0;
}

static fs_err_t set_date(openfiles_t *c, const fs_stat_t *st, fs_time_t t) {
    fs_err_t err = fs_set_times(c->who, c->paths->path, t);
    // One the program has open to write would get the clock's time as it closes.
    for (int i = 0; i < OPENFILES_FILES && err == FS_OK; i++) {
        openfile_t *n = &c->files[i];
        fs_id_t id;
        if (n->open && (n->f.flags & FS_O_WRITE) && fs_file_id(&n->f, &id) == FS_OK && id.ino == st->id.ino && id.gen == st->id.gen)
            err = fs_set_open(&n->f, c->who, &t, NULL);
    }
    return err;
}

static int32_t do_utimens(openfiles_t *c, ending_t end, uint32_t sec, uint32_t nsec) {
    fs_time_t t;
    fs_stat_t st;
    if (date_in(sec, nsec, &t))
        return -SOS_EINVAL;
    fs_err_t err = stat_as(c, end, &st);
    return answer(c, err == FS_OK ? set_date(c, &st, t) : err);
}

// SOS_CALL_SETATTR_IF: the look and the changes are one pass.
static int32_t do_setattr_if(openfiles_t *c, uint32_t first, uint32_t len, const uint8_t *data) {
    sos_attr_if_t a;
    ending_t end;
    fs_time_t t;
    fs_stat_t st;
    if (first > len || len - first != sizeof a)
        return -SOS_EINVAL;
    memcpy(&a, data + first, sizeof a);
    bool dated = a.nsec != SOS_UTIME_OMIT, narrow = a.flags & SOS_ATTR_NARROW;
    if (!a.card || (a.mode != SOS_MODE_KEEP && a.mode > 07777) || (a.flags & ~SOS_ATTR_NARROW) || (narrow && a.mode == SOS_MODE_KEEP) || (dated && date_in(a.sec, a.nsec, &t)))
        return -SOS_EINVAL;
    int32_t e = path_in(c, data, first, c->paths->path, &end);
    if (e)
        return -e;
    fs_err_t err = stat_as(c, end, &st);
    if (err != FS_OK)
        return answer(c, err);
    if (a.card != fs_card_id() || a.ino != st.id.ino || a.gen != st.id.gen)
        return -SOS_ESTALE;
    if (narrow && st.uid != (fs_cred_is_root(c->who) ? 0 : c->who->uid))
        return answer(c, FS_ACCES);
    if (narrow)
        a.mode &= st.mode;
    tell(c, c->paths->path);
    if (dated)
        err = set_date(c, &st, t);
    if (err == FS_OK && a.mode != SOS_MODE_KEEP && !(narrow && a.mode == st.mode))
        err = fs_set_mode(c->who, c->paths->path, a.mode);
    return answer(c, err);
}

static int32_t do_fsetattr(openfiles_t *c, openfile_t *n, const uint32_t *arg) {
    fs_time_t t;
    unsigned mode = arg[1];
    bool dated = arg[3] != SOS_UTIME_OMIT;
    if (dated && date_in(arg[2], arg[3], &t))
        return -SOS_EINVAL;
    return answer(c, fs_set_open(&n->f, c->who, dated ? &t : NULL, mode != SOS_MODE_KEEP ? &mode : NULL));
}

static int32_t do_mkdir(openfiles_t *c, ending_t end, uint32_t asked) {
    unsigned mode = asked & 01777 & ~FS_UMASK;
    fs_stat_t st;
    if (end == END_DOT) {               // never a new name: it is there, or its directory isn't
        fs_err_t there = stat_as(c, end, &st);
        return there == FS_OK ? -SOS_EEXIST : answer(c, there);
    }
    fs_err_t err = fs_mkdir_flags(c->who, c->paths->path, FS_O_PRIVATE);      // as file_make()
    if (err == FS_OK && mode != FS_MODE_DIR_PRIVATE) {
        err = fs_set_mode(c->who, c->paths->path, mode);
        if (err != FS_OK)
            (void)fs_remove(c->who, c->paths->path);
    }
    return answer(c, err);
}

// SOS_CALL_MKDIR_STAT: which directory it made, asked before anything can come between.
static int32_t do_mkdir_stat(openfiles_t *c, ending_t end, uint32_t asked, uint32_t room, uint8_t *data, uint32_t *len) {
    if (room < SOS_STAT_V1)
        return -SOS_EINVAL;
    int32_t e = do_mkdir(c, end, asked);
    if (e)
        return e;
    fs_stat_t st;
    fs_err_t err = fs_stat(c->who, c->paths->path, &st);
    if (err != FS_OK)
        (void)fs_remove(c->who, c->paths->path);
    return give_stat(c, err, &st, room, data, len);
}

static int32_t do_opendir(openfiles_t *c) {
    int i = 0;
    while (i < OPENFILES_DIRS && c->dirs[i].open)
        i++;
    if (i == OPENFILES_DIRS)
        return -SOS_EMFILE;
    memset(&c->dirs[i], 0, sizeof c->dirs[i]);
    fs_err_t err = fs_opendir(&c->dirs[i].d, c->who, c->paths->path);
    if (err != FS_OK)
        return answer(c, err);
    c->dirs[i].open = true;
    c->dirs[i].hold = files_hold();
    return i;
}

static int32_t do_readdir(openfiles_t *c, opendir_t *d, uint32_t room, uint8_t *data, uint32_t *len) {
    if (room < SOS_DIRENT_MAX)
        return -SOS_EINVAL;
    room = room < SOS_IO_MAX ? room : SOS_IO_MAX;
    uint32_t at = 0;
    for (int k = 0; k < DIRENTS_MAX && room - at >= SOS_DIRENT_MAX; k++) {
        fs_stat_t st;
        fs_err_t err = fs_readdir_name(&d->d, &st);
        if (err != FS_OK && !at)
            return answer(c, err);
        if (err != FS_OK || !st.name[0])
            break;                      // an error comes again at the next call
        uint32_t name = (uint32_t)strlen(st.name) + 1;
        uint32_t bytes = (uint32_t)(sizeof(sos_dirent_t) + name + 3) & ~3u;
        sos_dirent_t head = {
            .bytes = (uint16_t)bytes,
            .name_at = sizeof head,
            .kind = st.kind == FS_KIND_DIR  ? SOS_DT_DIR
                  : st.kind == FS_KIND_FILE ? SOS_DT_REG
                  : st.kind == FS_KIND_LINK ? SOS_DT_LNK : SOS_DT_OTHER,
        };
        memset(data + at, 0, bytes);
        memcpy(data + at, &head, sizeof head);
        memcpy(data + at + sizeof head, st.name, name);
        at += bytes;
    }
    *len = at;
    return (int32_t)at;
}

// The path of SOS_RENAME_PERM's file in c->paths->asked, which is free once both paths are resolved: 0, or an error's number.
static int32_t beside(const openfiles_t *c, const uint8_t *name, uint32_t n) {
    char *out = c->paths->asked;
    const char *slash = strrchr(c->paths->path2, '/');
    size_t dir = slash ? (size_t)(slash - c->paths->path2) + 1 : 0;
    if (dir + n >= OPENFILES_PATH)
        return SOS_ENAMETOOLONG;
    memcpy(out, c->paths->path2, dir);
    memcpy(out + dir, name, n);                 // first, as in path_in()
    out[dir + n] = 0;
    return !dir || memchr(out + dir, 0, n) || memchr(out + dir, '/', n) || ending_of(out + dir, n) != END_NAME ? SOS_EINVAL : 0;
}

// c->paths->path, which is `of`, takes the mode, and for root the owner and group, of the file at c->paths->asked. Private first,
// whatever the program made it with: fs_take_mode() counts on that, and leaves a private mode as it is.
static fs_err_t take_perm(const openfiles_t *c, const fs_stat_t *of) {
    fs_stat_t st;
    fs_err_t err = fs_stat(c->who, c->paths->asked, &st);
    if (err == FS_OK && st.kind != FS_KIND_FILE)
        err = st.kind == FS_KIND_DIR ? FS_ISDIR : FS_INVAL;
    if (err == FS_OK && of->kind == FS_KIND_FILE && (of->mode & 07777u) != FS_MODE_FILE_PRIVATE)
        err = fs_set_mode(c->who, c->paths->path, FS_MODE_FILE_PRIVATE);
    // It is there: the mode for a file that replaces none isn't used, and is the narrowest in any case.
    return err == FS_OK ? fs_take_mode(c->who, c->paths->path, c->paths->asked, FS_MODE_FILE_PRIVATE) : err;
}

// SOS_CALL_TAKE_PERM. By the open file and not by a name, where somebody else may have put a file of their own.
static int32_t do_take_perm(openfiles_t *c, ending_t end, uint32_t number, uint32_t flags) {
    if (flags & ~SOS_PERM_SAME)
        return -SOS_EINVAL;
    fs_stat_t st, from;
    const openfile_t *n = file_of(c, number);
    if (!n)
        return -SOS_EBADF;
    fs_err_t err = stat_as(c, end, &st);
    if (err != FS_OK)
        return answer(c, err);
    if (!mark_of(c, &st.id))
        return -SOS_ESTALE;
    for (const openfile_t *o = c->files; o < c->files + OPENFILES_FILES; o++) {
        fs_id_t id;
        if (o->open && fs_file_id(&o->f, &id) == FS_OK && same_file(&id, &st.id))
            return -SOS_EBUSY;
    }
    tell(c, c->paths->path);
    err = fs_fstat(&n->f, &from);
    if (err == FS_OK && (st.mode & 07777u) != FS_MODE_FILE_PRIVATE)
        err = fs_set_mode(c->who, c->paths->path, FS_MODE_FILE_PRIVATE);
    if (err == FS_OK)
        err = fs_take_perm(c->who, c->paths->path, from.mode, from.uid, from.gid, flags & SOS_PERM_SAME);
    return answer(c, err);
}

static int32_t do_rename(openfiles_t *c, uint32_t first, uint32_t flags, uint32_t len, const uint8_t *data) {
    const uint32_t perm = flags >> 24;          // SOS_RENAME_PERM()
    if (first > len || perm > len - first || (flags & 0xffffffu & ~(SOS_RENAME_NEW | SOS_RENAME_MINE)))
        return -SOS_EINVAL;
    len -= perm;
    ending_t from, to;
    int32_t e = path_in(c, data, first, c->paths->path, &from);
    if (!e)
        e = path_in(c, data + first, len - first, c->paths->path2, &to);
    if (!e && perm)
        e = beside(c, data + len, perm);
    if (e)
        return -e;
    if (from == END_DOT || to == END_DOT)
        return -SOS_EINVAL;
    tell(c, c->paths->path);
    tell(c, c->paths->path2);
    fs_stat_t st;
    fs_err_t err = stat_as(c, from == END_NAME ? to : from, &st);       // either slash: a directory moves
    openfiles_mark_t *m = err == FS_OK ? mark_of(c, &st.id) : NULL;
    if (err == FS_OK && (flags & SOS_RENAME_MINE) && !m)
        return -SOS_ESTALE;
    if (err == FS_OK && st.kind == FS_KIND_DIR && works_in(c))
        err = FS_BUSY;
    if (err == FS_OK && perm)
        err = take_perm(c, &st);
    if (err == FS_OK)
        err = fs_rename(c->who, c->paths->path, c->paths->path2, flags & SOS_RENAME_NEW ? 0 : FS_RENAME_REPLACE);
    if (err == FS_OK && m)
        m->on = false;                  // done
    return answer(c, err);
}

// The calls that name one path.
static int32_t by_path(openfiles_t *c, const openfiles_req_t *req, uint8_t *data, uint32_t *len) {
    const uint32_t *arg = req->arg;
    ending_t end;
    int32_t e = path_in(c, data, req->len, c->paths->path, &end);
    if (e)
        return -e;
    if (req->number == SOS_CALL_UNLINK || req->number == SOS_CALL_RMDIR || req->number == SOS_CALL_MKDIR ||
        req->number == SOS_CALL_MKDIR_STAT || req->number == SOS_CALL_CHMOD || req->number == SOS_CALL_UTIMENS)
        tell(c, c->paths->path);
    switch (req->number) {
    case SOS_CALL_OPEN:    return do_open(c, end, arg[0], arg[1]);
    case SOS_CALL_ACCESS:  return do_access(c, end, arg[0]);
    case SOS_CALL_UNLINK:  return do_remove(c, end, false);
    case SOS_CALL_RMDIR:   return do_remove(c, end, true);
    case SOS_CALL_MKDIR:   return do_mkdir(c, end, arg[0]);
    case SOS_CALL_MKDIR_STAT: return do_mkdir_stat(c, end, arg[0], arg[1], data, len);
    case SOS_CALL_KEEP:    return do_keep(c, end, arg[0]);
    case SOS_CALL_TAKE_PERM: return do_take_perm(c, end, arg[0], arg[1]);
    case SOS_CALL_CHMOD:   return do_chmod(c, end, arg[0]);
    case SOS_CALL_UTIMENS: return do_utimens(c, end, arg[0], arg[1]);
    case SOS_CALL_OPENDIR: return do_opendir(c);
    default: {                          // SOS_CALL_STAT
        fs_stat_t st;
        fs_err_t err = stat_as(c, end, &st);
        return give_stat(c, err, &st, arg[0], data, len);
    }
    }
}

// The calls on a file's number, but write.
static int32_t by_file(openfiles_t *c, const openfiles_req_t *req, uint8_t *data, openfiles_ans_t *ans) {
    const uint32_t *arg = req->arg;
    openfile_t *n = file_of(c, arg[0]);
    if (!n)
        return -SOS_EBADF;
    switch (req->number) {
    case SOS_CALL_CLOSE:
        return answer(c, file_close(n));
    case SOS_CALL_FSYNC:
        return answer(c, fs_sync(&n->f));
    case SOS_CALL_FSETATTR:
        return do_fsetattr(c, n, arg);
    case SOS_CALL_READ:
        return !(n->f.flags & FS_O_READ) ? -SOS_EBADF
             : do_read(c, n, arg[1] < SOS_IO_MAX ? arg[1] : SOS_IO_MAX, data, ans);
    case SOS_CALL_LSEEK:
        return do_lseek(c, n, arg, data, &ans->len);
    default: {                          // SOS_CALL_FSTAT
        fs_stat_t st;
        fs_err_t err = fs_fstat(&n->f, &st);
        return give_stat(c, err, &st, arg[1], data, &ans->len);
    }
    }
}

static int32_t by_dir(openfiles_t *c, const openfiles_req_t *req, uint8_t *data, uint32_t *len) {
    opendir_t *d = dir_of(c, req->arg[0]);
    if (!d)
        return -SOS_EBADF;
    if (req->number == SOS_CALL_CLOSEDIR)
        return answer(c, dir_close(d));
    return do_readdir(c, d, req->arg[1], data, len);
}

static bool serve(openfiles_t *c, const openfiles_req_t *req, uint8_t *data, openfiles_ans_t *ans) {
    if (req->len > SOS_IO_MAX) {
        ans->value = -SOS_EINVAL;
        return true;
    }
    switch (req->number) {
    case SOS_CALL_OPEN:
    case SOS_CALL_STAT:
    case SOS_CALL_ACCESS:
    case SOS_CALL_UNLINK:
    case SOS_CALL_RMDIR:
    case SOS_CALL_MKDIR:
    case SOS_CALL_MKDIR_STAT:
    case SOS_CALL_KEEP:
    case SOS_CALL_TAKE_PERM:
    case SOS_CALL_CHMOD:
    case SOS_CALL_UTIMENS:
    case SOS_CALL_OPENDIR:
        ans->value = by_path(c, req, data, &ans->len);
        return true;
    case SOS_CALL_RENAME:
        ans->value = do_rename(c, req->arg[0], 0, req->len, data);
        return true;
    case SOS_CALL_RENAME_AS:
        ans->value = do_rename(c, req->arg[0], req->arg[1], req->len, data);
        return true;
    case SOS_CALL_SETATTR_IF:
        ans->value = do_setattr_if(c, req->arg[0], req->len, data);
        return true;
    case SOS_CALL_UNLINK_IF:
        ans->value = do_unlink_if(c, req->arg[0], req->len, data);
        return true;
    case SOS_CALL_WRITE: {
        openfile_t *n = file_of(c, req->arg[0]);
        ans->value = -SOS_EBADF;
        return !n || do_write(c, n, data, req->len, &ans->value);
    }
    case SOS_CALL_CLOSE:
    case SOS_CALL_FSYNC:
    case SOS_CALL_FSETATTR:
    case SOS_CALL_READ:
    case SOS_CALL_LSEEK:
    case SOS_CALL_FSTAT:
        ans->value = by_file(c, req, data, ans);
        return true;
    case SOS_CALL_READDIR:
    case SOS_CALL_CLOSEDIR:
        ans->value = by_dir(c, req, data, &ans->len);
        return true;
    default:
        ans->value = -SOS_ENOSYS;
        return true;
    }
}

bool openfiles_serve(openfiles_t *c, const openfiles_req_t *req, uint8_t *data, openfiles_ans_t *ans) {
    *ans = (openfiles_ans_t){ 0 };
    c->err = FS_OK;
    bool done = serve(c, req, data, ans);
    ans->err = ans->value < 0 ? c->err : FS_OK;
    return done;
}

bool openfiles_close_one(openfiles_t *c, fs_err_t *err) {
    c->left = NULL;
    for (int i = 0; i < OPENFILES_FILES; i++) {
        if (c->files[i].open) {
            *err = file_close(&c->files[i]);
            return true;
        }
    }
    for (int i = 0; i < OPENFILES_DIRS; i++) {
        if (c->dirs[i].open) {
            *err = dir_close(&c->dirs[i]);
            return true;
        }
    }
    *err = FS_OK;
    for (openfiles_mark_t *m = c->marks; m < c->marks + OPENFILES_MARKS; m++) {
        if (!m->on)
            continue;
        const char *path = c->mark_paths[m - c->marks];
        m->on = false;                  // one try
        fs_err_t there = mark_there(c, m);
        if (there == FS_NOENT || there == FS_NOPATH)
            return true;                // moved, replaced or gone, or it was another card's: not ours to remove
        if (there == FS_OK) {
            tell(c, path);
            there = fs_remove(c->who, path);
        }
        *err = there;
        c->left = there == FS_OK ? NULL : path;
        return true;
    }
    return false;
}
