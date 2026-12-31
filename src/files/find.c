// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// find: the paths in directory trees, by name and kind, as `du` walks them: a bounded amount of work
// per main-loop pass, read-only, Ctrl-C stops it. A path is printed as Linux's find does: the
// starting path as typed, then the way down from it.

#include "files/find.h"

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/heaptag.h"
#include "core/loopwake.h"
#include "files/asdir.h"
#include "files/files.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "files/walk.h"
#include "fs/fs.h"
#include "shell/glob.h"

#define PATH_LEN  256           // a typed path, resolved: up to 255 bytes, and its NUL
#define PATTERN_MAX 255          // a pattern longer than a name matches nothing
#define STEP_US   20000         // work per job step before letting the main loop run
#define STEP_MAX  64            // and at most this many walk steps
#define LINE_MAX  (PATH_LEN + WALK_PATH_LEN + 64)  // a line at most: a path as typed and the way down
                                // from it; or put_path()'s for an error, a name (255 bytes), why
_Static_assert(LINE_MAX <= SHELL_ROOM_MAX, "an output offers that much when it is empty");
#define USAGE     "find [<dir>...] [-name <pattern>] [-type f|d]"

typedef struct {
    walk_t walk;
    char **arg;                 // the starting paths as typed (files_copy_names()), or "."
    int nargs, cur;
    char cwd[SHELL_PATH_MAX];   // the one it started in: each path is resolved against it
    size_t top;                 // where the way down begins in walk_path()
    bool fresh;                 // arg[cur] hasn't been looked at yet
    bool failed;
    int due;                    // the error of the directory just shown, for the next round
    char type;                  // 'f', 'd' or 0: any
    bool named;
    char pattern[PATTERN_MAX + 2];    // -name's, after a '/' (matches())
    files_hold_t hold;
    const fs_cred_t *who;       // the shell's (files_cred()): every walk is made as it
} find_job_t;

// glob_match() keeps `*` from a name that starts with '.', which find doesn't: so a '/' stands in
// front of both, as it does of a walked name in its path anyway.
static bool matches(const find_job_t *j, const char *slash_name) {
    return !j->named || glob_match(j->pattern, slash_name);
}

// The name of the starting path, as find has it: the last part of what was typed ("." too).
static __attribute__((noinline)) bool top_matches(const find_job_t *j, const char *arg) {
    size_t end = strlen(arg);
    while (end > 1 && arg[end - 1] == '/')
        end--;
    size_t at = end;
    while (at && arg[at - 1] != '/')
        at--;
    char name[PATH_LEN + 1];
    snprintf(name, sizeof(name), "/%.*s", (int)(end - at), arg + at);
    return matches(j, name) || (j->named && end == at && !strcmp(j->pattern, "//"));
}

// The way down from the starting path to the entry the walk just gave; "": that path itself.
static const char *way_down(const find_job_t *j) {
    const char *path = walk_path(&j->walk);
    return strlen(path) > j->top ? path + j->top : "";
}

// The path of that entry, as Linux's find has it. An error, which may have a name to add, takes the card's own
// path where that is shorter than 512 bytes and this one isn't (a start like "././././x").
static void put_path(shell_t *sh, const find_job_t *j, bool err) {
    const char *arg = j->arg[j->cur], *down = way_down(j);
    if (err && strlen(arg) + strlen(down) >= WALK_PATH_LEN) {
        files_put_name(sh, err, walk_path(&j->walk));
        return;
    }
    files_put_name(sh, err, arg);
    if (*down) {
        if (arg[strlen(arg) - 1] != '/')
            files_put_name(sh, err, "/");
        files_put_name(sh, err, down);
    }
}

// The entry the walk just gave, by the rules of the line.
static void show(shell_t *sh, const find_job_t *j, const fs_stat_t *st) {
    if (j->type && st->kind != (j->type == 'd' ? FS_KIND_DIR : FS_KIND_FILE))
        return;
    if (*way_down(j) ? !matches(j, strrchr(walk_path(&j->walk), '/')) : !top_matches(j, j->arg[j->cur]))
        return;
    put_path(sh, j, false);
    shell_write(sh, "\n", 1);
}

// The entry the walk just gave can't be read, or the name `name` in it.
static void say(shell_t *sh, find_job_t *j, const char *name, const char *why) {
    shell_ewrite(sh, "find: ", 6);
    put_path(sh, j, true);
    files_say(sh, true, name ? "/" : "", name ? name : "", ": ", why, NULL);
    j->failed = true;
}

// Begin at arg[cur]. False (said) if it can't be. Not inlined: the path is this frame's alone.
static __attribute__((noinline)) bool begin(shell_t *sh, find_job_t *j) {
    char path[PATH_LEN];
    const char *arg = j->arg[j->cur];
    memset(&j->walk, 0, sizeof(j->walk));
    fs_err_t err = FS_NAMETOOLONG;
    if (strlen(arg) < PATH_LEN && path_resolve(j->cwd, arg, path, sizeof(path)))
        err = asdir_check(j->who, j->cwd, arg, path);
    if (err != FS_OK) {
        say(sh, j, NULL, fs_strerror(err));             // (the walk has no path yet)
        return false;
    }
    j->top = strlen(path) + (path[1] != '\0');      // past the '/' after it; "/" is that itself
    return walk_start(&j->walk, j->who, path);
}

static bool find_end(shell_t *sh, find_job_t *j, const char *stopped) {
    walk_stop(&j->walk);
    if (stopped) {
        shell_eprintf(sh, "find: stopped: %s\n", stopped);
        shell_job_failed(sh);
    } else if (j->failed) {
        shell_job_failed_whole(sh);
    }
    files_release(j->hold);
    heap_release(HEAP_FILES, (void *)j->arg);
    heap_release(HEAP_FILES, j);
    return false;
}

static bool find_step(shell_t *sh, void *arg, bool cancel) {
    find_job_t *j = arg;
    if (cancel)
        return find_end(sh, j, shell_stop_reason(sh));
    if (files_card_changed(j->hold))
        return find_end(sh, j, FILES_CARD_CHANGED);
    uint64_t t0 = time_us_64();
    for (int n = 0; n < STEP_MAX && loop_step_more(t0, time_us_64(), STEP_US, (unsigned)n); n++) {
        if (j->cur == j->nargs)
            return find_end(sh, j, NULL);
        if (!shell_job_room(sh, LINE_MAX))
            return true;                    // wait for the client to read
        if (j->fresh) {
            j->fresh = begin(sh, j) ? false : ++j->cur < j->nargs;
            continue;
        }
        if (j->due) {
            say(sh, j, NULL, walk_strerror(j->due));
            j->due = 0;
            continue;
        }
        fs_stat_t st;
        int err;
        int before = walk_depth(&j->walk);
        switch (walk_next(&j->walk, &st, &err)) {
        case WALK_FILE:
        case WALK_ENTER:
            show(sh, j, &st);
            break;
        case WALK_ERROR:
            // A directory that can't be entered is there all the same. One that fails later was shown.
            if (err != WALK_TOO_LONG && walk_depth(&j->walk) == before && st.kind == FS_KIND_DIR) {
                show(sh, j, &st);
                j->due = err;
                break;
            }
            say(sh, j, err == WALK_TOO_LONG ? st.name : NULL, walk_strerror(err));
            break;
        case WALK_LEAVE:
        case WALK_MORE:
            break;
        case WALK_END:
            walk_stop(&j->walk);
            j->fresh = ++j->cur < j->nargs;
            break;
        }
    }
    shell_job_ready(sh);                    // the walk goes on: no sleep (#1079)
    return true;
}

static void misused(shell_t *sh, const char *word, const char *why) {
    files_say(sh, true, "find: ", word, ": ", why, NULL);
    shell_eprintf(sh, "usage: " USAGE "\n");
    shell_job_misused(sh);
}

// A word of the expressions Linux's find has, which isn't a path.
static bool is_sign(const char *w) {
    return *w && !w[1] && strchr("!(),", *w);
}

// Linux's find takes whole words with one '-', which no other command here does, so it reads them itself:
// the starting paths, then the tests. False (said) if the line is wrong.
static bool read_line(shell_t *sh, int argc, char **argv, int *paths, const char **name, char *type) {
    int i = 1;
    while (i < argc && argv[i][0] != '-' && !is_sign(argv[i]))
        i++;
    *paths = i - 1;
    for (; i < argc; i++) {
        const char *w = argv[i];
        bool is_name = !strcmp(w, "-name");
        if (!is_name && strcmp(w, "-type")) {
            misused(sh, w, w[0] == '-' || is_sign(w) ? "unknown option" : "paths come first (and a pattern in quotes)");
            return false;
        }
        const char *v = i + 1 < argc ? argv[++i] : NULL;
        if (!v || !*v) {
            misused(sh, w, "a value is missing");
            return false;
        }
        if (is_name ? *name != NULL : *type != 0) {
            misused(sh, w, "given twice");
            return false;
        }
        if (is_name) {
            // The shell puts "./" in front of a name it found that begins with '-' or is a number.
            *name = !strncmp(v, "./", 2) && v[2] ? v + 2 : v;
        } else if ((v[0] == 'f' || v[0] == 'd') && !v[1]) {
            *type = v[0];
        } else {
            misused(sh, v, "-type takes f (a file) or d (a directory)");
            return false;
        }
    }
    for (int k = 1; k <= *paths; k++)
        if (!argv[k][0]) {
            misused(sh, "''", fs_strerror(FS_NOENT));
            return false;
        }
    if (*name && strlen(*name) > PATTERN_MAX) {
        misused(sh, "-name", "longer than a name can be");
        return false;
    }
    if (*name && (*name)[1] && strchr(*name, '/')) {
        misused(sh, *name, "-name looks at the last part of a path only, which has no '/'");
        return false;
    }
    return true;
}

static void run_find(shell_t *sh, int argc, char **argv) {
    int paths;
    const char *name = NULL, *here = ".";
    char type = 0;
    if (!read_line(sh, argc, argv, &paths, &name, &type))
        return;
    // Holds file handles and their buffers: FS_HEAP_FILES (fs/fs.h)
    find_job_t *j = fs_files_zalloc(HEAP_FILES, sizeof(*j));
    char **args = j ? files_copy_names(paths ? paths : 1, paths ? (const char *const *)argv + 1 : &here) : NULL;
    if (!args) {
        shell_eprintf(sh, "find: out of memory\n");
        shell_job_failed(sh);
        heap_release(HEAP_FILES, j);
        return;
    }
    if (!sdcard_mount(sh)) {                    // says why, and fails the command
        heap_release(HEAP_FILES, (void *)args);
        heap_release(HEAP_FILES, j);
        return;
    }
    j->arg = args;
    j->nargs = paths ? paths : 1;
    j->fresh = true;
    snprintf(j->cwd, sizeof(j->cwd), "%s", sh->cwd);
    j->type = type;
    j->named = name != NULL;
    snprintf(j->pattern, sizeof(j->pattern), "/%s", name ? name : "");
    j->who = files_cred(sh);
    j->hold = files_hold();
    shell_run_job(sh, find_step, j);
}

const shell_cmd_t find_commands[] = {
    // Not SHELL_GLOB: a pattern that finds nothing in the working directory is -name's, as typed.
    {"find", NULL, run_find, NULL, SHELL_PATH},
    {0},
};
