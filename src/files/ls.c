// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// ls [-aAlnhFdtSr1] [<path>...]: laid out as GNU ls does. Names alone, sorted, in columns on a terminal
// and one a line into a pipe or a file; -l a line each with mode, owner, group, size and date, in
// columns as wide as what is in them. The paths that are files come first, together, then each
// directory, under a `<path>:` heading when there are several paths. A path that can't be listed
// is reported and the rest still listed; the job then ends as failed.
//
// -t (the newest first) and -S (the largest) sort the paths typed too, files and directories each among
// themselves; the same time or size: by name. -r turns any order round.
//
// Sorting and columns need a directory's entries at once, so they are read into memory (bulk: the
// PSRAM pool where there is one) and the directory is closed before anything is printed. When the
// memory is short, or past LS_BATCH_MAX entries, what is held is sorted and printed and the
// reading goes on: everything is always listed, in several sorted parts, and a message says so.
// The first LS_BLOCK is taken without keeping the heap's reserve, so there is always one part.
//
// A shell job with a bounded amount of work per main-loop pass, the sort too: the entries are put
// in a heap (the data structure) as they are read and taken out of it a few at a time.

#include "files/ls.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "pico/stdlib.h"

#include "core/heaptag.h"
#include "core/loopwake.h"
#include "files/files.h"
#include "files/holds.h"
#include "files/modes.h"
#include "files/asdir.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "shell/charwidth.h"
#include "shell/glob.h"
#include "shell/options.h"
#include "time/tzshow.h"

#define USAGE        "ls [-aAlnhFdtSr1] [<path>...]"
#define PATH_LEN     256        // a path of up to 255 bytes, and its NUL
#define LS_LINE_MAX  (PATH_LEN + TZSHOW_LEN + 128)  // -l's columns and a name; a message
#define STEP_US      20000      // work per job step before letting the main loop run
#define LS_STEP      16         // and at most this many entries read or printed
#define LS_SORT_STEP 16         // entries taken out of the heap between two looks at the clock
#define LS_BLOCK     2048       // entries are kept in blocks of this size
#define LS_FIRST     64         // room for so many entries' pointers at first
#define LS_BATCH_MAX 4096       // entries sorted at once at most
#define LS_COLS_MAX  64         // columns of names at most
#define LS_GAP       2u         // blanks between two columns
#define LS_RECENT_S  (31556952 / 2)     // GNU's six months: an older date shows its year

typedef struct {                // what -t and -S sort by
    uint64_t size;
    int64_t mtime;
    uint32_t nsec;
} ls_key_t;

typedef struct {
    ls_key_t key;
    uint16_t mode, uid, gid;
    uint16_t cols;              // the terminal columns of the name, and of -F's mark
    uint8_t kind;               // fs_kind_t
    char name[];
} ls_entry_t;

typedef struct ls_block {
    struct ls_block *next;
    size_t used;
    _Alignas(ls_entry_t) unsigned char data[];
} ls_block_t;

#define LS_BLOCK_DATA (LS_BLOCK - sizeof(ls_block_t))

typedef enum {
    LS_ARGS,                    // look the paths up: files are kept, directories left for later
    LS_DIRS,                    // open the next directory
    LS_READ,                    // read its entries
    LS_SORT,                    // what was kept: sort it,
    LS_PRINT,                   // and print it; then on to `after`
    LS_DONE,
} ls_phase_t;

typedef struct {
    fs_dir_t dir;
    bool open;                  // dir is names[next]'s
    bool all, dots;             // -a or -A: names with a leading '.'; -a: "." and ".." too
    bool lng, human, mark;      // -l, -h, -F
    bool ids, self;             // -n: owners as numbers; -d: a directory itself, not what is in it
    bool reverse;               // -r
    char by;                    // 't', 'S', or 0: by name
    ls_key_t *keys;             // with `by`: names[]'s own
    bool columns;               // names in columns: on a terminal, without -l or -1
    bool shown;                 // something was listed: a blank line before a heading
    bool parts;                 // the message about a listing in parts was given
    unsigned width;             // the terminal's
    int64_t now;
    ls_phase_t phase, after;
    int next, n;                // names[next] is looked at next, of n
    char **names;               // as typed, copied (files_copy_names()); NULL once done with
    char cwd[SHELL_PATH_MAX];   // the working directory it started in: later names resolve
                                // against it, never the shell's current one (jobs.md §3)
    files_hold_t hold;          // the files hold (holds.h), given back at the end

    // What is kept: a heap with the last name at its top, then (LS_PRINT) in order.
    ls_entry_t **v;
    unsigned nv, cap;
    unsigned left;              // LS_SORT: v[0..left) is still a heap, the rest is in order
    ls_block_t *blocks;         // the newest first
    int w_owner, w_group, w_size, w_date;       // -l's columns

    unsigned rows, cols, row, col;              // LS_PRINT: the layout, and what is next
    uint16_t colw[LS_COLS_MAX];
} ls_job_t;

__attribute__((weak)) int64_t ls_now(void) {
    return (int64_t)time(NULL);
}

// --- what is kept --------------------------------------------------------------------------------

static ls_key_t key_of(const fs_stat_t *st) {
    return (ls_key_t){st->size, st->mtime.sec, st->mtime.nsec};
}

// The order things are listed in: below 0, a comes before b.
static int order(const ls_job_t *j, const char *a, const ls_key_t *ka, const char *b,
                 const ls_key_t *kb) {
    int c = 0;
    if (j->by == 't')
        c = ka->mtime != kb->mtime ? (ka->mtime > kb->mtime ? -1 : 1)
            : ka->nsec != kb->nsec ? (ka->nsec > kb->nsec ? -1 : 1) : 0;
    else if (j->by == 'S')
        c = ka->size != kb->size ? (ka->size > kb->size ? -1 : 1) : 0;
    if (!c)
        c = glob_compare(a, b);
    return j->reverse ? -c : c;
}

static int entry_order(const ls_job_t *j, const ls_entry_t *a, const ls_entry_t *b) {
    return order(j, a->name, &a->key, b->name, &b->key);
}

// The terminal columns a name takes. A byte that isn't UTF-8 counts as one.
static unsigned name_columns(const char *s) {
    unsigned cols = 0;
    while (*s) {
        unsigned char c = (unsigned char)*s++;
        int more = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
        uint32_t cp = more == 3 ? c & 0x07u : more == 2 ? c & 0x0fu : more == 1 ? c & 0x1fu : c;
        for (; more && ((unsigned char)*s & 0xc0) == 0x80; more--)
            cp = cp << 6 | ((unsigned char)*s++ & 0x3fu);
        cols += c < 0x80 || more ? 1 : (unsigned)charwidth(cp);
    }
    return cols;
}

// -F's mark after a name, or 0.
static char mark_of(const ls_job_t *j, unsigned kind, unsigned mode) {
    if (!j->mark)
        return 0;
    return kind == FS_KIND_DIR ? '/' : kind == FS_KIND_LINK ? '@' : kind == FS_KIND_FILE && (mode & 0111) ? '*' : 0;
}

// Forget what is kept: the first block taken stays, for what comes next.
static void keep_none(ls_job_t *j) {
    ls_block_t *b = j->blocks;
    for (ls_block_t *next; (next = b->next); b = next)
        heap_release(HEAP_FILES, b);
    b->used = 0;
    j->blocks = b;
    j->nv = 0;
    j->w_owner = j->w_group = j->w_size = j->w_date = 0;
}

static size_t entry_size(size_t name_len) {
    size_t n = offsetof(ls_entry_t, name) + name_len + 1, a = _Alignof(ls_entry_t);
    return (n + a - 1) / a * a;
}

// Room for one more entry with a name of this length? False: print what is kept first.
static bool room_for(ls_job_t *j, size_t name_len) {
    size_t need = entry_size(name_len);
    if (j->nv == LS_BATCH_MAX || need > LS_BLOCK_DATA)
        return false;
    if (j->nv == j->cap) {
        ls_entry_t **v = (ls_entry_t **)heap_alloc_or_reclaim_in(
            HEAP_FILES, HEAP_BULK, 2 * j->cap * sizeof(ls_entry_t *));
        if (!v)
            return false;
        memcpy((void *)v, (const void *)j->v, j->nv * sizeof(ls_entry_t *));
        heap_release(HEAP_FILES, (void *)j->v);
        j->v = v;
        j->cap *= 2;
    }
    if (j->blocks->used + need > LS_BLOCK_DATA) {
        ls_block_t *b = heap_alloc_or_reclaim_in(HEAP_FILES, HEAP_BULK, LS_BLOCK);
        if (!b)
            return false;
        b->next = j->blocks;
        b->used = 0;
        j->blocks = b;
    }
    return true;
}

// -h: a size in units of 1024 as GNU ls has it, rounded up: "120", "4.0K", "13M".
static void human_size(uint64_t size, char *buf, size_t len) {
    static const char units[] = "KMGTPE";
    if (size < 1024) {
        snprintf(buf, len, "%u", (unsigned)size);
        return;
    }
    uint64_t div = 1024;
    unsigned u = 0;
    for (; size / div >= 1024; div *= 1024)
        u++;
    unsigned whole = (unsigned)(size / div);
    uint64_t rest = size % div;                 // under 2^60: ten times it fits
    unsigned tenths = whole * 10 + (unsigned)((rest * 10 + div - 1) / div);
    whole += rest != 0;
    if (whole == 1024 && units[u + 1]) {        // rounded up into the next unit
        tenths = 10;
        u++;
    }
    if (tenths < 100)
        snprintf(buf, len, "%u.%u%c", tenths / 10, tenths % 10, units[u]);
    else
        snprintf(buf, len, "%u%c", whole, units[u]);
}

// The columns `ls -l` shows of an entry, as text.
typedef struct {
    char owner[24], group[24], size[24], date[TZSHOW_LEN];
} ls_long_t;

static void long_text(const ls_job_t *j, const ls_entry_t *e, ls_long_t *t) {
    // A uid that is no user's shows as its number, and a gid that is neither a user's nor a group's.
    const char *on = j->ids ? NULL : files_user_name(e->uid), *gn = j->ids ? NULL : files_group_name(e->gid);
    if (on)
        snprintf(t->owner, sizeof(t->owner), "%s", on);
    else
        snprintf(t->owner, sizeof(t->owner), "%u", (unsigned)e->uid);
    if (gn)
        snprintf(t->group, sizeof(t->group), "%s", gn);
    else
        snprintf(t->group, sizeof(t->group), "%u", (unsigned)e->gid);
    if (j->human)
        human_size(e->key.size, t->size, sizeof(t->size));
    else
        snprintf(t->size, sizeof(t->size), "%llu", (unsigned long long)e->key.size);
    // The card keeps UTC; shown in the saved zone, named (#672). As GNU ls, a date more than six
    // months ago, or to come, has its year in place of the time.
    bool recent = e->key.mtime <= j->now && e->key.mtime > j->now - LS_RECENT_S;
    tzshow(e->key.mtime, recent ? TZSHOW_MONTH_TIME : TZSHOW_MONTH_YEAR, t->date, sizeof(t->date));
}

static void widen(int *w, const char *s) {
    int n = (int)strlen(s);
    if (n > *w)
        *w = n;
}

// Keep an entry under `name`: room_for() its length said yes. Not inlined: ls_long_t is this
// frame's, not under the lookups.
static __attribute__((noinline)) void keep(ls_job_t *j, const fs_stat_t *st, const char *name) {
    size_t len = strlen(name);
    ls_block_t *b = j->blocks;
    ls_entry_t *e = (ls_entry_t *)(void *)(b->data + b->used);
    b->used += entry_size(len);
    e->key = key_of(st);
    e->mode = st->mode;
    e->uid = st->uid;
    e->gid = st->gid;
    e->kind = st->kind;
    memcpy(e->name, name, len + 1);
    e->cols = (uint16_t)(name_columns(name) + (mark_of(j, e->kind, e->mode) != 0));
    if (j->lng) {
        ls_long_t t;
        long_text(j, e, &t);
        widen(&j->w_owner, t.owner);
        widen(&j->w_group, t.group);
        widen(&j->w_size, t.size);
        widen(&j->w_date, t.date);
    }
    unsigned i = j->nv++;                       // up the heap to its place
    for (; i && entry_order(j, j->v[(i - 1) / 2], e) < 0; i = (i - 1) / 2)
        j->v[i] = j->v[(i - 1) / 2];
    j->v[i] = e;
}

// Sort and print what is kept, then go on with `after`.
static void print_then(ls_job_t *j, ls_phase_t after) {
    j->after = after;
    j->left = j->nv;
    j->phase = j->nv ? LS_SORT : after;
}

// No room for the next entry: what is kept goes out first. With nothing kept there is no room for
// a single one (false; a name longer than the card's 255 bytes, typed).
static bool print_part(shell_t *sh, ls_job_t *j) {
    if (!j->nv)
        return false;
    if (!j->parts)
        shell_eprintf(sh, "ls: too many entries to sort at once: listed in sorted parts\n");
    j->parts = true;
    print_then(j, j->phase);
    return true;
}

// --- the phases ----------------------------------------------------------------------------------

static void failed(shell_t *sh, ls_job_t *j, const char *why) {
    files_say(sh, true, "ls: ", j->names[j->next], ": ", why, NULL);
    shell_job_failed_whole(sh);
}

// names[next]: a file is kept, under the name typed; a directory stays in names[] for LS_DIRS; the
// rest is reported. One path a call. Not inlined: the fs_stat_t (296 bytes) and the path are this
// frame's alone.
static __attribute__((noinline)) void ls_arg(shell_t *sh, ls_job_t *j) {
    if (j->next == j->n) {
        static const ls_key_t none;
        for (int i = 1; i < j->n; i++)          // the directories in order (a pattern's are)
            for (int k = i; k && j->names[k] && (!j->names[k - 1] ||
                                 order(j, j->names[k - 1], j->keys ? &j->keys[k - 1] : &none, j->names[k],
                                       j->keys ? &j->keys[k] : &none) > 0); k--) {
                char *t = j->names[k];
                j->names[k] = j->names[k - 1];
                j->names[k - 1] = t;
                if (j->keys) {
                    ls_key_t key = j->keys[k];
                    j->keys[k] = j->keys[k - 1];
                    j->keys[k - 1] = key;
                }
            }
        j->next = 0;
        print_then(j, LS_DIRS);
        return;
    }
    const char *arg = j->names[j->next];
    char path[PATH_LEN];
    fs_stat_t st;
    fs_err_t err;
    if (!path_resolve(j->cwd, arg, path, PATH_LEN)) {
        failed(sh, j, "path too long");
    } else if ((err = asdir_dots(files_cred(sh), j->cwd, arg)) != FS_OK) {
        failed(sh, j, fs_strerror(err));
    } else if (!strcmp(path, "/") && !j->self && !j->keys) {
        j->next++;
        return;
    } else if ((err = fs_stat(files_cred(sh), path, &st)) != FS_OK) {
        failed(sh, j, fs_strerror(err));
    } else if (st.kind == FS_KIND_DIR && !j->self) {
        if (j->keys)
            j->keys[j->next] = key_of(&st);
        j->next++;
        return;
    } else if (path_names_dir(arg) && st.kind != FS_KIND_DIR) {
        failed(sh, j, fs_strerror(FS_NOTDIR));
    } else if (room_for(j, strlen(arg))) {
        keep(j, &st, arg);
    } else if (print_part(sh, j)) {
        return;                                 // this one again after it
    } else {
        failed(sh, j, "path too long");
    }
    j->names[j->next++] = NULL;
}

// -a's "." and "..": the directory's own and its parent's (the root's is the root).
static __attribute__((noinline)) void keep_dots(shell_t *sh, ls_job_t *j, const char *path) {
    char up[PATH_LEN];
    fs_stat_t st;
    if (fs_stat(files_cred(sh), path, &st) == FS_OK && room_for(j, 1))
        keep(j, &st, ".");
    if (path_resolve(path, "..", up, sizeof(up)) &&
        fs_stat(files_cred(sh), up, &st) == FS_OK && room_for(j, 2))
        keep(j, &st, "..");
}

static __attribute__((noinline)) void ls_open(shell_t *sh, ls_job_t *j) {
    if (j->next == j->n) {
        j->phase = LS_DONE;
        return;
    }
    const char *arg = j->names[j->next];
    char path[PATH_LEN];
    if (!arg || !path_resolve(j->cwd, arg, path, PATH_LEN)) {   // (ls_arg() resolved it)
        j->next++;
        return;
    }
    fs_err_t err = fs_opendir(&j->dir, files_cred(sh), path);
    if (err != FS_OK) {
        failed(sh, j, fs_strerror(err));
        j->next++;
        return;
    }
    j->open = true;
    if (j->n > 1)
        files_say(sh, false, j->shown ? "\n" : "", arg, ":", NULL);
    j->shown = true;
    j->phase = LS_READ;
    if (j->dots)
        keep_dots(sh, j, path);
}

// The open directory's next entry. Not inlined: as ls_arg().
static __attribute__((noinline)) void ls_read(shell_t *sh, ls_job_t *j) {
    fs_stat_t st;
    if (!room_for(j, sizeof(st.name) - 1) && print_part(sh, j))     // before the entry is read
        return;
    // Only -l and -F show more than the name, and -t and -S sort by more. An entry's inode is a card read of its own, so
    // plain ls doesn't ask for it (the kind is the directory's; the rest of st is zeros).
    fs_err_t err = j->lng || j->mark || j->by ? fs_readdir(&j->dir, &st) : fs_readdir_name(&j->dir, &st);
    if (err == FS_OK && st.name[0]) {
        if (st.name[0] != '.' || j->all)
            keep(j, &st, st.name);
        return;
    }
    if (err != FS_OK) {                         // what was read is still listed
        files_say(sh, true, "ls: ", j->names[j->next], ": ", fs_strerror(err), NULL);
        shell_job_failed(sh);
    }
    fs_closedir(&j->dir);
    j->open = false;
    j->next++;
    print_then(j, LS_DIRS);
}

// The most columns whose lines stay narrower than the terminal, the names going down each column.
static void lay_out(ls_job_t *j) {
    unsigned most = j->columns ? j->width / (1 + LS_GAP) : 1;
    if (most > LS_COLS_MAX)
        most = LS_COLS_MAX;
    if (most > j->nv)
        most = j->nv;
    j->row = j->col = 0;
    for (unsigned cols = most; cols > 1; cols--) {
        unsigned rows = (j->nv + cols - 1) / cols, line = 0, i = 0;
        if ((j->nv + rows - 1) / rows != cols)
            continue;                           // the same rows fill fewer columns
        for (unsigned c = 0; c < cols && line < j->width; c++) {
            unsigned w = 0;
            for (unsigned r = 0; r < rows && i < j->nv; r++, i++)
                if (j->v[i]->cols > w)
                    w = j->v[i]->cols;
            j->colw[c] = (uint16_t)w;
            line += w + (c + 1 < cols ? LS_GAP : 0);
        }
        if (line < j->width) {
            j->cols = cols;
            j->rows = rows;
            return;
        }
    }
    j->cols = 1;
    j->rows = j->nv;
}

// Take some entries out of the heap, the last name first, each to its place at the end.
static void ls_sort(ls_job_t *j) {
    ls_entry_t **v = j->v;
    for (unsigned k = 0; k < LS_SORT_STEP && j->left > 1; k++) {
        ls_entry_t *e = v[--j->left];
        v[j->left] = v[0];
        unsigned i = 0;                         // e down from the top to its place
        for (unsigned c; (c = 2 * i + 1) < j->left; i = c) {
            if (c + 1 < j->left && entry_order(j, v[c], v[c + 1]) < 0)
                c++;
            if (entry_order(j, e, v[c]) >= 0)
                break;
            v[i] = v[c];
        }
        v[i] = e;
    }
    if (j->left > 1)
        return;
    lay_out(j);
    j->phase = LS_PRINT;
}

static __attribute__((noinline)) void put_long(shell_t *sh, const ls_job_t *j, const ls_entry_t *e) {
    char mode[11], line[128 + TZSHOW_LEN];
    ls_long_t t;
    modes_text(e->mode, e->kind, mode);
    long_text(j, e, &t);
    snprintf(line, sizeof(line), "%s %-*s %-*s %*s %-*s ", mode, j->w_owner, t.owner, j->w_group,
             t.group, j->w_size, t.size, j->w_date, t.date);
    shell_write(sh, line, strlen(line));
}

// The next entry of what is kept.
static void ls_print(shell_t *sh, ls_job_t *j) {
    unsigned i = j->col * j->rows + j->row;
    const ls_entry_t *e = j->v[i];
    char mark[2] = {mark_of(j, e->kind, e->mode), 0};
    if (j->lng)
        put_long(sh, j, e);
    files_put_name(sh, false, e->name);         // control characters as '?'
    if (mark[0])
        shell_write(sh, mark, 1);
    if (i + j->rows < j->nv) {                  // another one on this line
        static const char blanks[] = "                ";
        for (unsigned pad = (unsigned)j->colw[j->col] - e->cols + LS_GAP; pad;) {
            unsigned k = pad < sizeof(blanks) - 1 ? pad : sizeof(blanks) - 1;
            shell_write(sh, blanks, k);
            pad -= k;
        }
        j->col++;
        return;
    }
    shell_write(sh, "\n", 1);
    j->col = 0;
    if (++j->row < j->rows)
        return;
    keep_none(j);
    j->shown = true;
    j->phase = j->after;
}

static void ls_free(ls_job_t *j) {
    for (ls_block_t *b = j->blocks, *next; b; b = next) {
        next = b->next;
        heap_release(HEAP_FILES, b);
    }
    heap_release(HEAP_FILES, (void *)j->v);
    heap_release(HEAP_FILES, (void *)j->names);
    heap_release(HEAP_FILES, j->keys);
    heap_release(HEAP_FILES, j);
}

static bool ls_step(shell_t *sh, void *arg, bool cancel) {
    ls_job_t *j = arg;
    uint64_t t0 = time_us_64();
    for (unsigned i = 0; !cancel && j->phase != LS_DONE && i < LS_STEP &&
                         loop_step_more(t0, time_us_64(), STEP_US, i); i++) {
        if (!shell_job_room(sh, LS_LINE_MAX))
            return true;                        // wait for the client to read
        switch (j->phase) {
        case LS_ARGS:  ls_arg(sh, j); break;
        case LS_DIRS:  ls_open(sh, j); break;
        case LS_READ:  ls_read(sh, j); break;
        case LS_SORT:  ls_sort(j); break;
        case LS_PRINT: ls_print(sh, j); break;
        case LS_DONE:  break;
        }
    }
    if (!cancel && j->phase != LS_DONE) {
        shell_job_ready(sh);                    // more to do: no sleep (#1079)
        return true;
    }
    if (j->open)                                // cancelled
        fs_closedir(&j->dir);
    files_release(j->hold);
    ls_free(j);
    return false;
}

// --- the command ---------------------------------------------------------------------------------

static void option(ls_job_t *j, int c, bool *one) {
    switch (c) {
    case 'a': j->all = j->dots = true; break;
    case 'A': j->all = true; j->dots = false; break;
    case 'l': j->lng = true; break;
    case 'n': j->lng = j->ids = true; break;
    case 'h': j->human = true; break;
    case 'F': j->mark = true; break;
    case 'd': j->self = true; break;
    case 't': case 'S': j->by = (char)c; break;
    case 'r': j->reverse = true; break;
    case '1': *one = true; break;
    default: break;
    }
}

static void run_ls(shell_t *sh, int argc, char **argv) {
    static const char *const here[] = {"."};
    ls_job_t *j = heap_zalloc(HEAP_FILES, sizeof(*j));
    bool one = false, ok = true;
    options_t o;
    options_begin(&o, argc, argv, "aAlnhFdtSr1");
    for (int c; (c = options_next(&o)) != OPTIONS_END;) {
        if (c == OPTIONS_BAD) {
            files_bad_option(sh, "ls", o.why, USAGE);
            heap_release(HEAP_FILES, j);
            return;
        }
        if (j)
            option(j, c, &one);
    }
    int i = o.at;
    for (int k = i; ok && k < argc; k++)
        ok = *argv[k] != '\0';
    if (!ok) {
        shell_eprintf(sh, "usage: " USAGE "\n");
        shell_job_misused(sh);
        heap_release(HEAP_FILES, j);
        return;
    }
    if (!sdcard_mount(sh)) {                    // says why, and fails the command
        heap_release(HEAP_FILES, j);
        return;
    }
    if (j) {
        j->n = i < argc ? argc - i : 1;
        j->names = files_copy_names(j->n, i < argc ? (const char *const *)argv + i : here);
        j->v = (ls_entry_t **)heap_alloc(HEAP_FILES, LS_FIRST * sizeof(ls_entry_t *));
        j->cap = LS_FIRST;
        if (j->by)
            j->keys = heap_zalloc(HEAP_FILES, (size_t)j->n * sizeof(*j->keys));
        j->blocks = heap_alloc(HEAP_FILES, LS_BLOCK);
        if (j->blocks)
            *j->blocks = (ls_block_t){0};
    }
    if (!j || !j->names || !j->v || !j->blocks || (j->by && !j->keys)) {
        shell_eprintf(sh, "ls: out of memory\n");
        shell_job_failed(sh);
        if (j)
            ls_free(j);
        return;
    }
    snprintf(j->cwd, sizeof(j->cwd), "%s", sh->cwd);
    j->now = ls_now();
    j->columns = !j->lng && !one && shell_has_terminal(sh) && !shell_output_piped(sh);
    j->width = j->columns ? shell_width(sh) : 0;
    j->hold = files_hold();
    shell_run_job(sh, ls_step, j);
}

const shell_cmd_t ls_commands[] = {
    {"ls", NULL, run_ls, NULL, SHELL_PATH | SHELL_GLOB},
    {0},
};
