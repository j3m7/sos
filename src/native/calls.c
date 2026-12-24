// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See calls.h.

#include "native/calls.h"

#include <string.h>

#include "files/path.h"
#include "fs/fs_backend.h"

#define DIRENTS_MAX 32                  // the entries of one readdir

int32_t native_errno(fs_err_t err) {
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

bool native_calls_begin(native_calls_t *c, const fs_cred_t *who, const char *cwd) {
    memset(c, 0, sizeof *c);
    c->who = *who;
    return path_resolve("/", cwd, c->cwd, sizeof c->cwd);
}

static native_file_t *file_of(native_calls_t *c, uint32_t n) {
    uint32_t i = n - SOS_FD_FIRST;      // a number below it becomes a huge one
    return i < NATIVE_FILES && c->files[i].open ? &c->files[i] : NULL;
}

static native_dir_t *dir_of(native_calls_t *c, uint32_t n) {
    return n < NATIVE_DIRS && c->dirs[n].open ? &c->dirs[n] : NULL;
}

// The path in data[0..len) made absolute in `out`: 0, or an error's number.
static int32_t path_in(const native_calls_t *c, const uint8_t *data, uint32_t len, char *out) {
    char path[SOS_PATH_MAX + 1];
    if (len > SOS_PATH_MAX)
        return SOS_ENAMETOOLONG;
    if (!len)
        return SOS_ENOENT;
    if (memchr(data, 0, len))
        return SOS_EINVAL;
    memcpy(path, data, len);
    path[len] = 0;
    return path_resolve(c->cwd, path, out, NATIVE_PATH) ? 0 : SOS_ENAMETOOLONG;
}

// The mode a create asked for, under the mask, and the flag that makes it private from the start.
static unsigned made_mode(uint32_t mode, unsigned most) {
    return mode & most & ~FS_UMASK;
}

static unsigned private_flag(unsigned mode) {
    return mode & 077 ? 0 : FS_O_PRIVATE;
}

// A new file at c->path, open in *n, with its mode. FS_EXIST when there is one.
static fs_err_t file_make(native_calls_t *c, native_file_t *n, unsigned access, uint32_t asked) {
    unsigned mode = made_mode(asked, 0777), private = private_flag(mode);
    fs_err_t err = fs_open(&n->f, &c->who, c->path, access | FS_O_CREATE | FS_O_EXCL | private);
    if (err != FS_OK || mode == (private ? FS_MODE_FILE_PRIVATE : FS_MODE_FILE))
        return err;
    err = fs_set_mode(&c->who, c->path, mode);
    if (err != FS_OK) {                 // no file with a mode nobody asked for
        (void)fs_close(&n->f);
        (void)fs_remove(&c->who, c->path);
    }
    return err;
}

// c->path as it is, emptied with `trunc`. The layer empties only where it may create, so a file
// that must be there is looked for first; nothing comes between, all of it is one pass.
static fs_err_t file_there(native_calls_t *c, native_file_t *n, unsigned access, bool trunc) {
    if (!trunc)
        return fs_open(&n->f, &c->who, c->path, access);
    fs_stat_t st;
    fs_err_t err = fs_stat(&c->who, c->path, &st);
    return err == FS_OK ? fs_open(&n->f, &c->who, c->path, access | FS_O_CREATE | FS_O_TRUNC) : err;
}

static int32_t do_open(native_calls_t *c, uint32_t flags, uint32_t mode) {
    static const uint8_t access_of[] = { FS_O_READ, FS_O_WRITE, FS_O_READ | FS_O_WRITE };
    uint32_t way = flags & 3;
    if (flags & ~(3u | SOS_O_CREAT | SOS_O_EXCL | SOS_O_TRUNC | SOS_O_APPEND) || way == 3 ||
        ((flags & SOS_O_EXCL) && !(flags & SOS_O_CREAT)) ||
        ((flags & (SOS_O_TRUNC | SOS_O_APPEND)) && way == SOS_O_RDONLY))
        return -SOS_EINVAL;
    int i = 0;
    while (i < NATIVE_FILES && c->files[i].open)
        i++;
    if (i == NATIVE_FILES)
        return -SOS_EMFILE;
    native_file_t *n = &c->files[i];
    memset(n, 0, sizeof *n);
    fs_err_t err = FS_EXIST;
    if (flags & SOS_O_CREAT)
        err = file_make(c, n, access_of[way], mode);
    if (err == FS_EXIST && !(flags & SOS_O_EXCL))
        err = file_there(c, n, access_of[way], flags & SOS_O_TRUNC);
    if (err != FS_OK)
        return -native_errno(err);
    n->open = true;
    n->append = flags & SOS_O_APPEND;
    return SOS_FD_FIRST + i;
}

// The size as it is now. fs_size() says 0 for a handle that has ended, so whether it has is asked
// first, the cheap way; a reader that lost its file is told so, not that the card is gone.
static fs_err_t size_of(const native_file_t *n, int64_t *size) {
    fs_id_t id;
    fs_stat_t st;
    fs_err_t err = fs_file_id(&n->f, &id);
    if (err == FS_STALE)
        err = fs_fstat(&n->f, &st);
    *size = (int64_t)fs_size(&n->f);
    return err;
}

static int32_t do_read(native_file_t *n, uint32_t want, uint8_t *data, uint32_t *len) {
    int64_t size;
    fs_err_t err = size_of(n, &size);
    if (err == FS_OK && n->pos < size)
        err = fs_seek(&n->f, (uint64_t)n->pos);
    size_t got = 0;
    // At or past the end too: a reader that lost its file is told so there as well.
    if (err == FS_OK)
        err = fs_read(&n->f, data, n->pos < size ? want : 0, &got);
    n->pos += (int64_t)got;
    *len = (uint32_t)got;
    return got || err == FS_OK ? (int32_t)got : -native_errno(err);
}

// False: part of a gap is filled, and there is more. *value comes as -SOS_EBADF.
static bool do_write(native_file_t *n, const uint8_t *data, uint32_t len, int32_t *value) {
    if (!(n->f.flags & FS_O_WRITE))
        return true;                    // *value is -SOS_EBADF
    int64_t size;
    size_t put = 0;
    fs_err_t err = size_of(n, &size);
    if (!len) {
        *value = -native_errno(err);
        return true;
    }
    if (err == FS_OK && n->append)
        n->pos = size;
    if (err == FS_OK && (n->pos - size > (int64_t)NATIVE_GAP_MAX || n->pos > INT64_MAX - len)) {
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
    *value = put ? (int32_t)put : -native_errno(err == FS_OK ? FS_NOSPC : err);
    return true;
}

static int32_t do_lseek(native_file_t *n, const uint32_t *arg, uint8_t *data, uint32_t *len) {
    int64_t base = 0, by = (int64_t)((uint64_t)arg[3] << 32 | arg[2]), to;
    fs_err_t err = FS_OK;
    switch (arg[1]) {
    case SOS_SEEK_SET: break;
    case SOS_SEEK_CUR: base = n->pos; break;
    case SOS_SEEK_END: err = size_of(n, &base); break;
    default:           return -SOS_EINVAL;
    }
    if (err != FS_OK)
        return -native_errno(err);
    if (__builtin_add_overflow(base, by, &to) || to < 0)
        return -SOS_EINVAL;
    n->pos = to;
    memcpy(data, &to, sizeof to);
    *len = sizeof to;
    return 0;
}

static int32_t give_stat(fs_err_t err, const fs_stat_t *st, uint32_t room, uint8_t *data,
                         uint32_t *len) {
    if (err != FS_OK)
        return -native_errno(err);
    uint32_t kind = st->kind == FS_KIND_DIR  ? SOS_S_IFDIR
                  : st->kind == FS_KIND_FILE ? SOS_S_IFREG
                  : st->kind == FS_KIND_LINK ? SOS_S_IFLNK : 0;
    sos_stat_t out;
    memset(&out, 0, sizeof out);
    out.bytes = sizeof out;
    out.mode = kind | st->mode;
    out.size = st->size;
    out.mtime = st->mtime;
    out.ino = st->id.ino;
    out.gen = st->id.gen;
    out.uid = st->uid;
    out.gid = st->gid;
    // A program made for a later firmware gives more room than this one fills.
    if (room < sizeof out)
        return -SOS_EINVAL;
    memcpy(data, &out, sizeof out);
    *len = sizeof out;
    return (int32_t)sizeof out;
}

static int32_t do_access(const native_calls_t *c, uint32_t want) {
    if (want & ~(SOS_R_OK | SOS_W_OK | SOS_X_OK))
        return -SOS_EINVAL;
    fs_stat_t st;
    fs_err_t err = fs_stat(&c->who, c->path, &st);
    if (err == FS_OK && want &&
        !fs_access_ok(&c->who, st.uid, st.gid, st.mode, st.kind == FS_KIND_DIR, want))
        err = FS_ACCES;
    return -native_errno(err);
}

// The layer removes a file or an empty directory; C has a call for each.
static int32_t do_remove(const native_calls_t *c, bool dir) {
    fs_stat_t st;
    fs_err_t err = fs_stat(&c->who, c->path, &st);
    if (err == FS_OK && (st.kind == FS_KIND_DIR) != dir)
        err = dir ? FS_NOTDIR : FS_ISDIR;
    return -native_errno(err == FS_OK ? fs_remove(&c->who, c->path) : err);
}

static int32_t do_mkdir(const native_calls_t *c, uint32_t asked) {
    unsigned mode = made_mode(asked, 01777), private = private_flag(mode);
    fs_err_t err = fs_mkdir_flags(&c->who, c->path, private);
    if (err == FS_OK && mode != (private ? FS_MODE_DIR_PRIVATE : FS_MODE_DIR)) {
        err = fs_set_mode(&c->who, c->path, mode);
        if (err != FS_OK)
            (void)fs_remove(&c->who, c->path);
    }
    return -native_errno(err);
}

static int32_t do_opendir(native_calls_t *c) {
    int i = 0;
    while (i < NATIVE_DIRS && c->dirs[i].open)
        i++;
    if (i == NATIVE_DIRS)
        return -SOS_EMFILE;
    memset(&c->dirs[i], 0, sizeof c->dirs[i]);
    fs_err_t err = fs_opendir(&c->dirs[i].d, &c->who, c->path);
    c->dirs[i].open = err == FS_OK;
    return err == FS_OK ? i : -native_errno(err);
}

static int32_t do_readdir(native_dir_t *d, uint32_t room, uint8_t *data, uint32_t *len) {
    if (room < SOS_DIRENT_MAX)
        return -SOS_EINVAL;
    uint32_t at = 0;
    for (int k = 0; k < DIRENTS_MAX && room - at >= SOS_DIRENT_MAX; k++) {
        fs_stat_t st;
        fs_err_t err = fs_readdir_name(&d->d, &st);
        if (err != FS_OK && !at)
            return -native_errno(err);
        if (err != FS_OK || !st.name[0])
            break;                      // an error comes again at the next call
        uint32_t name = (uint32_t)strlen(st.name) + 1;
        uint32_t bytes = (uint32_t)(sizeof(sos_dirent_t) + name + 3) & ~3u;
        sos_dirent_t head = {
            .bytes = (uint16_t)bytes,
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

static int32_t do_rename(native_calls_t *c, uint32_t first, uint32_t len, const uint8_t *data) {
    if (first > len)
        return -SOS_EINVAL;
    int32_t e = path_in(c, data, first, c->path);
    if (!e)
        e = path_in(c, data + first, len - first, c->path2);
    return e ? -e : -native_errno(fs_rename(&c->who, c->path, c->path2, FS_RENAME_REPLACE));
}

// The calls that name one path.
static int32_t by_path(native_calls_t *c, const native_req_t *req, uint8_t *data, uint32_t *len) {
    const uint32_t *arg = req->arg;
    int32_t e = path_in(c, data, req->len, c->path);
    if (e)
        return -e;
    switch (req->number) {
    case SOS_CALL_OPEN:    return do_open(c, arg[0], arg[1]);
    case SOS_CALL_ACCESS:  return do_access(c, arg[0]);
    case SOS_CALL_UNLINK:  return do_remove(c, false);
    case SOS_CALL_RMDIR:   return do_remove(c, true);
    case SOS_CALL_MKDIR:   return do_mkdir(c, arg[0]);
    case SOS_CALL_CHMOD:   return -native_errno(fs_set_mode(&c->who, c->path, arg[0]));
    case SOS_CALL_OPENDIR: return do_opendir(c);
    default: {                          // SOS_CALL_STAT
        fs_stat_t st;
        fs_err_t err = fs_stat(&c->who, c->path, &st);
        return give_stat(err, &st, arg[0], data, len);
    }
    }
}

// The calls on a file's number, but write.
static int32_t by_file(native_calls_t *c, const native_req_t *req, uint8_t *data, uint32_t *len) {
    const uint32_t *arg = req->arg;
    native_file_t *n = file_of(c, arg[0]);
    if (!n)
        return -SOS_EBADF;
    switch (req->number) {
    case SOS_CALL_CLOSE:
        n->open = false;                // whatever the close says
        return -native_errno(fs_close(&n->f));
    case SOS_CALL_READ:
        return !(n->f.flags & FS_O_READ) ? -SOS_EBADF
             : arg[1] > SOS_IO_MAX       ? -SOS_EINVAL : do_read(n, arg[1], data, len);
    case SOS_CALL_LSEEK:
        return do_lseek(n, arg, data, len);
    default: {                          // SOS_CALL_FSTAT
        fs_stat_t st;
        fs_err_t err = fs_fstat(&n->f, &st);
        return give_stat(err, &st, arg[1], data, len);
    }
    }
}

static int32_t by_dir(native_calls_t *c, const native_req_t *req, uint8_t *data, uint32_t *len) {
    native_dir_t *d = dir_of(c, req->arg[0]);
    if (!d)
        return -SOS_EBADF;
    if (req->number == SOS_CALL_CLOSEDIR) {
        d->open = false;
        return -native_errno(fs_closedir(&d->d));
    }
    return req->arg[1] > SOS_IO_MAX ? -SOS_EINVAL : do_readdir(d, req->arg[1], data, len);
}

bool native_calls_serve(native_calls_t *c, const native_req_t *req, uint8_t *data,
                        native_ans_t *ans) {
    *ans = (native_ans_t){ 0 };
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
    case SOS_CALL_CHMOD:
    case SOS_CALL_OPENDIR:
        ans->value = by_path(c, req, data, &ans->len);
        return true;
    case SOS_CALL_RENAME:
        ans->value = do_rename(c, req->arg[0], req->len, data);
        return true;
    case SOS_CALL_WRITE: {
        native_file_t *n = file_of(c, req->arg[0]);
        ans->value = -SOS_EBADF;
        return !n || do_write(n, data, req->len, &ans->value);
    }
    case SOS_CALL_CLOSE:
    case SOS_CALL_READ:
    case SOS_CALL_LSEEK:
    case SOS_CALL_FSTAT:
        ans->value = by_file(c, req, data, &ans->len);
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

bool native_calls_close_one(native_calls_t *c, fs_err_t *err) {
    for (int i = 0; i < NATIVE_FILES; i++) {
        if (c->files[i].open) {
            c->files[i].open = false;
            *err = fs_close(&c->files[i].f);
            return true;
        }
    }
    for (int i = 0; i < NATIVE_DIRS; i++) {
        if (c->dirs[i].open) {
            c->dirs[i].open = false;
            *err = fs_closedir(&c->dirs[i].d);
            return true;
        }
    }
    *err = FS_OK;
    return false;
}
