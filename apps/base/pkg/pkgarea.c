// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "pkg/pkgarea.h"

#include <stdio.h>
#include <string.h>

#include "core/cardpaths.h"
#include "core/heaptag.h"
#include "files/files.h"
#include "pkg/host.h"

// --- paths ---------------------------------------------------------------------------------------

void pkgarea_system(pkgarea_t *a, const fs_cred_t *who) {
    *a = (pkgarea_t){.who = who, .top = CARD_VAR, .pages = true};
}

bool pkgarea_home(pkgarea_t *a, const fs_cred_t *who, const char *home) {
    *a = (pkgarea_t){.who = who};
    return snprintf(a->top, sizeof(a->top), "%s", home) < (int)sizeof(a->top);
}

const char *pkgarea_path(const pkgarea_t *a, char out[PKGAREA_PATH], const char *in, const char *rest) {
    const char *top = pkg_path_system(in) ? "" : a->top;        // it is not below the area's top, whoever asks
    if (snprintf(out, PKGAREA_PATH, "%s/%s%s", top, in, rest) >= PKGAREA_PATH)
        out[0] = '\0';
    return out;
}

bool pkgarea_takes(const pkgarea_t *a, const char *path) {
    return a->pages || path[0] == 'a' || path[0] == 'b' || path[0] == 't';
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

// Beside a missing one: too long, no file, or not to be read, as somebody put it there by hand.
bool pkgarea_none(fs_err_t err) {
    return missing(err) || err == FS_NOTDIR || err == FS_ISDIR || err == FS_INVAL || err == FS_ACCES;
}

char *pkgarea_pkg(const pkgarea_t *a, const char *name, size_t *len, pkg_t *p, const char **why, bool *may_pass) {
    char rest[PKG_NAME_MAX + 6], path[PKGAREA_PATH];
    fs_err_t err;
    unsigned line;
    snprintf(rest, sizeof(rest), "%s/PKG", name);
    char *text = pkgarea_read(a->who, pkgarea_path(a, path, "apps/", rest), PKG_TEXT_MAX, len, &err);
    *may_pass = !text && !pkgarea_none(err);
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

// --- one at a time ---------------------------------------------------------------------------------

fs_err_t pkgarea_lock(const pkgarea_t *a, fs_file_t *f, bool make) {
    char path[PKGAREA_PATH];
    fs_err_t err = make ? files_make_dirs(a->who, pkgarea_path(a, path, "apps", ""), true) : FS_OK;
    return err != FS_OK ? err : fs_open(f, a->who, pkgarea_path(a, path, "apps/", ".lock"), FS_O_WRITE | FS_O_CREATE | FS_O_PRIVATE);
}

// --- putting in place ----------------------------------------------------------------------------

enum { LOOK, OLD_OUT, NEW_IN, UNDO, READ, STALE, LIBRARIES, HEADERS, PAGES, SYSTEM_PAGES, TABS, PROGRAMS, WIPE, IDLE };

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
    p->undone = p->found = p->removing = false;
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
    int werr = FS_OK;
    walk_event_t e = walk_next(&p->walk, &p->st, &werr);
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
        // .old goes before .ready does, so one that is alone is a package being removed.
        err = is_there(p, pkgarea_path(p->area, p->at, "apps/", ".old"));
        if (err != FS_OK && !missing(err))
            return failed(p, err);
        p->removing = err == FS_OK;
        p->state = p->removing ? READ : WIPE;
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

// The PKG at apps/<rest> into *text, if there is one that can be used. An error is one that may pass.
static fs_err_t read_pkg(pkgput_t *p, const char *rest, char **text, size_t *len, pkg_t *pkg) {
    fs_err_t err;
    unsigned line;
    *text = pkgarea_read(p->area->who, pkgarea_path(p->area, p->at, "apps/", rest), PKG_TEXT_MAX, len, &err);
    if (*text && pkg_read(*text, *len, pkg, &line)) {
        heap_release(HEAP_FILES, *text);
        *text = NULL;
    }
    return pkgarea_none(err) ? FS_OK : err;
}

// What was replaced or removed, and what is there now. With no old version there is nothing to take away.
static pkgput_result_t read_both(pkgput_t *p) {
    pkg_t *pkg = heap_alloc_in(HEAP_FILES, HEAP_BULK, sizeof(*pkg));
    if (!pkg)
        return failed(p, FS_NOMEM);
    fs_err_t err = read_pkg(p, ".old/PKG", &p->before, &p->before_len, pkg);
    if (p->before) {
        char rest[PKG_NAME_MAX + 6];
        strcpy(p->name, pkg->name);
        snprintf(rest, sizeof(rest), "%s/PKG", p->name);
        err = read_pkg(p, rest, &p->after, &p->after_len, pkg);
    }
    heap_release(HEAP_FILES, pkg);
    if (err != FS_OK)
        return failed(p, err);
    p->file_at = 0;
    p->state = p->before && (p->after || p->removing) ? STALE : p->removing ? WIPE : LIBRARIES;
    return PKGPUT_MORE;
}

static bool lists(const char *text, size_t len, const char *path) {
    pkg_file_t f;
    for (size_t at = 0; pkg_next_file(text, len, &at, &f);)
        if (!strcmp(f.path, path))
            return true;
    return false;
}

static bool waits(const char *path) {       // for who reads it: a program that starts, cc
    return path[0] == 'l' || path[0] == 'i';
}

// The directories of include/ that the header `path` was in, each that is empty now. They are made with a header, and
// are no package's: several can have files there. Also after a stop between the header and them.
static fs_err_t leave_none_empty(pkgput_t *p, const char *path) {
    char dir[PKG_PATH_MAX + 1];
    strcpy(dir, path);
    for (char *cut; (cut = strrchr(dir, '/')) != dir + sizeof("include") - 1;) {     // that one stays, as bin/ does
        *cut = '\0';
        fs_err_t err = fs_remove(p->area->who, pkgarea_path(p->area, p->at, dir, ""));
        if (err == FS_NOTEMPTY || err == FS_BUSY || err == FS_NOTDIR)
            break;
        if (err != FS_OK && !missing(err))
            return err;
    }
    return FS_OK;
}

// A launcher, page, header, library or file for Tab of the old version that the new one hasn't; of a package removed, each.
static pkgput_result_t stale(pkgput_t *p) {
    pkg_file_t f;
    const size_t at = p->file_at;
    if (!pkg_next_file(p->before, p->before_len, &p->file_at, &f)) {
        free_texts(p);
        p->state = p->removing ? WIPE : LIBRARIES;
        return PKGPUT_MORE;
    }
    if (!pkg_path_outside(f.path) || !pkgarea_takes(p->area, f.path) ||
        (p->after && lists(p->after, p->after_len, f.path)))
        return PKGPUT_MORE;
    fs_err_t err = fs_remove(p->area->who, pkgarea_path(p->area, p->at, f.path, ""));
    if (err == FS_BUSY && waits(f.path)) {
        p->file_at = at;
        p->err = err;
        return PKGPUT_BUSY;
    }
    if (f.path[0] == 'i' && (err == FS_OK || missing(err)))
        err = leave_none_empty(p, f.path);
    // A directory somebody put in its place isn't the package's, and would stop every run after this one.
    return err == FS_OK || missing(err) || err == FS_NOTEMPTY || err == FS_ISDIR ? PKGPUT_MORE : failed(p, err);
}

// The next file of .ready/lib, .ready/man, .ready/sys/man, .ready/tab or .ready/bin over its namesake: libraries before the programs that need them.
static pkgput_result_t place(pkgput_t *p, const char *kind) {
    char from[PKGAREA_PATH], name[PKG_PATH_MAX + 1], rest[PKG_PATH_MAX + 16];
    snprintf(rest, sizeof(rest), ".ready/%s", kind);
    fs_err_t err = first_in(p, pkgarea_path(p->area, p->at, "apps/", rest), name, sizeof(name));
    if (err != FS_OK)
        return failed(p, err);
    if (!name[0]) {
        p->state = p->state == LIBRARIES ? HEADERS : p->state == PAGES ? SYSTEM_PAGES : p->state == SYSTEM_PAGES ? TABS : p->state == TABS ? PROGRAMS : WIPE;
        return PKGPUT_MORE;
    }
    snprintf(rest, sizeof(rest), ".ready/%s%s", kind, name);
    pkgarea_path(p->area, from, "apps/", rest);
    pkgarea_path(p->area, p->at, kind, name);
    if (p->state == TABS || p->state == SYSTEM_PAGES)   // made with the first one: most homes need none, and a new card has no /sys/man
        err = files_make_dirs(p->area->who, p->at, false);
    if (err == FS_OK)
        err = p->state == PROGRAMS ? pkg_put_program(p->area->who, from, p->at)
                                   : fs_rename(p->area->who, from, p->at, FS_RENAME_REPLACE);
    if (err == FS_BUSY && p->state == LIBRARIES) {
        p->err = err;
        return PKGPUT_BUSY;
    }
    return err == FS_OK ? PKGPUT_MORE : failed(p, err);
}

// The same for the next header, which may lie deeper: the directories in .ready/include are gone through by their first entry,
// and go once they are empty, so the card says how far it is.
static pkgput_result_t place_header(pkgput_t *p) {
    char rest[PKG_PATH_MAX + 1] = "include", from[PKGAREA_PATH], in[PKG_PATH_MAX + 16];
    for (;;) {
        char name[PKG_PATH_MAX + 1];
        snprintf(in, sizeof(in), ".ready/%s", rest);
        pkgarea_path(p->area, from, "apps/", in);
        fs_err_t err = fs_stat(p->area->who, from, &p->st);
        if (missing(err) && !strcmp(rest, "include")) {
            p->state = PAGES;
            return PKGPUT_MORE;
        }
        if (err == FS_OK && p->st.kind != FS_KIND_DIR)
            break;
        if (err == FS_OK)
            err = first_in(p, from, name, sizeof(name));
        if (err == FS_OK && !name[0])
            err = fs_remove(p->area->who, from);
        else if (err == FS_OK && snprintf(in, sizeof(in), "%s/%s", rest, name) < (int)sizeof(rest)) {
            strcpy(rest, in);
            continue;
        } else if (err == FS_OK)
            err = FS_INVAL;
        strcpy(p->at, from);
        return err == FS_OK ? PKGPUT_MORE : failed(p, err);
    }
    pkgarea_path(p->area, p->at, rest, "");
    fs_err_t err = files_make_dirs(p->area->who, p->at, false);
    if (err == FS_OK)
        err = fs_rename(p->area->who, from, p->at, FS_RENAME_REPLACE);
    if (err == FS_BUSY) {
        p->err = err;
        return PKGPUT_BUSY;
    }
    return err == FS_OK ? PKGPUT_MORE : failed(p, err);
}

static pkgput_result_t wipe(pkgput_t *p) {
    fs_err_t err;
    if (wipe_step(p, &err)) {
        if (p->undone) {
            pkgarea_path(p->area, p->at, "apps/", p->name);
            return failed(p, p->err);
        }
        if (++p->wipe == (p->all ? 4u : p->removing ? 1u : 2u)) {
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

pkgput_result_t pkgput_give_up(pkgput_t *p) {
    return failed(p, p->err);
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
    case LIBRARIES:
        return place(p, "lib/");
    case HEADERS:
        return place_header(p);
    case PAGES:
        return place(p, "man/");
    case SYSTEM_PAGES:
        return place(p, PKG_SYSTEM_MAN);
    case TABS:
        return place(p, "tab/");
    case PROGRAMS:
        return place(p, "bin/");
    case WIPE:
        return wipe(p);
    default:
        return PKGPUT_DONE;
    }
}
