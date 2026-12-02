// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// rm: delete a file or an empty directory; `rm -r` a whole tree (#675), as a shell job over the
// tree walker (walk.h): a bounded amount of work per main-loop pass, so a tree of thousands of
// files keeps SSH, the console and the watchdog going, and Ctrl-C stops it between entries.
//
// Refusals, checked before anything is deleted: "/", the shell's working directory and anything
// above it, and paths only the console may change (files_write_allowed(): /sys, /var itself,
// /var/conf). Protection is by path prefix, so a tree whose top may be changed holds nothing
// protected; each entry is checked again anyway on its way out.
//
// An entry that can't go (open by another command: FR_LOCKED; read-only) is reported with its
// path and the reason, the rest is still deleted, the directories above it stay (not empty),
// and the command fails with the count left. One log line per `rm -r`, not one per file.

#include "files/rm.h"

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"

#include "ff.h"

#include "core/heaptag.h"
#include "core/log.h"
#include "files/files.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "files/walk.h"

#define PATH_LEN  WALK_PATH_LEN
#define STEP_US   20000         // work per job step before letting the main loop run
#define STEP_MAX  64            // and at most this many walk steps
#define LINE_MAX  (PATH_LEN + 96)
#define USAGE     "rm [-r [-v]] <path>"

// Why f_unlink() refused `path`. FatFs gives FR_DENIED for a read-only entry and for a directory
// that isn't empty alike (#674): a look at the entry tells them apart.
static const char *unlink_why(const char *path, FRESULT fr) {
    if (fr == FR_DENIED) {
        FILINFO fi;
        if (f_stat(path, &fi) == FR_OK) {
            if (fi.fattrib & AM_RDO)
                return "read-only";
            if (fi.fattrib & AM_DIR)
                return "directory not empty";
        }
    }
    return files_error(fr);
}

// --- rm -r: the job ----------------------------------------------------------------------------

typedef struct {
    walk_t walk;
    char arg[PATH_LEN];         // the path as typed, for the summary
    bool verbose;
    bool kept[WALK_LEVELS];     // per level being walked: something in it stays
    unsigned files, dirs, left;
    files_hold_t hold;          // the files hold (files.h), given back at the end
} rmr_job_t;

static void plural(char *buf, size_t n, unsigned count, const char *one, const char *many) {
    snprintf(buf, n, "%u %s", count, count == 1 ? one : many);
}

// "1 directory, 12 files deleted" (", 2 left").
static void counts(const rmr_job_t *j, char *buf, size_t n) {
    char d[32], f[32];
    plural(d, sizeof(d), j->dirs, "directory", "directories");
    plural(f, sizeof(f), j->files, "file", "files");
    int len = snprintf(buf, n, "%s, %s deleted", d, f);
    if (j->left && len > 0 && (size_t)len < n)
        snprintf(buf + len, n - (size_t)len, ", %u left", j->left);
}

static bool rmr_end(shell_t *sh, rmr_job_t *j, const char *stopped) {
    walk_stop(&j->walk);
    char c[96];
    counts(j, c, sizeof(c));
    if (stopped)
        shell_eprintf(sh, "rm: %s: stopped (%s): %s\n", j->arg, stopped, c);
    else
        shell_printf(sh, "rm: %s: %s\n", j->arg, c);
    if (stopped || j->left)
        shell_job_failed(sh);
    log_msg(SOS_LOG_USER | SOS_LOG_NOTICE, "rm -r: %s: %s%s%s (from %s)", j->arg, c,
            stopped ? ", stopped: " : "", stopped ? stopped : "", sh->io ? sh->io->name : "?");
    files_release(j->hold);
    heap_release(HEAP_FILES, j);
    return false;
}

// Something in level `depth` - 1 (the directory being walked) stays: it, and so every directory
// above it, can't be deleted.
static void keep_parent(rmr_job_t *j) {
    int d = walk_depth(&j->walk);
    if (d > 0)
        j->kept[d - 1] = true;
}

static void left(shell_t *sh, rmr_job_t *j, const char *path, const char *name, const char *why) {
    shell_eprintf(sh, "rm: %s%s%s: %s\n", path, name ? "/" : "", name ? name : "", why);
    j->left++;
    keep_parent(j);
}

// Delete the walk's current entry (a file, or a directory just left).
static void delete_entry(shell_t *sh, rmr_job_t *j, bool dir) {
    const char *path = walk_path(&j->walk);
    if (!files_write_allowed(sh, path)) {
        left(sh, j, path, NULL, "not allowed to change this path");
        return;
    }
    FRESULT fr = f_unlink(path);
    if (fr != FR_OK) {
        left(sh, j, path, NULL, unlink_why(path, fr));
        return;
    }
    walk_removed(&j->walk);
    if (dir)
        j->dirs++;
    else
        j->files++;
    if (j->verbose)
        shell_printf(sh, "deleted %s%s\n", path, dir ? "/" : "");
}

static bool rmr_step(shell_t *sh, void *arg, bool cancel) {
    rmr_job_t *j = arg;
    if (cancel)
        return rmr_end(sh, j, "Ctrl-C");
    if (files_card_changed(j->hold))
        return rmr_end(sh, j, FILES_CARD_CHANGED);
    uint64_t t0 = time_us_64();
    for (int n = 0; n < STEP_MAX && time_us_64() - t0 < STEP_US; n++) {
        if (shell_write_space(sh) < LINE_MAX)
            return true;                    // wait for the client to read
        FILINFO fi;
        int err;
        walk_event_t e = walk_next(&j->walk, &fi, &err);
        switch (e) {
        case WALK_FILE:
            delete_entry(sh, j, false);
            break;
        case WALK_ENTER:
            j->kept[walk_depth(&j->walk) - 1] = false;
            break;
        case WALK_LEAVE: {
            int d = walk_depth(&j->walk);   // the level just left was d
            if (j->kept[d]) {
                j->left++;                  // said already, for what's in it
                keep_parent(j);
            } else {
                delete_entry(sh, j, true);
            }
            break;
        }
        case WALK_ERROR:
            left(sh, j, walk_path(&j->walk), err == WALK_TOO_LONG ? fi.fname : NULL,
                 err == WALK_TOO_LONG ? "path too long" : files_error(err));
            break;
        case WALK_MORE:
            break;
        case WALK_END:
            return rmr_end(sh, j, NULL);
        }
    }
    return true;
}

// --- the command ---------------------------------------------------------------------------------

static void rm_path(shell_t *sh, const char *arg, bool recursive, bool verbose) {
    char path[PATH_LEN];
    if (!path_resolve(sh->cwd, arg, path, sizeof(path))) {
        shell_eprintf(sh, "path too long\n");
        shell_job_failed(sh);
        return;
    }
    if (!sdcard_mount(sh))
        return;                             // (it said why, and failed the command)
    size_t len = strlen(path);
    if (!strcmp(path, "/") ||
        (!strncmp(sh->cwd, path, len) && (sh->cwd[len] == '\0' || sh->cwd[len] == '/'))) {
        shell_eprintf(sh, "rm: %s: is the current directory or above it\n", arg);
        shell_job_failed(sh);
        return;
    }
    if (!files_write_allowed(sh, path)) {
        shell_eprintf(sh, "rm: %s: not allowed to change this path\n", arg);
        shell_job_failed(sh);
        return;
    }
    FILINFO fi;
    FRESULT fr = f_stat(path, &fi);
    if (fr == FR_OK && (fi.fattrib & AM_DIR) && recursive) {
        rmr_job_t *j = heap_zalloc(HEAP_FILES, sizeof(*j));
        if (!j) {
            shell_eprintf(sh, "rm: out of memory\n");
            shell_job_failed(sh);
            return;
        }
        walk_start(&j->walk, path);         // fits: path_resolve() kept it under PATH_LEN
        snprintf(j->arg, sizeof(j->arg), "%s", arg);
        j->verbose = verbose;
        j->hold = files_hold();
        shell_run_job(sh, rmr_step, j);
        return;
    }
    if (fr == FR_OK)
        fr = f_unlink(path);
    if (fr == FR_OK) {
        if (verbose)
            shell_printf(sh, "deleted %s%s\n", path, fi.fattrib & AM_DIR ? "/" : "");
        return;
    }
    const char *why = unlink_why(path, fr);
    bool full = !strcmp(why, "directory not empty");
    shell_eprintf(sh, "rm: %s: %s%s\n", arg, why, full ? " (rm -r deletes it and what's in it)" : "");
    shell_job_failed(sh);
}

static void run_rm(shell_t *sh, int argc, char **argv) {
    bool recursive = false, verbose = false;
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (!strcmp(argv[i], "--")) {
            i++;
            break;
        }
        for (const char *o = argv[i] + 1; *o; o++) {
            if (*o == 'r' || *o == 'R') {
                recursive = true;
            } else if (*o == 'v') {
                verbose = true;
            } else {
                shell_eprintf(sh, "usage: " USAGE "\n");
                shell_job_failed(sh);
                return;
            }
        }
    }
    if (argc - i != 1 || !*argv[i]) {
        shell_eprintf(sh, "usage: " USAGE "\n");
        shell_job_failed(sh);
        return;
    }
    rm_path(sh, argv[i], recursive, verbose);
}

const shell_cmd_t rm_commands[] = {
    {"rm", NULL, run_rm, NULL, SHELL_PATH},
    {0},
};
