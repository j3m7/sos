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

// What httpd_file_find() looks at next (f->step).
enum {
    AT_START,                           // nothing yet
    AT_HOME,                            // the user's home
    AT_TOP,                             // their public_html, or the system's directory
    AT_PATH,                            // the next name of the path, from f->next
    AT_INDEX,                           // the directory's index.html
    AT_LIST,                            // there is none: the directory itself again, to list it
    AT_GZ,                              // the ".gz" copy of the file that was found
};

// f->path as it stands: `owner`'s, and changed by nobody else. *st gets it.
static httpd_file_result_t check(httpd_file_t *f, uint16_t owner, fs_stat_t *st) {
    fs_err_t err = fs_stat(f->who, f->path, st);
    if (err != FS_OK) {
        f->absent = err == FS_NOENT && f->step == AT_INDEX;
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
    httpd_list_close(&f->list);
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

#define STR_(n) #n
#define STR(n) STR_(n)
#define TOO_DEEP "more than " STR(HTTPD_DEPTH_MAX) " directories deep"

// Whether `p` is over the limit, its last name counted as a directory if `dir`.
static bool too_deep(const httpd_path_t *p, bool dir) {
    unsigned n = dir && p->path[0];
    for (const char *s = p->path; *s; s++)
        n += *s == '/';
    return n > HTTPD_DEPTH_MAX;
}

// The first question of a look-up: whose files, and where they start.
static httpd_file_result_t begin(const httpd_path_t *p, httpd_file_t *f) {
    httpd_file_close(f);                // the last look-up's, if it is still open
    memset(f, 0, sizeof(*f));
    f->card = fs_card_id();
    if (too_deep(p, p->dir))
        return refuse(f, TOO_DEEP);
    if (!p->user[0]) {
        f->who = &FS_USER;
        strcpy(f->path, CARD_WWW);
        f->step = AT_TOP;
        return HTTPD_FILE_MORE;
    }
    int uid = files_user_uid(p->user);
    if (uid <= 0 || uid >= SHELL_UID_NOBODY)
        return refuse(f, "no such user, or root");
    f->owner = (uint16_t)uid;
    // Their own record or nothing: files_cred_of() would give "nobody"'s. And the home by its
    // name: files_home_dir() gives "/" for one that can't be used.
    f->who = files_cred_own(f->owner);
    if (!f->who)
        return refuse(f, "no credential is left for this user");
    snprintf(f->path, sizeof(f->path), CARD_HOME "/%s", p->user);
    f->step = AT_HOME;
    return HTTPD_FILE_MORE;
}

// f->path is the file, and *st what it is: whether it is published, and can be opened. It is left
// open (FS_O_YIELD) for httpd_file_read().
static httpd_file_result_t found(httpd_file_t *f, const fs_stat_t *st) {
    if (!(st->mode & 04u))
        return refuse(f, "others can't read it, so it isn't published");
    f->id = st->id;
    f->size = st->size;
    f->mtime = st->mtime;
    httpd_file_result_t r = open_file(f);
    // Nothing else ran since the stat, so another file here is a fault, not a change.
    return r == HTTPD_FILE_CHANGED ? HTTPD_FILE_NONE : r;
}

// The file is served; its ".gz" copy is the next thing to look at, if that would do too.
static httpd_file_result_t found_plain(httpd_file_t *f, const fs_stat_t *st, bool gzip) {
    httpd_file_result_t r = found(f, st);
    if (r != HTTPD_FILE_OK || !gzip)
        return r;
    strcat(f->path, HTTPD_GZ);
    f->step = AT_GZ;
    return HTTPD_FILE_MORE;
}

// The copy: by the same rules, and if it isn't served the file itself is.
static httpd_file_result_t look_gz(httpd_file_t *f, fs_stat_t *st) {
    const fs_id_t id = f->id;
    const uint64_t size = f->size;
    const fs_time_t mtime = f->mtime;
    httpd_file_result_t r = check(f, f->owner, st);
    if (r == HTTPD_FILE_OK) {
        // The copy takes the file's place in the one handle. If it then can't be opened,
        // httpd_file_read() opens the file again by its name.
        if (st->kind == FS_KIND_FILE && (st->mode & 04u))
            httpd_file_close(f);
        r = st->kind == FS_KIND_FILE ? found(f, st) : refuse(f, "isn't a file");
    }
    f->gz = r == HTTPD_FILE_OK;
    if (f->gz || r == HTTPD_FILE_DOWN)
        return r;
    f->path[strlen(f->path) - strlen(HTTPD_GZ)] = '\0';
    f->id = id;
    f->size = size;
    f->mtime = mtime;
    if (f->why && !strcmp(f->why, fs_strerror(FS_NOENT)))
        f->why = NULL;                  // there is none
    return HTTPD_FILE_OK;
}

// The path's last name was looked at.
static httpd_file_result_t arrived(const httpd_path_t *p, httpd_file_t *f, const fs_stat_t *st,
                                   bool gzip) {
    if (st->kind == FS_KIND_DIR) {
        if (!p->dir)                    // no redirect to a path that is refused
            return too_deep(p, true) ? refuse(f, TOO_DEEP) : HTTPD_FILE_DIR;
        strcat(f->path, "/" HTTPD_INDEX);
        f->step = AT_INDEX;
        return HTTPD_FILE_MORE;
    }
    return p->dir ? refuse(f, "is a file, and was asked for with a '/'") : found_plain(f, st, gzip);
}

// The directory has no index.html at all. One that is there and isn't served never comes here: taking
// a page off the web must not put a list in its place.
static httpd_file_result_t no_index(httpd_file_t *f, const httpd_conf_t *conf) {
    if (!conf->listings)
        return HTTPD_FILE_NONE;
    f->path[strlen(f->path) - strlen("/" HTTPD_INDEX)] = '\0';
    f->why = NULL;
    f->step = AT_LIST;
    return HTTPD_FILE_MORE;
}

// Checked in the same call as it is opened: its owner may have put another in its place since.
static httpd_file_result_t open_list(const httpd_path_t *p, httpd_file_t *f, fs_stat_t *st) {
    httpd_file_result_t r = check_dir(f, f->owner, st);
    if (r != HTTPD_FILE_OK)
        return r;
    if (!(st->mode & 04u))
        return refuse(f, "has no " HTTPD_INDEX ", and others can't read it, so it isn't listed");
    fs_err_t err = httpd_list_open(&f->list, p, f->who, f->owner, f->path);
    if (err == FS_OK)
        return HTTPD_FILE_LIST;
    f->why = fs_strerror(err);
    return outside(err);
}

// Look at one name. The fs_stat_t (296 bytes) is this frame's alone.
static __attribute__((noinline)) httpd_file_result_t look(const httpd_path_t *p, const httpd_conf_t *conf,
                                                          bool gzip, httpd_file_t *f) {
    fs_stat_t st;
    httpd_file_result_t r;
    if (f->step == AT_HOME) {
        r = check_dir(f, f->owner, &st);
        if (r != HTTPD_FILE_OK)
            return r;
        strcat(f->path, "/");
        strcat(f->path, conf->userdir);
        f->step = AT_TOP;
        return HTTPD_FILE_MORE;
    }
    if (f->step == AT_TOP) {
        r = check_dir(f, f->owner, &st);
        if (r != HTTPD_FILE_OK)
            return r;
        f->step = AT_PATH;
        return p->path[0] ? HTTPD_FILE_MORE : arrived(p, f, &st, gzip);
    }
    if (f->step == AT_LIST)
        return open_list(p, f, &st);
    if (f->step == AT_INDEX) {
        r = check(f, f->owner, &st);
        if (f->absent)
            return no_index(f, conf);
        if (r != HTTPD_FILE_OK)
            return r;
        return st.kind == FS_KIND_FILE ? found_plain(f, &st, gzip) : refuse(f, "isn't a file");
    }
    if (f->step == AT_GZ)
        return look_gz(f, &st);
    // Down the path, each part in its turn; httpd_path_parse() left no empty name, "." or "..".
    const char *s = p->path + f->next;
    size_t n = strcspn(s, "/"), len = strlen(f->path);
    if (len + 1 + n + sizeof("/" HTTPD_INDEX HTTPD_GZ) > sizeof(f->path))
        return refuse(f, "the path is too long");
    f->path[len] = '/';
    memcpy(f->path + len + 1, s, n);
    f->path[len + 1 + n] = '\0';
    if (s[n]) {
        f->next = (uint16_t)(f->next + n + 1);
        r = check_dir(f, f->owner, &st);
        if (r != HTTPD_FILE_OK)
            return r;
        return p->path[f->next] ? HTTPD_FILE_MORE : arrived(p, f, &st, gzip);
    }
    r = check(f, f->owner, &st);
    return r == HTTPD_FILE_OK ? arrived(p, f, &st, gzip) : r;
}

httpd_file_result_t httpd_file_find(const httpd_path_t *p, const httpd_conf_t *conf, bool gzip,
                                    httpd_file_t *f) {
    httpd_file_result_t r = f->step == AT_START ? begin(p, f) : HTTPD_FILE_MORE;
    if (r == HTTPD_FILE_MORE) {
        if (fs_card_id() == f->card) {
            r = look(p, conf, gzip, f);
        } else {
            f->why = "the card was changed";
            r = HTTPD_FILE_DOWN;
        }
    }
    if (r != HTTPD_FILE_MORE) {
        f->step = AT_START;
        if (r != HTTPD_FILE_OK && r != HTTPD_FILE_LIST)
            httpd_file_close(f);        // the file itself, open while its copy was looked at
    }
    return r;
}

// The file by its name again, if it is still the one that was found. The fs_stat_t is this frame's
// alone.
static __attribute__((noinline)) httpd_file_result_t open_again(httpd_file_t *f) {
    fs_stat_t st;
    fs_err_t err = fs_stat(f->who, f->path, &st);
    if (err != FS_OK)
        return outside(err) == HTTPD_FILE_NONE ? HTTPD_FILE_CHANGED : outside(err);
    if (st.id.ino != f->id.ino || st.id.gen != f->id.gen || st.size != f->size ||
        !fs_time_same(st.mtime, f->mtime))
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

size_t httpd_file_plain(const httpd_file_t *f) {
    return strlen(f->path) - (f->gz ? strlen(HTTPD_GZ) : 0);
}

bool httpd_file_is_json(const char *path, size_t n) {
    static const char ext[] = ".json";
    size_t k = sizeof(ext) - 1;
    if (n < k || path[n - k] != '.')
        return false;
    for (size_t i = 1; i < k; i++)
        if ((path[n - k + i] | 0x20) != ext[i])
            return false;
    return true;
}

const char *httpd_file_type(const httpd_conf_t *conf, const char *path, size_t n) {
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
    const char *rule = httpd_conf_type(conf, path, n);
    if (rule)
        return rule;
    size_t dot = n;
    while (dot && path[dot - 1] != '.' && path[dot - 1] != '/')
        dot--;
    if (!dot || path[dot - 1] == '/')
        return "application/octet-stream";
    for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
        size_t k = 0;
        while (dot + k < n && (path[dot + k] | 0x20) == types[i].ext[k])
            k++;                        // the extensions are letters only
        if (dot + k == n && !types[i].ext[k])
            return types[i].type;
    }
    return "application/octet-stream";
}
