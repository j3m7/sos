// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "httpd/httpd_file.h"

#include <stdio.h>
#include <string.h>

#include "core/cardpaths.h"
#include "files/files.h"
#include "shell/shell.h"

// What a failure of the file layer means to someone outside.
static httpd_file_result_t outside(fs_err_t err) {
    switch (err) {
    case FS_OK:
        return HTTPD_FILE_OK;
    case FS_BUSY:
    case FS_NFILE:
        return HTTPD_FILE_BUSY;
    case FS_NOCARD:
    case FS_STALE:
    case FS_NOMEM:
        return HTTPD_FILE_DOWN;
    default:
        return HTTPD_FILE_NONE;
    }
}

static httpd_file_result_t refuse(httpd_file_t *f, const char *why) {
    f->why = why;
    return HTTPD_FILE_NONE;
}

// f->path as it stands: `owner`'s, and changed by nobody else. *st gets it.
static httpd_file_result_t check(httpd_file_t *f, uint16_t owner, fs_stat_t *st) {
    fs_err_t err = fs_stat(f->who, f->path, st);
    if (err != FS_OK) {
        f->why = fs_strerror(err);
        return outside(err);
    }
    if (st->uid != owner)
        return refuse(f, owner ? "isn't the user's own" : "isn't root's");
    if (st->mode & 022u)
        return refuse(f, "group or others can write it");
    if (st->kind != FS_KIND_DIR && st->kind != FS_KIND_FILE)
        return refuse(f, "isn't a file or a directory");
    return HTTPD_FILE_OK;
}

static httpd_file_result_t check_dir(httpd_file_t *f, uint16_t owner, fs_stat_t *st) {
    httpd_file_result_t r = check(f, owner, st);
    return r == HTTPD_FILE_OK && st->kind != FS_KIND_DIR ? refuse(f, "isn't a directory") : r;
}

void httpd_file_close(httpd_file_t *f) {
    if (f->open)
        fs_close(&f->file);
    f->open = false;
}

// Open f->path, which must be the file `id` names.
static httpd_file_result_t open_file(httpd_file_t *f) {
    fs_id_t id;
    fs_err_t err = fs_open(&f->file, f->who, f->path, FS_O_READ | FS_O_YIELD);
    f->open = err == FS_OK;
    if (f->open)
        err = fs_file_id(&f->file, &id);
    if (err != FS_OK) {
        httpd_file_close(f);
        f->why = fs_strerror(err);
        return outside(err);
    }
    if (id.ino == f->id.ino && id.gen == f->id.gen)
        return HTTPD_FILE_OK;
    httpd_file_close(f);
    return HTTPD_FILE_CHANGED;
}

static fs_err_t read_open(httpd_file_t *f, uint64_t at, void *buf, size_t n, size_t *got) {
    fs_err_t err = fs_seek(&f->file, at);
    return err == FS_OK ? fs_read(&f->file, buf, n, got) : err;
}

// The fs_stat_t (288 bytes) is this frame's alone.
__attribute__((noinline)) httpd_file_result_t httpd_file_find(const httpd_path_t *p,
                                                              httpd_file_t *f) {
    memset(f, 0, sizeof(*f));
    uint16_t owner = 0;
    fs_stat_t st;
    httpd_file_result_t r;
    if (p->user[0]) {
        int uid = files_user_uid(p->user);
        if (uid <= 0 || uid >= SHELL_UID_NOBODY)
            return refuse(f, "no such user, or root");
        owner = (uint16_t)uid;
        // Their own record or nothing: files_cred_of() would give "nobody"'s. And the home by its
        // name: files_home_dir() gives "/" for one that can't be used.
        f->who = files_cred_own(owner);
        if (!f->who)
            return refuse(f, "no credential is left for this user");
        snprintf(f->path, sizeof(f->path), CARD_HOME "/%s", p->user);
        r = check_dir(f, owner, &st);
        if (r != HTTPD_FILE_OK)
            return r;
        strcat(f->path, "/" HTTPD_USER_DIR);
    } else {
        f->who = &FS_USER;
        strcpy(f->path, CARD_WWW);
    }
    f->card = fs_card_id();
    r = check_dir(f, owner, &st);

    // Down the path, each part in its turn; httpd_path_parse() left no empty name, "." or "..".
    for (const char *s = p->path; r == HTTPD_FILE_OK && *s;) {
        size_t n = strcspn(s, "/"), len = strlen(f->path);
        if (len + 1 + n + sizeof("/" HTTPD_INDEX) > sizeof(f->path))
            return refuse(f, "the path is too long");
        f->path[len] = '/';
        memcpy(f->path + len + 1, s, n);
        f->path[len + 1 + n] = '\0';
        s += n;
        if (*s) {
            r = check_dir(f, owner, &st);
            s++;
        } else {
            r = check(f, owner, &st);
        }
    }
    if (r != HTTPD_FILE_OK)
        return r;
    if (st.kind == FS_KIND_DIR) {
        if (!p->dir)
            return HTTPD_FILE_DIR;
        strcat(f->path, "/" HTTPD_INDEX);
        r = check(f, owner, &st);
        if (r != HTTPD_FILE_OK)
            return r;
        if (st.kind != FS_KIND_FILE)
            return refuse(f, "isn't a file");
    } else if (p->dir) {
        return refuse(f, "is a file, and was asked for with a '/'");
    }
    if (!(st.mode & 04u))
        return refuse(f, "others can't read it, so it isn't published");
    f->id = st.id;
    f->size = st.size;
    f->mtime = st.mtime;
    r = open_file(f);
    httpd_file_close(f);
    // Nothing else ran since the stat, so another file here is a fault, not a change.
    return r == HTTPD_FILE_CHANGED ? HTTPD_FILE_NONE : r;
}

// The file by its name again, if it is still the one that was found. The fs_stat_t is this frame's
// alone.
static __attribute__((noinline)) httpd_file_result_t open_again(httpd_file_t *f) {
    fs_stat_t st;
    fs_err_t err = fs_stat(f->who, f->path, &st);
    if (err != FS_OK)
        return outside(err) == HTTPD_FILE_NONE ? HTTPD_FILE_CHANGED : outside(err);
    if (st.id.ino != f->id.ino || st.id.gen != f->id.gen || st.size != f->size ||
        st.mtime != f->mtime)
        return HTTPD_FILE_CHANGED;
    return open_file(f);
}

httpd_file_result_t httpd_file_read(httpd_file_t *f, uint64_t at, void *buf, size_t n,
                                    size_t *got) {
    *got = 0;
    if (fs_card_id() != f->card) {
        httpd_file_close(f);
        return HTTPD_FILE_CHANGED;
    }
    fs_err_t err = f->open ? read_open(f, at, buf, n, got) : FS_REVOKED;
    if (err == FS_REVOKED) {            // someone took the file, or it isn't open yet
        httpd_file_close(f);
        httpd_file_result_t r = open_again(f);
        if (r != HTTPD_FILE_OK)
            return r;
        err = read_open(f, at, buf, n, got);
    }
    if (err != FS_OK || at + *got >= f->size)
        httpd_file_close(f);
    return outside(err);
}

const char *httpd_file_type(const char *path) {
    static const struct {
        const char *ext, *type;
    } types[] = {
        {"html", "text/html; charset=utf-8"},
        {"htm", "text/html; charset=utf-8"},
        {"css", "text/css; charset=utf-8"},
        {"js", "text/javascript; charset=utf-8"},
        {"mjs", "text/javascript; charset=utf-8"},
        {"json", "application/json"},
        {"txt", "text/plain; charset=utf-8"},
        {"csv", "text/csv; charset=utf-8"},
        {"svg", "image/svg+xml"},
        {"png", "image/png"},
        {"jpg", "image/jpeg"},
        {"jpeg", "image/jpeg"},
        {"gif", "image/gif"},
        {"ico", "image/x-icon"},
        {"wasm", "application/wasm"},
    };
    const char *slash = strrchr(path, '/');
    const char *dot = strrchr(slash ? slash : path, '.');
    for (size_t i = 0; dot && i < sizeof(types) / sizeof(types[0]); i++) {
        const char *a = dot + 1, *b = types[i].ext;
        while (*a && (*a | 0x20) == *b) {       // the extensions are letters only
            a++;
            b++;
        }
        if (!*a && !*b)
            return types[i].type;
    }
    return "application/octet-stream";
}
