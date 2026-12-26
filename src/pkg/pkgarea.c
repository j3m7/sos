// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "pkg/pkgarea.h"

#include <stdio.h>
#include <string.h>

#include "core/cardpaths.h"
#include "core/heaptag.h"

// --- paths ---------------------------------------------------------------------------------------

void pkgarea_system(pkgarea_t *a, const fs_cred_t *who) {
    *a = (pkgarea_t){.who = who, .top = CARD_VAR, .pages = true};
}

bool pkgarea_home(pkgarea_t *a, const fs_cred_t *who, const char *home) {
    *a = (pkgarea_t){.who = who};
    return snprintf(a->top, sizeof(a->top), "%s", home) < (int)sizeof(a->top);
}

const char *pkgarea_path(const pkgarea_t *a, char out[PKGAREA_PATH], const char *in, const char *rest) {
    if (snprintf(out, PKGAREA_PATH, "%s/%s%s", a->top, in, rest) >= PKGAREA_PATH)
        out[0] = '\0';
    return out;
}

bool pkgarea_takes(const pkgarea_t *a, const char *path) {
    return a->pages || path[0] != 'm';
}

static bool missing(fs_err_t err) {
    return err == FS_NOENT || err == FS_NOPATH;
}

// --- reading -------------------------------------------------------------------------------------

char *pkgarea_read(const fs_cred_t *who, const char *path, size_t most, size_t *len, fs_err_t *err) {
    fs_file_t f;
    *len = 0;
    *err = fs_open(&f, who, path, FS_O_READ);
    if (*err != FS_OK)
        return NULL;
    uint64_t size = fs_size(&f);
    char *text = NULL;
    if (size > most)
        *err = FS_INVAL;
    else if (!(text = heap_alloc_in(HEAP_FILES, HEAP_BULK, (size_t)size + 1)))
        *err = FS_NOMEM;
    else
        *err = fs_read(&f, text, (size_t)size, len);
    (void)fs_close(&f);
    if (*err != FS_OK) {
        heap_release(HEAP_FILES, text);
        return NULL;
    }
    text[*len] = '\0';
    return text;
}

char *pkgarea_pkg(const pkgarea_t *a, const char *name, size_t *len, pkg_t *p, const char **why) {
    char rest[PKG_NAME_MAX + 6], path[PKGAREA_PATH];
    fs_err_t err;
    unsigned line;
    snprintf(rest, sizeof(rest), "%s/PKG", name);
    char *text = pkgarea_read(a->who, pkgarea_path(a, path, "apps/", rest), PKG_TEXT_MAX, len, &err);
    if (!text) {
        *why = missing(err) ? NULL : fs_strerror(err);
        return NULL;
    }
    *why = pkg_read(text, *len, p, &line);
    if (!*why && strcmp(p->name, name) != 0)
        *why = "PKG has another name";
    if (*why) {
        heap_release(HEAP_FILES, text);
        return NULL;
    }
    return text;
}

// --- putting in place ----------------------------------------------------------------------------

enum { LOOK, OLD_OUT, NEW_IN, UNDO, READ, STALE, PAGES, PROGRAMS, WIPE, IDLE };

static const char *const working[] = {".old", ".ready", ".new", ".get"};
#define WIPE_NEW 2u

static void free_texts(pkgput_t *p) {
    heap_release(HEAP_FILES, p->before);
    heap_release(HEAP_FILES, p->after);
    p->before = p->after = NULL;
}

void pkgput_stop(pkgput_t *p) {
    if (p->walking)
        walk_stop(&p->walk);
    p->walking = false;
    free_texts(p);
    p->state = IDLE;
}

void pkgput_start(pkgput_t *p, const pkgarea_t *a, bool all) {
    pkgput_stop(p);
    p->area = a;
    p->all = all;
    p->undone = p->found = false;
    p->wipe = 0;
    p->name[0] = '\0';
    p->state = LOOK;
}

static pkgput_result_t failed(pkgput_t *p, fs_err_t err) {
    p->err = err;
    pkgput_stop(p);
    return PKGPUT_FAILED;
}

static __attribute__((noinline)) fs_err_t is_there(const pkgput_t *p, const char *path) {
    fs_stat_t st;
    return fs_stat(p->area->who, path, &st);
}

// The name of the first entry of `dir`, in `name` (`cap` bytes); "" for none or no such directory.
static __attribute__((noinline)) fs_err_t first_in(const pkgput_t *p, const char *dir, char *name, size_t cap) {
    fs_dir_t d;
    fs_stat_t st;
    name[0] = '\0';
    fs_err_t err = fs_opendir(&d, p->area->who, dir);
    if (err != FS_OK)
        return missing(err) ? FS_OK : err;
    err = fs_readdir(&d, &st);
    (void)fs_closedir(&d);
    if (err != FS_OK)
        return err;
    size_t n = strlen(st.name);
    if (n >= cap)
        return FS_INVAL;
    memcpy(name, st.name, n + 1);
    return FS_OK;
}

// A piece of throwing `working[p->wipe]` away. True once it is gone.
static bool wipe_step(pkgput_t *p, fs_err_t *err) {
    *err = FS_OK;
    if (!p->walking) {
        if (!walk_start(&p->walk, p->area->who, pkgarea_path(p->area, p->at, "apps/", working[p->wipe])))
            *err = FS_INVAL;
        p->walking = *err == FS_OK;
        return false;
    }
    static fs_stat_t st;            // 288 bytes off the stack; core 0 alone runs commands
    int werr = FS_OK;
    walk_event_t e = walk_next(&p->walk, &st, &werr);
    if (e == WALK_FILE || e == WALK_LEAVE) {
        *err = fs_remove(p->area->who, walk_path(&p->walk));
        if (*err == FS_OK)
            walk_removed(&p->walk);
        else
            snprintf(p->at, sizeof(p->at), "%s", walk_path(&p->walk));
    } else if (e == WALK_ERROR && !missing((fs_err_t)werr)) {
        *err = werr >= WALK_TOO_LONG ? FS_INVAL : (fs_err_t)werr;
    }
    if (e != WALK_END)
        return false;
    walk_stop(&p->walk);
    p->walking = false;
    return true;
}

// The one package in .ready/apps, if it isn't in place yet: its name, and what is done with the old one.
static pkgput_result_t look(pkgput_t *p) {
    char dir[PKGAREA_PATH];
    fs_err_t err = is_there(p, pkgarea_path(p->area, p->at, "apps/", ".ready"));
    if (missing(err)) {
        p->state = WIPE;
        return PKGPUT_MORE;
    }
    p->found = err == FS_OK;
    if (err == FS_OK)
        err = first_in(p, pkgarea_path(p->area, p->at, "apps/", ".ready/apps"), p->name, sizeof(p->name));
    if (err == FS_OK && p->name[0] && !pkg_name_ok(p->name))
        err = FS_INVAL;
    if (err != FS_OK)
        return failed(p, err);
    if (!p->name[0]) {
        p->state = READ;
        return PKGPUT_MORE;
    }
    err = is_there(p, pkgarea_path(p->area, dir, "apps/", p->name));
    if (err != FS_OK && !missing(err))
        return failed(p, err);
    p->state = err == FS_OK ? OLD_OUT : NEW_IN;
    return PKGPUT_MORE;
}

static pkgput_result_t move(pkgput_t *p, bool out) {
    char from[PKGAREA_PATH], ready[PKG_NAME_MAX + 14];
    snprintf(ready, sizeof(ready), ".ready/apps/%s", p->name);
    pkgarea_path(p->area, from, "apps/", out ? p->name : ready);
    char to[PKGAREA_PATH];
    pkgarea_path(p->area, to, "apps/", out ? ".old" : p->name);
    fs_err_t err = fs_rename(p->area->who, from, to, 0);
    if (err != FS_OK) {
        pkgarea_path(p->area, p->at, "apps/", p->name);
        if (!out)
            return failed(p, err);
        p->err = err;               // it is in use, say: the old version stays, whole
        p->state = UNDO;
        return PKGPUT_MORE;
    }
    p->state = out ? NEW_IN : READ;
    return PKGPUT_MORE;
}

// Nothing of .ready was put in place. It takes the name of what was never whole before any of it is deleted:
// a stop on the way would leave a part of it to be put in place.
static pkgput_result_t undo(pkgput_t *p) {
    char from[PKGAREA_PATH], to[PKGAREA_PATH];
    fs_err_t err = fs_rename(p->area->who, pkgarea_path(p->area, from, "apps/", ".ready"),
                             pkgarea_path(p->area, to, "apps/", ".new"), 0);
    if (err != FS_OK)
        return failed(p, p->err);   // still whole: the next run goes on with it
    p->undone = true;
    p->wipe = WIPE_NEW;
    p->state = WIPE;
    return PKGPUT_MORE;
}

// What was replaced, and what is there now. With no old version there is nothing to take away.
static pkgput_result_t read_both(pkgput_t *p) {
    pkg_t *pkg = heap_alloc_in(HEAP_FILES, HEAP_BULK, sizeof(*pkg));
    if (!pkg)
        return failed(p, FS_NOMEM);
    fs_err_t err;
    unsigned line;
    const char *why;
    p->state = PAGES;
    p->before = pkgarea_read(p->area->who, pkgarea_path(p->area, p->at, "apps/", ".old/PKG"), PKG_TEXT_MAX,
                             &p->before_len, &err);
    if (p->before && !pkg_read(p->before, p->before_len, pkg, &line)) {
        char name[PKG_NAME_MAX + 1];
        strcpy(name, pkg->name);
        strcpy(p->name, name);
        p->after = pkgarea_pkg(p->area, name, &p->after_len, pkg, &why);
        if (p->after)
            p->state = STALE;
        p->file_at = 0;
    }
    heap_release(HEAP_FILES, pkg);
    if (!p->before && err == FS_NOMEM)
        return failed(p, err);
    return PKGPUT_MORE;
}

static bool lists(const char *text, size_t len, const char *path) {
    pkg_file_t f;
    for (size_t at = 0; pkg_next_file(text, len, &at, &f);)
        if (!strcmp(f.path, path))
            return true;
    return false;
}

// A launcher or page of the old version that the new one hasn't.
static pkgput_result_t stale(pkgput_t *p) {
    pkg_file_t f;
    if (!pkg_next_file(p->before, p->before_len, &p->file_at, &f)) {
        free_texts(p);
        p->state = PAGES;
        return PKGPUT_MORE;
    }
    if (!pkg_path_outside(f.path) || !pkgarea_takes(p->area, f.path) || lists(p->after, p->after_len, f.path))
        return PKGPUT_MORE;
    fs_err_t err = fs_remove(p->area->who, pkgarea_path(p->area, p->at, f.path, ""));
    return err == FS_OK || missing(err) ? PKGPUT_MORE : failed(p, err);
}

// The next file of .ready/man or .ready/bin over its namesake.
static pkgput_result_t place(pkgput_t *p, const char *kind) {
    char from[PKGAREA_PATH], name[PKG_PATH_MAX + 1], rest[PKG_PATH_MAX + 16];
    snprintf(rest, sizeof(rest), ".ready/%s", kind);
    fs_err_t err = first_in(p, pkgarea_path(p->area, p->at, "apps/", rest), name, sizeof(name));
    if (err != FS_OK)
        return failed(p, err);
    if (!name[0]) {
        p->state = p->state == PAGES ? PROGRAMS : WIPE;
        return PKGPUT_MORE;
    }
    snprintf(rest, sizeof(rest), ".ready/%s%s", kind, name);
    err = fs_rename(p->area->who, pkgarea_path(p->area, from, "apps/", rest),
                    pkgarea_path(p->area, p->at, kind, name), FS_RENAME_REPLACE);
    return err == FS_OK ? PKGPUT_MORE : failed(p, err);
}

static pkgput_result_t wipe(pkgput_t *p) {
    fs_err_t err;
    if (wipe_step(p, &err)) {
        if (p->undone) {
            pkgarea_path(p->area, p->at, "apps/", p->name);
            return failed(p, p->err);
        }
        if (++p->wipe == (p->all ? 4u : 2u)) {
            p->state = IDLE;
            return PKGPUT_DONE;
        }
    }
    if (err == FS_OK)
        return PKGPUT_MORE;
    if (p->undone) {                // the next run throws the rest away
        pkgarea_path(p->area, p->at, "apps/", p->name);
        return failed(p, p->err);
    }
    return failed(p, err);
}

pkgput_result_t pkgput_step(pkgput_t *p) {
    switch (p->state) {
    case LOOK:
        return look(p);
    case OLD_OUT:
        return move(p, true);
    case NEW_IN:
        return move(p, false);
    case UNDO:
        return undo(p);
    case READ:
        return read_both(p);
    case STALE:
        return stale(p);
    case PAGES:
        return place(p, "man/");
    case PROGRAMS:
        return place(p, "bin/");
    case WIPE:
        return wipe(p);
    default:
        return PKGPUT_DONE;
    }
}
