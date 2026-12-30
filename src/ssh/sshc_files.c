// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A user's known hosts and SSH key on the card (see sshc_files.h).

#include "ssh/sshc_files.h"

#include <stdio.h>
#include <string.h>

#include "core/cardpaths.h"
#include "core/heaptag.h"
#include "files/files.h"
#include "files/partname.h"
#include "files/sdcard.h"

#define CHUNK 512

const char *sshc_place(shell_t *sh, sshc_place_t *p, bool *said) {
    *said = false;
    memset(p, 0, sizeof(*p));
    p->who = files_cred(sh);
    p->uid = shell_uid(sh);
    if (!sdcard_mount(sh)) {
        *said = true;
        return "no card";
    }
    if (shell_is_root(sh))
        snprintf(p->dir, sizeof(p->dir), CARD_CONF "/ssh");
    else {
        char home[sizeof(p->dir) - 5];
        files_home_dir(shell_uid(sh), shell_user(sh), home, sizeof(home));
        if (!strcmp(home, "/"))
            return "you have no home directory on this card to keep known hosts in";
        snprintf(p->dir, sizeof(p->dir), "%s/.ssh", home);
    }
    snprintf(p->known, sizeof(p->known), "%s/known_hosts", p->dir);
    snprintf(p->key, sizeof(p->key), "%s/id_ed25519.sos", p->dir);
    return NULL;
}

// Is `path` the user's own, and nobody else's to write? FS_NOENT and the like as they are.
static fs_err_t own(const sshc_place_t *p, const char *path, fs_kind_t kind, const char **why) {
    fs_stat_t *st = heap_alloc(HEAP_FILES, sizeof(*st));
    if (!st)
        return FS_NOMEM;
    fs_err_t err = fs_stat(p->who, path, st);
    if (err == FS_OK && (st->kind != kind || st->uid != p->uid || (st->mode & 022)))
        *why = "it, or the directory it is in, isn't yours alone to write (see 'ls -l'; chmod go-w)";
    heap_release(HEAP_FILES, st);
    return err;
}

// Open the user's file for reading. FS_NOENT: there is none; *why: it isn't to be trusted.
static fs_err_t open_own(const sshc_place_t *p, const char *path, fs_file_t *f, const char **why) {
    *why = NULL;
    fs_err_t err = own(p, p->dir, FS_KIND_DIR, why);
    if (err == FS_OK && !*why)
        err = own(p, path, FS_KIND_FILE, why);
    if (err == FS_OK && !*why)
        err = fs_open(f, p->who, path, FS_O_READ);
    return err;
}

// The same for the known hosts, which are read whole at a time: *why, too, if there are too many.
static const char too_large[] = "it is larger than 128 KB: take out hosts you don't need ('man ssh-keygen' says how)";
static fs_err_t open_known(const sshc_place_t *p, fs_file_t *f, const char **why) {
    fs_err_t err = open_own(p, p->known, f, why);
    if (err == FS_OK && !*why && fs_size(f) > SSHC_KNOWN_FILE_MAX) {
        fs_close(f);
        *why = too_large;
    }
    return err;
}

// The directory, made private if it isn't there. NULL, or why it can't be used.
static const char *make_dir(const sshc_place_t *p) {
    const char *why = NULL;
    fs_err_t err = own(p, p->dir, FS_KIND_DIR, &why);
    if (err == FS_NOENT)
        err = fs_mkdir_flags(p->who, p->dir, FS_O_PRIVATE);
    return why ? why : err == FS_OK ? NULL : fs_strerror(err);
}

typedef struct {
    fs_file_t f;
    char buf[CHUNK];
} reader_t;

const char *sshc_known_look(const sshc_place_t *p, const char *host, uint16_t port,
                            const uint8_t *blob, size_t len, known_t *k, known_verdict_t *v) {
    *v = KNOWN_BROKEN;
    if (!known_start(k, host, port, blob, len))
        return "the key is too long";
    reader_t *r = heap_alloc(HEAP_FILES, sizeof(*r));
    if (!r)
        return "out of memory";
    const char *why;
    fs_err_t err = open_known(p, &r->f, &why);
    if (err == FS_OK && !why) {
        size_t got;
        while ((err = fs_read(&r->f, r->buf, sizeof(r->buf), &got)) == FS_OK && got)
            known_feed(k, r->buf, got);
        fs_close(&r->f);
    } else if (err == FS_NOENT)
        err = FS_OK;
    heap_release(HEAP_FILES, r);
    if (why || err != FS_OK)
        return why ? why : fs_strerror(err);
    *v = known_end(k);
    return NULL;
}

const char *sshc_known_add(shell_t *sh, const sshc_place_t *p, const char *host, uint16_t port,
                           const uint8_t *blob, size_t len) {
    char line[1 + KNOWN_NEW_MAX] = "\n";
    size_t n = known_new_line(host, port, blob, len, line + 1), put = 0;
    if (!n)
        return "the key can't be written as a line";
    const char *why = make_dir(p);
    if (why)
        return why;
    fs_file_t *f = heap_alloc(HEAP_FILES, sizeof(*f));
    if (!f)
        return "out of memory";
    // Does the last line end? An editor may have left it open, and this one would be lost in it.
    bool open_line = false;
    fs_err_t err = open_known(p, f, &why);
    if (err == FS_OK && !why) {
        char last = '\n';
        size_t got;
        uint64_t size = fs_size(f);
        if (size + 1 + n > SSHC_KNOWN_FILE_MAX)
            why = too_large;            // it couldn't be read again
        if (size && (err = fs_seek(f, size - 1)) == FS_OK)
            err = fs_read(f, &last, 1, &got);
        open_line = last != '\n';
        fs_close(f);
    } else if (err == FS_NOENT)
        err = FS_OK;
    if (err == FS_OK && !why) {
        files_note_change(sh, p->known);
        err = fs_open(f, p->who, p->known, FS_O_WRITE | FS_O_CREATE | FS_O_APPEND | FS_O_PRIVATE);
        if (err == FS_OK) {
            const char *from = open_line ? line : line + 1;
            n += open_line;
            err = fs_write(f, from, n, &put);
            if (err == FS_OK && put != n)
                err = FS_NOSPC;
            if (err == FS_OK)
                err = fs_sync(f);
            fs_err_t end = fs_close(f);
            if (err == FS_OK)
                err = end;
        }
    }
    heap_release(HEAP_FILES, f);
    return why ? why : err == FS_OK ? NULL : fs_strerror(err);
}

// `path` replaced by what was written to `f` at `part`, which this closes. The error, FS_OK if none.
static fs_err_t put_in_place(shell_t *sh, const sshc_place_t *p, fs_file_t *f, const char *part,
                             const char *path, fs_err_t err) {
    if (err == FS_OK)
        err = fs_sync(f);
    fs_err_t end = fs_close(f);
    if (err == FS_OK)
        err = end;
    if (err == FS_OK) {
        files_note_change(sh, path);
        err = fs_rename(p->who, part, path, FS_RENAME_REPLACE);
    }
    if (err != FS_OK)
        fs_remove(p->who, part);
    return err;
}

// The temporary file beside `path`, private. One left by a power cut is only ever ours.
static fs_err_t open_part(const sshc_place_t *p, const char *path, char part[SSHC_PATH_MAX + 8],
                          fs_file_t *f) {
    snprintf(part, SSHC_PATH_MAX + 8, "%s" PARTNAME_SUFFIX, path);
    fs_remove(p->who, part);
    return fs_open(f, p->who, part, FS_O_WRITE | FS_O_CREATE | FS_O_EXCL | FS_O_PRIVATE);
}

typedef struct {
    fs_file_t in, out;
    char part[SSHC_PATH_MAX + 8];
    size_t len;
    bool cut;                           // the line is longer than the buffer: never shown or dropped
    char buf[CHUNK];
    char line[KNOWN_LINE_MAX + 1];
    char put[CHUNK];                    // what goes to `out` next, whole chunks at a time
    size_t put_len;
} edit_t;

static fs_err_t put_out(edit_t *e) {
    size_t did;
    fs_err_t err = fs_write(&e->out, e->put, e->put_len, &did);
    if (err == FS_OK && did != e->put_len)
        err = FS_NOSPC;
    e->put_len = 0;
    return err;
}

static fs_err_t put_more(edit_t *e, const char *s, size_t n) {
    fs_err_t err = FS_OK;
    while (err == FS_OK && n) {
        size_t k = sizeof(e->put) - e->put_len;
        if (k > n)
            k = n;
        memcpy(e->put + e->put_len, s, k);
        e->put_len += k;
        s += k;
        n -= k;
        if (e->put_len == sizeof(e->put))
            err = put_out(e);
    }
    return err;
}

const char *sshc_known_edit(shell_t *sh, const sshc_place_t *p, const char *name,
                            void (*show)(shell_t *sh, unsigned number, const char *line),
                            unsigned *lines) {
    *lines = 0;
    edit_t *e = heap_zalloc(HEAP_FILES, sizeof(*e));
    if (!e)
        return "out of memory";
    const char *why;
    fs_err_t err = open_known(p, &e->in, &why);
    if (why || err != FS_OK) {
        heap_release(HEAP_FILES, e);
        return why ? why : err == FS_NOENT ? NULL : fs_strerror(err);
    }
    if (!show)
        err = open_part(p, p->known, e->part, &e->out);
    bool writing = !show && err == FS_OK;
    size_t got = 0;
    unsigned number = 1;
    while (err == FS_OK) {
        err = fs_read(&e->in, e->buf, sizeof(e->buf), &got);
        bool end = err == FS_OK && !got;
        for (size_t i = 0; err == FS_OK && (i < got || end); i++) {
            char c = end ? '\n' : e->buf[i];
            if (c != '\n' && e->len < KNOWN_LINE_MAX) {
                e->line[e->len++] = c;
                continue;
            }
            // The line's end, or a piece of one too long: the pieces are copied as they are.
            e->line[e->len] = '\0';
            bool marked, names = !e->cut && c == '\n' &&
                                 known_line_names(e->line, e->len, name, &marked);
            if (names && (show || !marked)) {   // a revoked key stays revoked
                ++*lines;
                if (show)
                    show(sh, number, e->line);
            } else if (writing && (e->len || !end)) {
                err = put_more(e, e->line, e->len);
                if (err == FS_OK && c == '\n')
                    err = put_more(e, "\n", 1);
            }
            e->len = 0;
            e->cut = c != '\n';
            if (e->cut)
                e->line[e->len++] = c;
            else
                number++;
            if (end)
                break;
        }
        if (end)
            break;
    }
    fs_close(&e->in);
    if (writing && err == FS_OK && *lines && e->put_len)
        err = put_out(e);
    if (writing) {
        if (*lines || err != FS_OK)
            err = put_in_place(sh, p, &e->out, e->part, p->known, err);
        else {
            fs_close(&e->out);          // nothing to change
            fs_remove(p->who, e->part);
        }
    }
    heap_release(HEAP_FILES, e);
    return err == FS_OK ? NULL : fs_strerror(err);
}

const char *sshc_key_load(const sshc_place_t *p, sshc_key_t *k, bool *there) {
    *there = false;
    reader_t *r = heap_alloc(HEAP_FILES, sizeof(*r));
    if (!r)
        return "out of memory";
    _Static_assert(CHUNK >= SSHC_FILE_MAX, "the file fits in one read");
    const char *why;
    size_t got = 0;
    fs_err_t err = open_own(p, p->key, &r->f, &why);
    *there = err != FS_NOENT;
    if (err == FS_OK && !why) {
        err = fs_read(&r->f, r->buf, sizeof(r->buf), &got);
        fs_close(&r->f);
        if (err == FS_OK)
            why = sshc_key_parse(r->buf, got, k);
    }
    heap_release(HEAP_FILES, r);
    return why ? why : err == FS_OK || err == FS_NOENT ? NULL : fs_strerror(err);
}

const char *sshc_key_store(shell_t *sh, const sshc_place_t *p, const sshc_key_t *k) {
    const char *why = make_dir(p);
    if (why)
        return why;
    char text[SSHC_FILE_MAX], part[SSHC_PATH_MAX + 8];
    size_t n = sshc_key_format(k, text), put = 0;
    fs_file_t *f = heap_alloc(HEAP_FILES, sizeof(*f));
    if (!f)
        return "out of memory";
    fs_err_t err = open_part(p, p->key, part, f);
    if (err == FS_OK) {
        err = fs_write(f, text, n, &put);
        if (err == FS_OK && put != n)
            err = FS_NOSPC;
        err = put_in_place(sh, p, f, part, p->key, err);
    }
    heap_release(HEAP_FILES, f);
    return err == FS_OK ? NULL : fs_strerror(err);
}
