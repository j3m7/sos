// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See stage.h. docs/design/fs-layout.md §4.

#include "files/stage.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "core/cardpaths.h"
#include "core/heaptag.h"
#include "files/holds.h"
#include "files/sdcard.h"

// The sweep's work per directory and mount is bounded, so a directory full of leftovers (/var/tmp
// is writable from SSH) can't hold a mount near the watchdog; the rest waits for the next mount.
// It removes at most REMOVE_MAX files, each found by a scan that stops at the first one and
// reads at most ENTRIES_MAX entries (#555).
#define REMOVE_MAX  16
#define ENTRIES_MAX 512

// <n>: a counter. The one state stage.c keeps of its own (ext4.md §4.6 rule 7 puts the rest in
// the caller's stage_t): it is shared by design, since a name has to differ from every other
// stage's, whoever's, and a counter that started again with each stage_t would try the names of
// every stage still open first. It is only a hint: .new is opened only if new (FS_O_EXCL), so
// two stages that ever read the same value (two cores, later) can't share a name: the second's
// open says FS_EXIST and it tries the next one.
static unsigned next_name;

// Is `path` `dir` or below it (by its bytes, as the card compares names)?
static bool under(const char *path, const char *dir) {
    size_t n = strlen(dir);
    return !strncmp(path, dir, n) && (path[n] == '/' || path[n] == '\0');
}

const char *stage_dir_for(const char *target) {
    if (under(target, CARD_SYS_TMP) || under(target, CARD_CONF_TMP) || under(target, CARD_VAR_TMP))
        return NULL;                    // never a staged file's target
    if (under(target, CARD_SYS) && strlen(target) > strlen(CARD_SYS))
        return CARD_SYS_TMP;
    if (under(target, CARD_CONF) && strlen(target) > strlen(CARD_CONF))
        return CARD_CONF_TMP;
    if ((under(target, CARD_MAIL) && strlen(target) > strlen(CARD_MAIL)) ||
        (under(target, CARD_LUA) && strlen(target) > strlen(CARD_LUA)))
        return CARD_VAR_TMP;
    return NULL;
}

// What is at `path`: FS_OK and its kind, or why not. The fs_stat_t (288 bytes) is this frame's
// alone, not its callers', which go on to deeper calls (a rename, an open) after it.
static __attribute__((noinline)) fs_err_t kind_at(const fs_cred_t *who, const char *path,
                                                  uint8_t *kind, uint16_t *mode) {
    fs_stat_t st;
    fs_err_t err = fs_stat(who, path, &st);
    *kind = err == FS_OK ? st.kind : FS_KIND_OTHER;
    if (mode)
        *mode = err == FS_OK ? st.mode : 0;
    return err;
}

// Make `dir` and its parents as `who`; one that exists is fine, a file in the way isn't
// (FS_EXIST, its path in `where` if that isn't NULL: #555, F068). The layer refuses a protected
// directory to a cred that may not change it (FS_ACCES) before it looks, so a refusal is taken as
// "there already" when the directory is, as FatFs's FR_EXIST was before the layer checked
// (files_make_dirs() does the same).
// `dir` is a staging directory or one of the layout's, so STAGE_WHERE_MAX holds it: the frame
// stays small under kind_at()'s.
static fs_err_t make_dirs(const fs_cred_t *who, const char *dir, char *where, size_t cap) {
    char p[STAGE_WHERE_MAX];
    size_t len = strlen(dir);
    if (len >= sizeof(p))
        return FS_INVAL;
    for (size_t i = 1; i <= len; i++) {
        if (dir[i] != '/' && dir[i] != '\0')
            continue;
        memcpy(p, dir, i);
        p[i] = '\0';
        fs_err_t err = fs_mkdir(who, p);
        fs_err_t r = FS_OK;
        if (err == FS_EXIST || err == FS_ACCES) {
            uint8_t kind;
            fs_err_t found = kind_at(who, p, &kind, NULL);
            if (found == FS_OK && kind != FS_KIND_DIR)
                r = FS_EXIST;          // a file where the directory goes
            else if (err == FS_ACCES && found != FS_OK)
                r = err;
        } else if (err != FS_OK) {
            r = err;
        }
        if (r != FS_OK) {
            if (where && cap)
                snprintf(where, cap, "%s", p);
            return r;
        }
    }
    return FS_OK;
}

static void set_path(char *out, size_t cap, const char *tmp, const char *name, const char *ext) {
    snprintf(out, cap, "%s/%s%s", tmp, name, ext);
}

// The card changed since stage_open(): unmounted, or mounted again (#446).
static bool card_changed(const stage_t *s) {
    fs_card_t now = fs_card_id();           // 0: none mounted
    return !now || now != s->card;
}

// Close .new if it is open, and give back the files hold taken when it opened (#849). Once only:
// `open` goes false. On a changed card the layer says the old handle is stale (FS_STALE) and
// files_release() of the old card's hold changes nothing (files/holds.h).
static fs_err_t close_new(stage_t *s) {
    if (!s->open)
        return FS_STALE;
    fs_err_t r = fs_close(&s->f);
    s->open = false;
    files_release(s->hold);
    return r;
}

fs_err_t stage_open(stage_t *s, const fs_cred_t *who, const char *target) {
    memset(s, 0, sizeof(*s));
    s->who = *who;
    s->card = fs_card_id();
    const char *tmp = stage_dir_for(target);
    if (!tmp || strlen(target) >= sizeof(s->target))
        return FS_INVAL;
    snprintf(s->tmp, sizeof(s->tmp), "%s", tmp);
    snprintf(s->target, sizeof(s->target), "%s", target);
    fs_err_t r = make_dirs(&s->who, s->tmp, NULL, 0);
    if (r != FS_OK)
        return r;
    char p[48];
    for (int tries = 0; tries < 64; tries++) {
        snprintf(s->name, sizeof(s->name), "%08x", ++next_name);
        set_path(p, sizeof(p), s->tmp, s->name, ".new");
        // Private while it is written; its mode comes at the commit (permissions.md §5).
        fs_err_t err = fs_open(&s->f, &s->who, p,
                               FS_O_WRITE | FS_O_CREATE | FS_O_EXCL | FS_O_PRIVATE);
        if (err == FS_EXIST)
            continue;                   // taken (next_name above): the next one
        if (err == FS_OK) {
            s->open = true;
            s->hold = files_hold();
        }
        return err;
    }
    return FS_EXIST;
}

void stage_new_path(const stage_t *s, char *out, size_t cap) {
    set_path(out, cap, s->tmp, s->name, ".new");
}

fs_err_t stage_close(stage_t *s) {
    if (s->closed)
        return FS_OK;
    fs_err_t r = close_new(s);
    if (card_changed(s))
        return FS_STALE;                    // .new's name is another card's now: left alone
    if (r != FS_OK) {
        char p[48];
        set_path(p, sizeof(p), s->tmp, s->name, ".new");
        fs_remove(&s->who, p);
        return r;
    }
    s->closed = true;
    return FS_OK;
}

void stage_abort(stage_t *s) {
    char p[48];
    close_new(s);
    s->closed = false;
    if (card_changed(s))
        return;                             // .new's name is another card's now: left alone
    set_path(p, sizeof(p), s->tmp, s->name, ".new");
    fs_remove(&s->who, p);
}

// .new onto the target by one rename: with FS_RENAME_REPLACE when the target is there, which
// moves the old file out to the backend's removal directory in the same transaction (ext4.md
// §5.2, patch 3), so a cut leaves the old file or the new one at the target; the backend removes
// the old file after, or at the next mount. Without a target a plain rename, which can't take a
// file made since the look: FS_EXIST.
static fs_err_t commit(stage_t *s, bool may_replace) {
    char pnew[48];
    set_path(pnew, sizeof(pnew), s->tmp, s->name, ".new");
    if (card_changed(s)) {
        close_new(s);                       // the hold goes, whatever the caller does next
        return FS_STALE;                    // no step on another card's names
    }
    fs_err_t r = stage_close(s);            // .new complete
    if (r != FS_OK)
        return r;
    s->closed = false;
    const fs_cred_t *who = &s->who;
    uint8_t at;
    uint16_t mode;
    r = kind_at(who, s->target, &at, &mode);
    bool replace = r == FS_OK;
    if (replace && (at == FS_KIND_DIR || !may_replace))
        r = FS_EXIST;                  // a directory in the way, or a file not to be replaced
    else if (r == FS_NOENT)
        r = FS_OK;
    // The mode of the file it replaces, or a new file's; failing, it stays private.
    unsigned want = replace ? mode & 0777u : FS_MODE_FILE;
    if (r == FS_OK && want != FS_MODE_FILE_PRIVATE)
        fs_set_mode(who, pnew, want);
    if (r == FS_OK)
        r = fs_rename(who, pnew, s->target, replace ? FS_RENAME_REPLACE : 0);
    if (r != FS_OK)
        fs_remove(who, pnew);
    return r;
}

fs_err_t stage_commit(stage_t *s) {
    return commit(s, true);
}

fs_err_t stage_commit_new(stage_t *s) {
    return commit(s, false);
}

fs_err_t stage_make_layout(const fs_cred_t *who, char *where, size_t cap) {
    if (where && cap)
        where[0] = '\0';
    static const char *const dirs[] = {
        CARD_LOG_DIR, CARD_MAN_DIR, CARD_TZ_DIR, CARD_SYS_TMP,
        CARD_TLS_DIR, CARD_MAIL_ACCOUNTS, CARD_CONF_TMP,
        CARD_MAIL_STATE, CARD_LUA_LIB, CARD_INBOX, CARD_VAR_TMP,
    };
#define FITS(d) _Static_assert(sizeof(d) <= STAGE_WHERE_MAX, d " is longer than STAGE_WHERE_MAX")
    FITS(CARD_LOG_DIR); FITS(CARD_MAN_DIR); FITS(CARD_TZ_DIR); FITS(CARD_SYS_TMP);
    FITS(CARD_TLS_DIR); FITS(CARD_MAIL_ACCOUNTS); FITS(CARD_CONF_TMP);
    FITS(CARD_MAIL_STATE); FITS(CARD_LUA_LIB); FITS(CARD_INBOX); FITS(CARD_VAR_TMP);
#undef FITS
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        fs_err_t r = make_dirs(who, dirs[i], where, cap);
        if (r != FS_OK) {
            if (where && cap && !where[0])
                snprintf(where, cap, "%s", dirs[i]);
            return r;
        }
    }
    return FS_OK;
}

// --- the sweep ------------------------------------------------------------------------------

// The sweep's memory, on the heap for the length of a sweep: mount can run from any shell's
// command, deep in its stack, so the sweep keeps its frames small (the directory handle too).
typedef struct {
    fs_cred_t who;                      // the sweep's: every name it removes, as this
    fs_dir_t d;
    fs_stat_t st;
    char path[STAGE_PATH_MAX + 32];
} sweep_t;

static void say(stage_say_fn fn, void *arg, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
static void say(stage_say_fn fn, void *arg, const char *fmt, ...) {
    if (!fn)
        return;
    char line[96];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    fn(line, arg);
}

// The first file in `dir`, its path into w->path: FS_OK and true; FS_OK and false if there is
// none in the first ENTRIES_MAX entries, or the directory can't be opened (none: nothing to
// sweep); or the error a read met. Directories are left: nothing of a stage's is one.
static fs_err_t next_file(sweep_t *w, const char *dir, unsigned skip, bool *found) {
    fs_stat_t *st = &w->st;
    *found = false;
    if (fs_opendir(&w->d, &w->who, dir) != FS_OK)
        return FS_OK;
    fs_err_t err = FS_OK;
    for (unsigned read = 0; !*found && read < ENTRIES_MAX; read++) {
        if ((err = fs_readdir(&w->d, st)) != FS_OK || !st->name[0])
            break;
        if (st->kind == FS_KIND_DIR)
            continue;
        if (skip) {                     // a file the sweep couldn't remove this mount
            skip--;
            continue;
        }
        snprintf(w->path, sizeof(w->path), "%s/%s", dir, st->name);
        *found = true;
    }
    fs_closedir(&w->d);
    return err;
}

// Empty one staging directory, a file at a time: what it holds is a stage's .new that a reset
// cut short, or what an image from before the replace by one rename left (a .new, a .dst
// record, a .old), or anything else put there. Nothing in it is acted on: a commit is one
// rename, so the target already holds the old file or the new one.
//
// A file it may not remove (a refusal other than the card's own failure) is passed over and the
// next one tried, so it doesn't hold the rest back at every mount; a failing card (FS_IO, FS_ROFS)
// ends the directory for this mount. REMOVE_MAX tries a directory, removed or not.
static unsigned sweep_dir(sweep_t *w, const char *dir, stage_say_fn fn, void *arg) {
    unsigned removed = 0, skipped = 0;
    for (unsigned tries = 0; tries < REMOVE_MAX; tries++) {
        bool found;
        fs_err_t err = next_file(w, dir, skipped, &found);
        if (err != FS_OK)
            say(fn, arg, "staging: %s can't be read; left for the next mount", dir);
        if (err != FS_OK || !found)
            break;
        err = fs_remove(&w->who, w->path);
        if (err == FS_OK)
            removed++;
        else if (err == FS_IO || err == FS_ROFS)
            break;
        else
            skipped++;
    }
    return removed;
}

unsigned stage_sweep(const fs_cred_t *who, stage_say_fn fn, void *arg) {
    // Small (624 B): stays in SRAM, not worth the pool (psram.md §5)
    sweep_t *w = heap_alloc_in(HEAP_FILES, HEAP_FAST, sizeof(*w));
    if (!w) {
        if (fn)
            fn("staging: out of memory; the sweep waits for the next mount", arg);
        return 0;
    }
    w->who = *who;
    unsigned removed = sweep_dir(w, CARD_SYS_TMP, fn, arg) + sweep_dir(w, CARD_CONF_TMP, fn, arg) +
                       sweep_dir(w, CARD_VAR_TMP, fn, arg);
    heap_release(HEAP_FILES, w);
    return removed;
}
