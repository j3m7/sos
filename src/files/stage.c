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

static unsigned next_name;              // <n>: a counter, checked against what's there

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

// Make `dir` and its parents; one that exists is fine, a file in the way isn't (FR_EXIST, its
// path in *where: #555, F068).
static const char *layout_bad;
static char layout_bad_path[STAGE_PATH_MAX];

static FRESULT make_dirs(const char *dir) {
    char p[STAGE_PATH_MAX];
    size_t len = strlen(dir);
    if (len >= sizeof(p))
        return FR_INVALID_NAME;
    for (size_t i = 1; i <= len; i++) {
        if (dir[i] != '/' && dir[i] != '\0')
            continue;
        memcpy(p, dir, i);
        p[i] = '\0';
        FRESULT fr = f_mkdir(p);
        if (fr == FR_EXIST) {
            FILINFO fi;
            if (f_stat(p, &fi) == FR_OK && !(fi.fattrib & AM_DIR)) {
                snprintf(layout_bad_path, sizeof(layout_bad_path), "%s", p);
                layout_bad = layout_bad_path;
                return FR_EXIST;        // a file where the directory goes
            }
        } else if (fr != FR_OK) {
            snprintf(layout_bad_path, sizeof(layout_bad_path), "%s", p);
            layout_bad = layout_bad_path;
            return fr;
        }
    }
    return FR_OK;
}

// Removed, or not there: a file that's gone.
static bool unlinked(const char *path) {
    FRESULT fr = f_unlink(path);
    return fr == FR_OK || fr == FR_NO_FILE;
}

static void set_path(char *out, size_t cap, const char *tmp, const char *name, const char *ext) {
    snprintf(out, cap, "%s/%s%s", tmp, name, ext);
}

static bool exists(const char *path) {
    FILINFO fi;
    return f_stat(path, &fi) == FR_OK;
}

// The card changed since stage_open(): unmounted, or mounted again (#446).
static bool card_changed(const stage_t *s) {
    return !sdcard_mounted() || sdcard_generation() != s->card;
}

// Close .new if it is open, and give back the files hold taken when it opened (#849). Once only:
// `open` goes false. On a changed card FatFs refuses the old FIL and files_release() of the old
// card's hold changes nothing (files/holds.h).
static FRESULT close_new(stage_t *s) {
    if (!s->open)
        return FR_INVALID_OBJECT;
    FRESULT fr = f_close(&s->f);
    s->open = false;
    files_release(s->hold);
    return fr;
}

FRESULT stage_open(stage_t *s, const char *target) {
    memset(s, 0, sizeof(*s));
    s->card = sdcard_generation();
    const char *tmp = stage_dir_for(target);
    if (!tmp || strlen(target) >= sizeof(s->target))
        return FR_INVALID_NAME;
    snprintf(s->tmp, sizeof(s->tmp), "%s", tmp);
    snprintf(s->target, sizeof(s->target), "%s", target);
    FRESULT fr = make_dirs(s->tmp);
    if (fr != FR_OK)
        return fr;
    char p[48];
    for (int tries = 0; tries < 64; tries++) {
        snprintf(s->name, sizeof(s->name), "%08x", ++next_name);
        bool taken = false;
        static const char *const ext[] = {".new", ".dst", ".old"};
        for (int e = 0; e < 3 && !taken; e++) {
            set_path(p, sizeof(p), s->tmp, s->name, ext[e]);
            taken = exists(p);
        }
        if (taken)
            continue;
        set_path(p, sizeof(p), s->tmp, s->name, ".new");
        fr = f_open(&s->f, p, FA_WRITE | FA_CREATE_NEW);
        if (fr == FR_OK) {
            s->open = true;
            s->hold = files_hold();
        }
        return fr;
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
        f_unlink(p);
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
    f_unlink(p);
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
    FILINFO fi;
    fr = f_stat(s->target, &fi);
    bool replace = fr == FR_OK;
    if (replace && ((fi.fattrib & AM_DIR) || !may_replace))
        fr = FR_EXIST;                  // a directory in the way, or a file not to be replaced
    else if (fr == FR_NO_FILE)
        fr = FR_OK;
    // .new is closed: its FIL writes the record (one FIL in this frame, not two).
    if (fr == FR_OK && (fr = f_open(&s->f, pdst, FA_WRITE | FA_CREATE_NEW)) == FR_OK) {  // 2
        const char *kind = replace ? "replace\n" : "new\n";
        size_t tl = strlen(s->target);
        UINT w1 = 0, w2 = 0, w3 = 0;
        fr = f_write(&s->f, kind, (UINT)strlen(kind), &w1);
        if (fr == FR_OK)
            fr = f_write(&s->f, s->target, (UINT)tl, &w2);
        if (fr == FR_OK)
            fr = f_write(&s->f, "\n", 1, &w3);
        FRESULT cr = f_close(&s->f);
        if (fr == FR_OK && (w1 != strlen(kind) || w2 != tl || w3 != 1))
            fr = FILES_FULL;                                          // card full
        if (fr == FR_OK)
            fr = cr;
    }
    if (fr == FR_OK && replace)
        fr = f_rename(s->target, pold);                               // 3
    if (fr != FR_OK) {
        f_unlink(pnew);
        f_unlink(pdst);
        return fr;
    }
    fr = f_rename(pnew, s->target);                                   // 4
    if (fr != FR_OK) {
        if (replace && f_rename(pold, s->target) != FR_OK)
            return fr;                  // the old file is in .old, named by .dst: the sweep
        f_unlink(pnew);
        f_unlink(pdst);
        return fr;
    }
    // 5: the record goes only once the old file has (#555, F081): a .old the unlink left still
    // has its record, so the sweep knows whose it is.
    if (!replace || unlinked(pold))
        f_unlink(pdst);
    return FR_OK;
}

FRESULT stage_commit(stage_t *s) {
    return commit(s, true);
}

FRESULT stage_commit_new(stage_t *s) {
    return commit(s, false);
}

FRESULT stage_make_layout(const char **where) {
    layout_bad = NULL;
    static const char *const dirs[] = {
        CARD_LOG_DIR, CARD_MAN_DIR, CARD_TZ_DIR, CARD_SYS_TMP,
        CARD_TLS_DIR, CARD_MAIL_ACCOUNTS, CARD_CONF_TMP,
        CARD_MAIL_STATE, CARD_LUA_LIB, CARD_INBOX, CARD_VAR_TMP,
    };
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        FRESULT fr = make_dirs(dirs[i]);
        if (fr != FR_OK) {
            if (where)
                *where = layout_bad ? layout_bad : dirs[i];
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
// command, deep in its stack, so the sweep keeps its frames small.
typedef struct {
    set_t sets[SETS_MAX];
    bool kept[SETS_MAX];
    FIL f;
    FILINFO fi;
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
    UINT got = 0;
    if (f_open(&w->f, pdst, FA_READ) != FR_OK)
        return RECORD_BAD;
    FRESULT fr = f_read(&w->f, buf, sizeof(w->buf) - 1, &got);
    f_close(&w->f);
    if (fr != FR_OK)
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
        f_unlink(pnew);                 // never complete: the target is untouched
        return false;
    }
    bool replace = false;
    record_t rec = read_record(w, pdst, tmp, &replace);
    if (rec == RECORD_EMPTY && !s->has_old) {
        // Cut inside step 2: nothing was moved yet, the target is as it was.
        f_unlink(pnew);
        f_unlink(pdst);
        return false;
    }
    if (rec != RECORD_OK) {
        say(fn, arg, "staging: %s/%s: target outside its tree, ignored", tmp, s->name);
        return true;
    }
    bool here = exists(target);
    if (s->has_new && here) {
        if (replace && !s->has_old) {   // cut after step 2: the replace never started
            f_unlink(pnew);
            f_unlink(pdst);
            say(fn, arg, "staging: %s: replace undone, %s kept", s->name, target);
            return false;
        }
        // A cut inside step 3 or 4: two directory entries may share clusters (#357), and
        // deleting either would free the other's data.
        say(fn, arg, "staging: %s/%s needs sd check fix (%s)", tmp, s->name, target);
        return true;
    }
    if (s->has_new) {                   // target missing: finish step 4, then step 5
        if (f_rename(pnew, target) != FR_OK) {
            say(fn, arg, "staging: %s/%s: couldn't finish %s; left", tmp, s->name, target);
            return true;
        }
        if (unlinked(pold))
            f_unlink(pdst);
        say(fn, arg, "staging: %s: finished the replace of %s", s->name, target);
        return false;
    }
    if (s->has_old && !here) {          // .new vanished (damage): the old file goes back
        if (f_rename(pold, target) != FR_OK) {
            say(fn, arg, "staging: %s/%s: couldn't put back %s; left", tmp, s->name, target);
            return true;
        }
        f_unlink(pdst);
        say(fn, arg, "staging: %s: the new %s was lost; the old one put back", s->name, target);
        return false;
    }
    if (!here)
        say(fn, arg, "staging: %s: %s is missing and nothing staged is left", s->name, target);
    if (unlinked(pold))                 // cut in step 5: the new file is in place
        f_unlink(pdst);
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
    DIR d;
    FILINFO *fi = &w->fi;
    bool found = false;
    if (f_opendir(&d, dir) != FR_OK)
        return false;
    for (unsigned read = 0; !found && read < ENTRIES_MAX; read++) {
        if (f_readdir(&d, fi) != FR_OK || !fi->fname[0])
            break;                      // the end, or an error: nothing more removed this time
        if ((fi->fattrib & AM_DIR) || set_file(fi->fname))
            continue;
        snprintf(w->path, sizeof(w->path), "%s/%s", dir, fi->fname);
        found = true;
    }
    f_closedir(&d);
    return found;
}

static unsigned sweep_dir(sweep_t *w, const char *tmp, stage_say_fn fn, void *arg) {
    set_t *sets = w->sets;
    unsigned n = 0, left = 0;
    DIR d;
    FILINFO *fi = &w->fi;
    if (f_opendir(&d, tmp) != FR_OK)
        return 0;
    // Read first, then act: changing a directory while reading it isn't safe in FatFs.
    FRESULT fr = FR_OK;
    unsigned read = 0;
    for (; read < ENTRIES_MAX; read++) {
        if ((fr = f_readdir(&d, fi)) != FR_OK || !fi->fname[0])
            break;
        if ((fi->fattrib & AM_DIR) || !set_file(fi->fname))
            continue;
        const char *dot = strrchr(fi->fname, '.');
        bool is_new = !strcasecmp(dot, ".new"), is_dst = !strcasecmp(dot, ".dst");
        char name[12];
        memcpy(name, fi->fname, 8);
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
    f_closedir(&d);
    // A directory that can't be read whole is left as it is (#555, F080): a set seen without its
    // .old would be taken for "the replace never started" and its files deleted.
    if (fr != FR_OK) {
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
        if (f_unlink(w->path) != FR_OK)
            break;
    return left;
}

unsigned stage_sweep(stage_say_fn fn, void *arg) {
    // DMA target: embeds a FIL (psram.md §3.2)
    sweep_t *w = heap_alloc_in(HEAP_FILES, HEAP_INTERNAL, sizeof(*w));
    if (!w) {
        if (fn)
            fn("staging: out of memory; the sweep waits for the next mount", arg);
        return 0;
    }
    unsigned left = sweep_dir(w, CARD_SYS_TMP, fn, arg) + sweep_dir(w, CARD_CONF_TMP, fn, arg) +
                    sweep_dir(w, CARD_VAR_TMP, fn, arg);
    heap_release(HEAP_FILES, w);
    return left;
}
