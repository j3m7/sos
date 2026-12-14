// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See stage.h. docs/design/fs-layout.md §4.

#include "files/stage.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "core/cardpaths.h"
#include "core/heaptag.h"
#include "files/holds.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "fs/fs_fresult.h"

// The sweep's work per directory and mount is bounded, so a directory full of leftovers (/var/tmp
// is writable from SSH) can't hold a mount near the watchdog; the rest waits for the next mount.
// It reads each directory once in full, then settles at most SETS_MAX sets (a rename and up to
// three deletes each) and removes at most STRAYS_MAX other files (each found by a scan that
// stops at the first one).
#define SETS_MAX    32
#define STRAYS_MAX  16
// Directory entries read per directory and pass (#555): about 1 ms a directory sector (#357), so
// a flooded directory can't hold a mount near the watchdog. A directory with more is only
// cleared of strays that mount (its sets may lie past the cap: settling half a set is unsafe).
#define ENTRIES_MAX 512

// <n>: a counter, checked against what's there. The one state stage.c keeps of its own (ext4.md
// §4.6 rule 7 puts the rest in the caller's stage_t): it is shared by design, since a name has
// to differ from every other stage's, whoever's, and a counter that started again with each
// stage_t would try, and stat, the names of every stage still open first. It is only a hint:
// a name is taken only after the layer says none of its three files is there, and .new is opened
// only if new (FS_O_EXCL), so two stages that ever read the same value (two cores, later) can't
// share a set: the second's open says FS_EXIST and it tries the next name.
static unsigned next_name;

// Is `path` `dir` or below it (case-insensitively, as FatFs compares ASCII)?
static bool under(const char *path, const char *dir) {
    size_t n = strlen(dir);
    return !strncasecmp(path, dir, n) && (path[n] == '/' || path[n] == '\0');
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
                                                  uint8_t *kind) {
    fs_stat_t st;
    fs_err_t err = fs_stat(who, path, &st);
    *kind = err == FS_OK ? st.kind : FS_KIND_OTHER;
    return err;
}

// Make `dir` and its parents as `who`; one that exists is fine, a file in the way isn't
// (FR_EXIST, its path in `where` if that isn't NULL: #555, F068). The layer refuses a protected
// directory to a cred that may not change it (FS_ACCES) before it looks, so a refusal is taken as
// "there already" when the directory is, as FatFs's FR_EXIST was before the layer checked
// (files_make_dirs() does the same).
// `dir` is a staging directory or one of the layout's, so STAGE_WHERE_MAX holds it: the frame
// stays small under kind_at()'s.
static FRESULT make_dirs(const fs_cred_t *who, const char *dir, char *where, size_t cap) {
    char p[STAGE_WHERE_MAX];
    size_t len = strlen(dir);
    if (len >= sizeof(p))
        return FR_INVALID_NAME;
    for (size_t i = 1; i <= len; i++) {
        if (dir[i] != '/' && dir[i] != '\0')
            continue;
        memcpy(p, dir, i);
        p[i] = '\0';
        fs_err_t err = fs_mkdir(who, p);
        FRESULT fr = FR_OK;
        if (err == FS_EXIST || err == FS_ACCES) {
            uint8_t kind;
            fs_err_t found = kind_at(who, p, &kind);
            if (found == FS_OK && kind != FS_KIND_DIR)
                fr = FR_EXIST;          // a file where the directory goes
            else if (err == FS_ACCES && found != FS_OK)
                fr = fs_name_to_fresult(err);
        } else if (err != FS_OK) {
            fr = fs_name_to_fresult(err);
        }
        if (fr != FR_OK) {
            if (where && cap)
                snprintf(where, cap, "%s", p);
            return fr;
        }
    }
    return FR_OK;
}

// Removed, or not there: a file that's gone.
static bool unlinked(const fs_cred_t *who, const char *path) {
    fs_err_t err = fs_remove(who, path);
    return err == FS_OK || err == FS_NOENT;
}

static void set_path(char *out, size_t cap, const char *tmp, const char *name, const char *ext) {
    snprintf(out, cap, "%s/%s%s", tmp, name, ext);
}

static bool exists(const fs_cred_t *who, const char *path) {
    uint8_t kind;
    return kind_at(who, path, &kind) == FS_OK;
}

// The card changed since stage_open(): unmounted, or mounted again (#446).
static bool card_changed(const stage_t *s) {
    fs_card_t now = fs_card_id();           // 0: none mounted
    return !now || now != s->card;
}

// Close .new if it is open, and give back the files hold taken when it opened (#849). Once only:
// `open` goes false. On a changed card the layer says the old handle is stale (FS_STALE, which
// is FR_INVALID_OBJECT, as FatFs refused the old FIL) and files_release() of the old card's hold
// changes nothing (files/holds.h).
static FRESULT close_new(stage_t *s) {
    if (!s->open)
        return FR_INVALID_OBJECT;
    FRESULT fr = fs_to_fresult(fs_close(&s->f));
    s->open = false;
    files_release(s->hold);
    return fr;
}

FRESULT stage_open(stage_t *s, const fs_cred_t *who, const char *target) {
    memset(s, 0, sizeof(*s));
    s->who = *who;
    s->card = fs_card_id();
    const char *tmp = stage_dir_for(target);
    if (!tmp || strlen(target) >= sizeof(s->target))
        return FR_INVALID_NAME;
    snprintf(s->tmp, sizeof(s->tmp), "%s", tmp);
    snprintf(s->target, sizeof(s->target), "%s", target);
    FRESULT fr = make_dirs(&s->who, s->tmp, NULL, 0);
    if (fr != FR_OK)
        return fr;
    char p[48];
    for (int tries = 0; tries < 64; tries++) {
        snprintf(s->name, sizeof(s->name), "%08x", ++next_name);
        bool taken = false;
        static const char *const ext[] = {".new", ".dst", ".old"};
        for (int e = 0; e < 3 && !taken; e++) {
            set_path(p, sizeof(p), s->tmp, s->name, ext[e]);
            taken = exists(&s->who, p);
        }
        if (taken)
            continue;
        set_path(p, sizeof(p), s->tmp, s->name, ".new");
        fs_err_t err = fs_open(&s->f, &s->who, p, FS_O_WRITE | FS_O_CREATE | FS_O_EXCL);
        if (err == FS_EXIST)
            continue;                   // made since the look (next_name above)
        if (err == FS_OK) {
            s->open = true;
            s->hold = files_hold();
        }
        return fs_name_to_fresult(err);
    }
    return FR_EXIST;
}

void stage_new_path(const stage_t *s, char *out, size_t cap) {
    set_path(out, cap, s->tmp, s->name, ".new");
}

FRESULT stage_close(stage_t *s) {
    if (s->closed)
        return FR_OK;
    FRESULT fr = close_new(s);
    if (card_changed(s))
        return FR_INVALID_OBJECT;           // .new's name is another card's now: left alone
    if (fr != FR_OK) {
        char p[48];
        set_path(p, sizeof(p), s->tmp, s->name, ".new");
        fs_remove(&s->who, p);
        return fr;
    }
    s->closed = true;
    return FR_OK;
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

static FRESULT commit(stage_t *s, bool may_replace) {
    char pnew[48], pdst[48], pold[48];
    set_path(pnew, sizeof(pnew), s->tmp, s->name, ".new");
    set_path(pdst, sizeof(pdst), s->tmp, s->name, ".dst");
    set_path(pold, sizeof(pold), s->tmp, s->name, ".old");
    if (card_changed(s)) {
        close_new(s);                       // the hold goes, whatever the caller does next
        return FR_INVALID_OBJECT;           // no step on another card's names
    }
    FRESULT fr = stage_close(s);                                      // 1: .new complete
    if (fr != FR_OK)
        return fr;
    s->closed = false;
    const fs_cred_t *who = &s->who;
    uint8_t at;
    fr = fs_to_fresult(kind_at(who, s->target, &at));
    bool replace = fr == FR_OK;
    if (replace && (at == FS_KIND_DIR || !may_replace))
        fr = FR_EXIST;                  // a directory in the way, or a file not to be replaced
    else if (fr == FR_NO_FILE)
        fr = FR_OK;
    // .new is closed: its handle writes the record (one handle in this frame, not two). A
    // short write is FS_NOSPC, the card full (FILES_FULL); the name's own failures are a name
    // call's (fs_name_to_fresult()).
    if (fr == FR_OK && (fr = fs_name_to_fresult(fs_open(&s->f, who, pdst, FS_O_WRITE |
                                                        FS_O_CREATE | FS_O_EXCL))) == FR_OK) {  // 2
        const char *kind = replace ? "replace\n" : "new\n";
        size_t put;
        fs_err_t err = fs_write(&s->f, kind, strlen(kind), &put);
        if (err == FS_OK)
            err = fs_write(&s->f, s->target, strlen(s->target), &put);
        if (err == FS_OK)
            err = fs_write(&s->f, "\n", 1, &put);
        fs_err_t cerr = fs_close(&s->f);
        fr = fs_to_fresult(err != FS_OK ? err : cerr);
    }
    if (fr == FR_OK && replace)
        fr = fs_name_to_fresult(fs_rename(who, s->target, pold, 0));  // 3
    if (fr != FR_OK) {
        fs_remove(who, pnew);
        fs_remove(who, pdst);
        return fr;
    }
    fr = fs_name_to_fresult(fs_rename(who, pnew, s->target, 0));      // 4
    if (fr != FR_OK) {
        if (replace && fs_rename(who, pold, s->target, 0) != FS_OK)
            return fr;                  // the old file is in .old, named by .dst: the sweep
        fs_remove(who, pnew);
        fs_remove(who, pdst);
        return fr;
    }
    // 5: the record goes only once the old file has (#555, F081): a .old the unlink left still
    // has its record, so the sweep knows whose it is.
    if (!replace || unlinked(who, pold))
        fs_remove(who, pdst);
    return FR_OK;
}

FRESULT stage_commit(stage_t *s) {
    return commit(s, true);
}

FRESULT stage_commit_new(stage_t *s) {
    return commit(s, false);
}

FRESULT stage_make_layout(const fs_cred_t *who, char *where, size_t cap) {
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
        FRESULT fr = make_dirs(who, dirs[i], where, cap);
        if (fr != FR_OK) {
            if (where && cap && !where[0])
                snprintf(where, cap, "%s", dirs[i]);
            return fr;
        }
    }
    return FR_OK;
}

// --- the sweep ------------------------------------------------------------------------------

typedef struct {
    char name[12];
    bool has_new, has_dst, has_old;
} set_t;

// The sweep's memory, on the heap for the length of a sweep: mount can run from any shell's
// command, deep in its stack, so the sweep keeps its frames small (the directory handle too).
typedef struct {
    fs_cred_t who;                      // the sweep's: every name it changes, as this
    set_t sets[SETS_MAX];
    bool kept[SETS_MAX];
    fs_file_t f;
    fs_dir_t d;
    fs_stat_t st;
    char buf[STAGE_PATH_MAX + 16];      // a .dst's bytes
    char norm[STAGE_PATH_MAX];
    char target[STAGE_PATH_MAX];
    char path[STAGE_PATH_MAX + 32];
} sweep_t;

static void say(stage_say_fn fn, void *arg, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
static void say(stage_say_fn fn, void *arg, const char *fmt, ...) {
    if (!fn)
        return;
    char line[STAGE_PATH_MAX + 96];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    fn(line, arg);
}

typedef enum { RECORD_OK, RECORD_EMPTY, RECORD_BAD } record_t;

// The record in .dst: whether the target existed, and its path, checked: absolute, resolving to
// itself (no "..", no "."), in the tree `tmp` stages for, and not in a staging directory.
// RECORD_EMPTY: a .dst of no bytes, a cut inside step 2 (FatFs writes a file's data before the
// size in its entry, so a record with a size is whole).
static record_t read_record(sweep_t *w, const char *pdst, const char *tmp, bool *replace) {
    char *buf = w->buf;
    size_t got = 0;
    if (fs_open(&w->f, &w->who, pdst, FS_O_READ) != FS_OK)
        return RECORD_BAD;
    fs_err_t err = fs_read(&w->f, buf, sizeof(w->buf) - 1, &got);
    fs_close(&w->f);
    if (err != FS_OK)
        return RECORD_BAD;
    if (!got)
        return RECORD_EMPTY;
    buf[got] = '\0';
    char *nl = strchr(buf, '\n');
    if (!nl)
        return RECORD_BAD;
    *nl = '\0';
    if (!strcmp(buf, "replace"))
        *replace = true;
    else if (!strcmp(buf, "new"))
        *replace = false;
    else
        return RECORD_BAD;
    char *path = nl + 1;
    char *end = strchr(path, '\n');
    if (!end || end[1] != '\0')
        return RECORD_BAD;
    *end = '\0';
    if (path[0] != '/' || !path_resolve("/", path, w->norm, sizeof(w->norm)) ||
        strcmp(w->norm, path) || strlen(path) >= sizeof(w->target))
        return RECORD_BAD;
    const char *want = stage_dir_for(path);
    if (!want || strcmp(want, tmp))
        return RECORD_BAD;
    snprintf(w->target, sizeof(w->target), "%s", path);
    return RECORD_OK;
}

// Settle one set (fs-layout.md §4's table). True if it was left in place.
static bool settle(sweep_t *w, const char *tmp, const set_t *s, stage_say_fn fn, void *arg) {
    char pnew[48], pdst[48], pold[48];
    const fs_cred_t *who = &w->who;
    const char *target = w->target;
    set_path(pnew, sizeof(pnew), tmp, s->name, ".new");
    set_path(pdst, sizeof(pdst), tmp, s->name, ".dst");
    set_path(pold, sizeof(pold), tmp, s->name, ".old");
    if (!s->has_dst) {
        if (s->has_old) {               // .old with no record: whose it was isn't known
            say(fn, arg, "staging: %s/%s.old: no record of its file; left (look at it on the "
                         "console)", tmp, s->name);
            return true;
        }
        fs_remove(who, pnew);           // never complete: the target is untouched
        return false;
    }
    bool replace = false;
    record_t rec = read_record(w, pdst, tmp, &replace);
    if (rec == RECORD_EMPTY && !s->has_old) {
        // Cut inside step 2: nothing was moved yet, the target is as it was.
        fs_remove(who, pnew);
        fs_remove(who, pdst);
        return false;
    }
    if (rec != RECORD_OK) {
        say(fn, arg, "staging: %s/%s: target outside its tree, ignored", tmp, s->name);
        return true;
    }
    bool here = exists(who, target);
    if (s->has_new && here) {
        if (replace && !s->has_old) {   // cut after step 2: the replace never started
            fs_remove(who, pnew);
            fs_remove(who, pdst);
            say(fn, arg, "staging: %s: replace undone, %s kept", s->name, target);
            return false;
        }
        // A cut inside step 3 or 4: two directory entries may share clusters (#357), and
        // deleting either would free the other's data.
        say(fn, arg, "staging: %s/%s needs sd check fix (%s)", tmp, s->name, target);
        return true;
    }
    if (s->has_new) {                   // target missing: finish step 4, then step 5
        if (fs_rename(who, pnew, target, 0) != FS_OK) {
            say(fn, arg, "staging: %s/%s: couldn't finish %s; left", tmp, s->name, target);
            return true;
        }
        if (unlinked(who, pold))
            fs_remove(who, pdst);
        say(fn, arg, "staging: %s: finished the replace of %s", s->name, target);
        return false;
    }
    if (s->has_old && !here) {          // .new vanished (damage): the old file goes back
        if (fs_rename(who, pold, target, 0) != FS_OK) {
            say(fn, arg, "staging: %s/%s: couldn't put back %s; left", tmp, s->name, target);
            return true;
        }
        fs_remove(who, pdst);
        say(fn, arg, "staging: %s: the new %s was lost; the old one put back", s->name, target);
        return false;
    }
    if (!here)
        say(fn, arg, "staging: %s: %s is missing and nothing staged is left", s->name, target);
    if (unlinked(who, pold))                 // cut in step 5: the new file is in place
        fs_remove(who, pdst);
    return false;
}

static set_t *set_of(set_t *sets, unsigned *n, const char *name) {
    for (unsigned i = 0; i < *n; i++)
        if (!strcasecmp(sets[i].name, name))
            return &sets[i];
    if (*n == SETS_MAX)
        return NULL;
    set_t *s = &sets[(*n)++];
    memset(s, 0, sizeof(*s));
    snprintf(s->name, sizeof(s->name), "%s", name);
    return s;
}

// A staged file's name: <8 characters>.new, .dst or .old.
static bool set_file(const char *name) {
    const char *dot = strrchr(name, '.');
    return dot && dot - name == 8 && strlen(dot) == 4 &&
           (!strcasecmp(dot, ".new") || !strcasecmp(dot, ".dst") || !strcasecmp(dot, ".old"));
}

// The first file in `dir` that isn't a staged file, or false if none (or the directory can't be
// read). A staged file is never a stray (#555, F079): one of a set past SETS_MAX, or not settled
// this time, may be the only copy of its target (a .old) or share its clusters (a .new).
static bool next_stray(sweep_t *w, const char *dir) {
    fs_stat_t *st = &w->st;
    bool found = false;
    if (fs_opendir(&w->d, &w->who, dir) != FS_OK)
        return false;
    for (unsigned read = 0; !found && read < ENTRIES_MAX; read++) {
        if (fs_readdir(&w->d, st) != FS_OK || !st->name[0])
            break;                      // the end, or an error: nothing more removed this time
        if (st->kind == FS_KIND_DIR || set_file(st->name))
            continue;
        snprintf(w->path, sizeof(w->path), "%s/%s", dir, st->name);
        found = true;
    }
    fs_closedir(&w->d);
    return found;
}

static unsigned sweep_dir(sweep_t *w, const char *tmp, stage_say_fn fn, void *arg) {
    set_t *sets = w->sets;
    unsigned n = 0, left = 0;
    fs_stat_t *st = &w->st;
    if (fs_opendir(&w->d, &w->who, tmp) != FS_OK)
        return 0;
    // Read first, then act: changing a directory while reading it isn't safe in FatFs.
    fs_err_t err = FS_OK;
    unsigned read = 0;
    for (; read < ENTRIES_MAX; read++) {
        if ((err = fs_readdir(&w->d, st)) != FS_OK || !st->name[0])
            break;
        if (st->kind == FS_KIND_DIR || !set_file(st->name))
            continue;
        const char *dot = strrchr(st->name, '.');
        bool is_new = !strcasecmp(dot, ".new"), is_dst = !strcasecmp(dot, ".dst");
        char name[12];
        memcpy(name, st->name, 8);
        name[8] = '\0';
        set_t *s = set_of(sets, &n, name);
        if (!s)
            continue;                   // more than SETS_MAX: the next mount gets the rest
        if (is_new)
            s->has_new = true;
        else if (is_dst)
            s->has_dst = true;
        else
            s->has_old = true;
    }
    fs_closedir(&w->d);
    // A directory that can't be read whole is left as it is (#555, F080): a set seen without its
    // .old would be taken for "the replace never started" and its files deleted.
    if (err != FS_OK) {
        say(fn, arg, "staging: %s can't be read; left for the next mount", tmp);
        return 0;
    }
    if (read == ENTRIES_MAX) {          // more than a pass reads: sets maybe cut, none settled
        say(fn, arg, "staging: %s holds more than %u entries; only other files removed this "
                     "mount", tmp, ENTRIES_MAX);
        n = 0;
    }
    for (unsigned i = 0; i < n; i++) {
        w->kept[i] = settle(w, tmp, &sets[i], fn, arg);
        left += w->kept[i];
    }
    // Anything else in a staging directory is removed, a file at a time.
    for (int done = 0; done < STRAYS_MAX && next_stray(w, tmp); done++)
        if (fs_remove(&w->who, w->path) != FS_OK)
            break;
    return left;
}

unsigned stage_sweep(const fs_cred_t *who, stage_say_fn fn, void *arg) {
    // DMA target: embeds a FIL in its file handle (psram.md §3.2)
    sweep_t *w = heap_alloc_in(HEAP_FILES, HEAP_INTERNAL, sizeof(*w));
    if (!w) {
        if (fn)
            fn("staging: out of memory; the sweep waits for the next mount", arg);
        return 0;
    }
    w->who = *who;
    unsigned left = sweep_dir(w, CARD_SYS_TMP, fn, arg) + sweep_dir(w, CARD_CONF_TMP, fn, arg) +
                    sweep_dir(w, CARD_VAR_TMP, fn, arg);
    heap_release(HEAP_FILES, w);
    return left;
}
