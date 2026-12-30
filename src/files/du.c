// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// du: how much a directory tree holds (#680), as a shell job over the tree walker (walk.h), as
// `rm -r` is: a bounded amount of work per main-loop pass, read-only, Ctrl-C stops it with the
// total so far.
//
// Two figures per line: the bytes in the files, and the space they take on the card (each file
// rounded up to whole allocation units, the volume's blocks, plus each directory's own). The
// second is what `sd`'s free space goes by: thousands of small files take far more than their
// bytes. A directory's own space is its recorded size, rounded up to whole units. The root
// directory's own space isn't counted. The walk reads the card through the
// file layer as the shell (files_cred()).

#include "files/asdir.h"
#include "files/du.h"

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/heaptag.h"
#include "core/loopwake.h"
#include "files/files.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "files/walk.h"
#include "fs/fs.h"
#include "shell/progline.h"

#define PATH_LEN  256           // a typed path, resolved: up to 255 bytes, and its NUL. The walk
                                // below it reaches further (WALK_PATH_LEN, #1427).
#define STEP_US   20000         // work per job step before letting the main loop run
#define STEP_MAX  64            // and at most this many walk steps
#define LINE_MAX  (WALK_PATH_LEN + 256 + 64)    // a line at most: the sizes and a walked path;
                                                // or a walked directory, a name (255 bytes), why
_Static_assert(LINE_MAX <= SHELL_ROOM_MAX, "an output offers that much when it is empty");
#define USAGE     "du [-s] [-b] [<path>...]"

typedef struct {
    uint64_t bytes, used;       // the files below it, and what they and the directories below
                                // it take on the card
    uint64_t own;               // its own size as recorded
} du_level_t;

typedef struct {
    walk_t walk;
    du_level_t level[WALK_LEVELS];
    char **arg;                 // the paths as typed (files_copy_names()), or the working directory
    int nargs, cur;
    char cwd[SHELL_PATH_MAX];   // the one it started in: each path is resolved against it
    bool summary, exact, failed;
    bool shown;                 // this argument's own line is out
    uint32_t cluster;
    unsigned files, dirs, unread;   // this argument's
    files_hold_t hold;
    const fs_cred_t *who;       // the shell's (files_cred()): every walk is made as it
    bool unchecked;             // the argument's ".." hasn't been looked at yet
} du_job_t;

static uint64_t round_up(uint64_t n, uint32_t cluster) {
    return cluster ? (n + cluster - 1) / cluster * cluster : n;
}

// A directory's own space: as recorded, at least one unit (`cluster`, the volume's allocation
// unit); none for the root.
static uint64_t dir_own(const du_job_t *j, const du_level_t *l, bool root) {
    if (root)
        return 0;
    uint64_t n = round_up(l->own, j->cluster);
    return n ? n : j->cluster;
}

static void size_text(const du_job_t *j, char *buf, uint64_t n) {
    if (j->exact) {
        snprintf(buf, PROGLINE_FMT, "%llu", (unsigned long long)n);
        return;
    }
    progline_size(buf, n);
}

// "  305 MB   3.9 GB  <path><tail>": written in pieces, so a long path (a walked one has up to
// 511 bytes) isn't cut at shell_printf()'s 256.
static void line(shell_t *sh, const du_job_t *j, uint64_t bytes, uint64_t used, const char *path,
                 const char *tail) {
    char b[PROGLINE_FMT], u[PROGLINE_FMT], head[2 * PROGLINE_FMT + 8];
    size_text(j, b, bytes);
    size_text(j, u, used);
    int n = snprintf(head, sizeof(head), j->exact ? "%12s %12s  " : "%9s %9s  ", b, u);
    if (n > 0)
        shell_write(sh, head, (size_t)n < sizeof(head) ? (size_t)n : sizeof(head) - 1);
    files_put_name(sh, false, path);
    if (tail)
        shell_write(sh, tail, strlen(tail));
    shell_write(sh, "\n", 1);
}

static void say_error(shell_t *sh, const char *path, const char *name, const char *why) {
    shell_ewrite(sh, "du: ", 4);
    files_put_name(sh, true, path);
    if (name) {
        shell_ewrite(sh, "/", 1);
        files_put_name(sh, true, name);
    }
    shell_ewrite(sh, ": ", 2);
    shell_ewrite(sh, why, strlen(why));
    shell_ewrite(sh, "\n", 1);
}

// " (12 files, 3 directories, 1 unreadable; stopped: Ctrl-C)" for an argument's top line.
static void counts(const du_job_t *j, char *buf, size_t n, const char *stopped) {
    int len = snprintf(buf, n, " (%u %s, %u %s", j->files, j->files == 1 ? "file" : "files",
                       j->dirs, j->dirs == 1 ? "directory" : "directories");
    if (j->unread && len > 0 && (size_t)len < n)
        len += snprintf(buf + len, n - (size_t)len, ", %u unreadable", j->unread);
    if (stopped && len > 0 && (size_t)len < n)
        len += snprintf(buf + len, n - (size_t)len, " so far; stopped: %s", stopped);
    if (len > 0 && (size_t)len < n)
        snprintf(buf + len, n - (size_t)len, ")");
}

// Walk the argument j->cur: the walk keeps the resolved path, so the job keeps none. Not inlined:
// the path is this frame's alone. It fits: run_du() resolved every argument.
static __attribute__((noinline)) void start_walk(du_job_t *j) {
    char path[PATH_LEN];
    path_resolve(j->cwd, j->arg[j->cur], path, sizeof(path));
    walk_start(&j->walk, j->who, path);
    j->unchecked = true;
}

// Start the next argument's walk; false when there is none.
static bool next_arg(du_job_t *j) {
    walk_stop(&j->walk);
    if (++j->cur >= j->nargs)
        return false;
    memset(&j->walk, 0, sizeof(j->walk));
    start_walk(j);
    j->files = j->dirs = j->unread = 0;
    j->shown = false;
    return true;
}

static bool du_end(shell_t *sh, du_job_t *j, const char *stopped) {
    if (stopped) {                          // the total so far: every level still open
        uint64_t bytes = 0, used = 0;
        for (int d = 0; d < walk_depth(&j->walk); d++) {
            bytes += j->level[d].bytes;
            used += j->level[d].used;
        }
        char c[128];
        counts(j, c, sizeof(c), stopped);
        line(sh, j, bytes, used, j->arg[j->cur], c);
        j->failed = true;
    }
    walk_stop(&j->walk);
    if (stopped)
        shell_job_failed(sh);
    else if (j->failed)
        shell_job_failed_whole(sh);
    files_release(j->hold);
    heap_release(HEAP_FILES, (void *)j->arg);
    heap_release(HEAP_FILES, j);
    return false;
}

static void on_file(du_job_t *j, const fs_stat_t *st) {
    int d = walk_depth(&j->walk);
    j->files++;
    if (d == 0)                             // the argument is a file
        return;
    du_level_t *l = &j->level[d - 1];
    l->bytes += st->size;
    l->used += round_up(st->size, j->cluster);
}

static void on_enter(du_job_t *j) {
    int d = walk_depth(&j->walk);           // the new level is d - 1
    j->dirs++;
    du_level_t *l = &j->level[d - 1];
    memset(l, 0, sizeof(*l));
    l->own = walk_dir_size(&j->walk);
}

// The directory just left (level d, now off the walk): its line, and its sums into its parent's.
static void on_leave(shell_t *sh, du_job_t *j) {
    int d = walk_depth(&j->walk);
    du_level_t *l = &j->level[d];
    const char *path = walk_path(&j->walk);
    l->used += dir_own(j, l, !strcmp(path, "/"));
    if (d > 0) {
        j->level[d - 1].bytes += l->bytes;
        j->level[d - 1].used += l->used;
        if (!j->summary)
            line(sh, j, l->bytes, l->used, path, NULL);
        return;
    }
    char c[128];                            // the argument's own line, with its counts
    counts(j, c, sizeof(c), NULL);
    line(sh, j, l->bytes, l->used, j->arg[j->cur], c);
    j->shown = true;
    if (j->unread)
        j->failed = true;
}

// The walk ended this argument: if its top directory failed (no WALK_LEAVE), its line now, with
// what was counted.
static void arg_done(shell_t *sh, du_job_t *j) {
    if (j->shown || (!j->files && !j->dirs))
        return;
    char c[128];
    counts(j, c, sizeof(c), NULL);
    line(sh, j, j->level[0].bytes, j->level[0].used, j->arg[j->cur], c);
    j->failed = true;
}

static bool du_step(shell_t *sh, void *arg, bool cancel) {
    du_job_t *j = arg;
    if (cancel)
        return du_end(sh, j, shell_stop_reason(sh));
    if (files_card_changed(j->hold))
        return du_end(sh, j, FILES_CARD_CHANGED);
    uint64_t t0 = time_us_64();
    for (int n = 0; n < STEP_MAX && loop_step_more(t0, time_us_64(), STEP_US, (unsigned)n); n++) {
        if (!shell_job_room(sh, LINE_MAX))
            return true;                    // wait for the client to read
        if (j->unchecked) {
            // A path whose ".." can't be followed (asdir.h) is said and left out, one a round.
            j->unchecked = false;
            fs_err_t walk = asdir_dots(j->who, j->cwd, j->arg[j->cur]);
            if (walk != FS_OK) {
                say_error(sh, j->arg[j->cur], NULL, fs_strerror(walk));
                j->failed = true;
                if (!next_arg(j))
                    return du_end(sh, j, NULL);
                continue;
            }
        }
        fs_stat_t st;
        int err;
        int before = walk_depth(&j->walk);
        walk_event_t e = walk_next(&j->walk, &st, &err);
        switch (e) {
        case WALK_FILE:
            if (walk_depth(&j->walk) == 0 && path_names_dir(j->arg[j->cur])) {
                say_error(sh, j->arg[j->cur], NULL, fs_strerror(FS_NOTDIR));
                j->failed = true;
                break;
            }
            on_file(j, &st);
            if (walk_depth(&j->walk) == 0) {
                char c[128];
                counts(j, c, sizeof(c), NULL);
                line(sh, j, st.size, round_up(st.size, j->cluster), j->arg[j->cur], c);
                j->shown = true;
            }
            break;
        case WALK_ENTER:
            on_enter(j);
            break;
        case WALK_LEAVE:
            on_leave(sh, j);
            break;
        case WALK_ERROR:
            if (walk_depth(&j->walk) == 0 && !j->dirs && !j->files) {
                say_error(sh, j->arg[j->cur], NULL,                         // the argument
                          fs_strerror((fs_err_t)err));
                j->failed = true;
                break;
            }
            // Too long: the name after its directory. Too deep: the directory not entered. Each
            // counts as one unreadable entry, as a directory that can't be opened does.
            say_error(sh, walk_path(&j->walk), err == WALK_TOO_LONG ? st.name : NULL,
                      walk_strerror(err));
            j->unread++;
            if (walk_depth(&j->walk) < before && walk_depth(&j->walk) > 0) {
                // A directory that failed part way is off the walk without a WALK_LEAVE: what
                // was counted in it still counts in its parent.
                du_level_t *gone = &j->level[walk_depth(&j->walk)];
                j->level[walk_depth(&j->walk) - 1].bytes += gone->bytes;
                j->level[walk_depth(&j->walk) - 1].used += gone->used;
            }
            break;
        case WALK_MORE:
            break;
        case WALK_END:
            arg_done(sh, j);
            if (!next_arg(j))
                return du_end(sh, j, NULL);
            break;
        }
    }
    shell_job_ready(sh);                    // the walk goes on: no sleep (#1079)
    return true;
}

// Whether `arg` is a path that fits; its buffer is off run_du()'s frame, which stays live under
// the card's mount.
static __attribute__((noinline)) bool resolves(const char *cwd, const char *arg) {
    char path[PATH_LEN];
    return *arg && path_resolve(cwd, arg, path, sizeof(path));
}

static void run_du(shell_t *sh, int argc, char **argv) {
    bool summary = false, exact = false;
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (!strcmp(argv[i], "--")) {
            i++;
            break;
        }
        for (const char *o = argv[i] + 1; *o; o++) {
            if (*o == 's') {
                summary = true;
            } else if (*o == 'b') {
                exact = true;
            } else {
                shell_eprintf(sh, "usage: " USAGE "\n");
                shell_job_failed(sh);
                return;
            }
        }
    }
    int nargs = argc - i;
    for (int k = i; k < argc; k++) {            // every one is looked at before any is walked
        if (!resolves(sh->cwd, argv[k])) {
            shell_eprintf(sh, *argv[k] ? "du: path too long\n" : "usage: " USAGE "\n");
            shell_job_failed(sh);
            return;
        }
    }
    // Holds file handles and their buffers: FS_HEAP_FILES, no reserve as before (fs/fs.h)
    du_job_t *j = fs_files_zalloc(HEAP_FILES, sizeof(*j));
    const char *here = sh->cwd;                 // without a path
    char **names = j ? files_copy_names(nargs ? nargs : 1,
                                        nargs ? (const char *const *)argv + i : &here)
                     : NULL;
    if (!names) {
        shell_eprintf(sh, "du: out of memory\n");
        shell_job_failed(sh);
        heap_release(HEAP_FILES, j);
        return;
    }
    j->arg = names;
    j->nargs = nargs ? nargs : 1;
    snprintf(j->cwd, sizeof(j->cwd), "%s", sh->cwd);
    if (!sdcard_mount(sh)) {
        heap_release(HEAP_FILES, (void *)names);
        heap_release(HEAP_FILES, j);
        return;                             // (it said why, and failed the command)
    }
    j->summary = summary;
    j->exact = exact;
    fs_volume_t vol;
    fs_volume(&vol, 0, NULL);               // its unit stays 0 if the card went meanwhile
    j->cluster = vol.unit;
    j->cur = 0;
    j->who = files_cred(sh);
    start_walk(j);
    j->hold = files_hold();
    shell_run_job(sh, du_step, j);
}

const shell_cmd_t du_commands[] = {
    {"du", NULL, run_du, NULL, SHELL_PATH | SHELL_GLOB},
    {0},
};
