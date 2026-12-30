// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// cmp: whether two files have the same bytes, and where they first differ, as GNU's: a bounded amount
// of work per main-loop pass, read-only, Ctrl-C stops it. A '-', or no second file, is what is piped
// in. The files are read as the shell (files_cred()).

#include "files/cmp.h"

#include <string.h>

#include "pico/stdlib.h"

#include "core/heaptag.h"
#include "core/loopwake.h"
#include "files/asdir.h"
#include "files/files.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "shell/options.h"

#define PATH_LEN SHELL_PATH_MAX
#define STEP_US  20000          // work per job step before letting the main loop run
#define BLOCK    2048           // read at a time
#define USAGE    "cmp [-s] <file> <file>, or <command> | cmp [-s] <file>"

typedef struct {
    const char *name;           // in `names`
    bool piped, open;
    bool ended;
    fs_file_t f;
    size_t at, n;               // buf[at..n) is still to be compared
    uint8_t buf[BLOCK];
} side_t;

typedef struct {
    side_t side[2];
    char **names;
    bool silent;                // -s
    uint64_t bytes, lines;      // the same so far
    uint8_t last;               // the byte before
    files_hold_t hold;
} cmp_job_t;

static void say_file(shell_t *sh, const char *name, const char *why) {
    shell_ewrite(sh, "cmp: ", 5);
    files_put_name(sh, true, name);
    shell_eprintf(sh, ": %s\n", why);
}

static bool cmp_end(shell_t *sh, cmp_job_t *j) {
    (void)sh;
    for (int i = 0; i < 2; i++)
        if (j->side[i].open)
            fs_close(&j->side[i].f);
    files_release(j->hold);
    heap_release(HEAP_FILES, (void *)j->names);
    heap_release(HEAP_FILES, j);
    return false;
}

// Open one side as the shell; false (said, unless -s) if it can't be. Not inlined: the path is this
// frame's alone.
static __attribute__((noinline)) bool side_open(shell_t *sh, const cmp_job_t *j, side_t *s) {
    if (!strcmp(s->name, "-")) {
        s->piped = true;                        // (run_cmp() asked whether something is)
        return true;
    }
    char path[PATH_LEN];
    fs_err_t err = FS_INVAL;
    const char *why = "path too long";
    if (path_resolve(sh->cwd, s->name, path, sizeof(path))) {
        err = asdir_check(files_cred(sh), sh->cwd, s->name, path);
        if (err == FS_OK)
            err = fs_open(&s->f, files_cred(sh), path, FS_O_READ);
        why = fs_strerror(err);
    }
    s->open = err == FS_OK;
    if (!s->open && !j->silent)
        say_file(sh, s->name, why);
    return s->open;
}

typedef enum { FILL_OK, FILL_WAIT, FILL_FAILED } fill_t;

// The side's next bytes, when it has none left.
static fill_t side_fill(shell_t *sh, const cmp_job_t *j, side_t *s) {
    if (s->ended || s->at < s->n)
        return FILL_OK;
    s->at = s->n = 0;
    if (s->piped) {
        int got = shell_read_in(sh, s->buf, sizeof(s->buf));
        if (!got)
            return FILL_WAIT;
        if (got == SHELL_IN_FAILED)             // cut: the command before said why
            return FILL_FAILED;
        s->n = got > 0 ? (size_t)got : 0;
    } else {
        fs_err_t err = fs_read(&s->f, s->buf, sizeof(s->buf), &s->n);
        if (err != FS_OK) {
            if (!j->silent)
                say_file(sh, s->name, fs_strerror(err));
            return FILL_FAILED;
        }
    }
    s->ended = !s->n;
    return FILL_OK;
}

// They differ, at the byte after those that are the same: said as GNU's cmp does.
static void say_differ(shell_t *sh, const cmp_job_t *j) {
    shell_job_failed_whole(sh);                 // it did its work, with this result
    if (j->silent)
        return;
    const side_t *a = &j->side[0], *b = &j->side[1];
    if (!a->ended && !b->ended) {
        files_put_name(sh, false, a->name);
        shell_write(sh, " ", 1);
        files_put_name(sh, false, b->name);
        shell_printf(sh, " differ: byte %llu, line %llu\n", (unsigned long long)j->bytes + 1,
                     (unsigned long long)j->lines + 1);
        return;
    }
    shell_ewrite(sh, "cmp: EOF on ", 12);
    files_put_name(sh, true, a->ended ? a->name : b->name);
    if (!j->bytes)
        shell_eprintf(sh, " which is empty\n");
    else if (j->last == '\n')
        shell_eprintf(sh, " after byte %llu, line %llu\n", (unsigned long long)j->bytes,
                      (unsigned long long)j->lines);
    else
        shell_eprintf(sh, " after byte %llu, in line %llu\n", (unsigned long long)j->bytes,
                      (unsigned long long)j->lines + 1);
}

static bool cmp_step(shell_t *sh, void *arg, bool cancel) {
    cmp_job_t *j = arg;
    side_t *a = &j->side[0], *b = &j->side[1];
    if (cancel || files_card_changed(j->hold)) {
        if (!cancel)
            shell_eprintf(sh, "cmp: stopped: " FILES_CARD_CHANGED "\n");
        shell_job_failed(sh);
        return cmp_end(sh, j);
    }
    uint64_t t0 = time_us_64();
    for (unsigned round = 0; loop_step_more(t0, time_us_64(), STEP_US, round); round++) {
        for (int i = 0; i < 2; i++) {
            fill_t f = side_fill(sh, j, &j->side[i]);
            if (f == FILL_WAIT)
                return true;                    // none piped in yet: the next pass
            if (f == FILL_FAILED) {
                shell_job_failed(sh);
                return cmp_end(sh, j);
            }
        }
        if (a->ended && b->ended)
            return cmp_end(sh, j);              // the same
        if (a->ended || b->ended) {
            say_differ(sh, j);
            return cmp_end(sh, j);
        }
        while (a->at < a->n && b->at < b->n) {
            uint8_t c = a->buf[a->at];
            if (c != b->buf[b->at]) {
                say_differ(sh, j);
                return cmp_end(sh, j);
            }
            a->at++;
            b->at++;
            j->bytes++;
            j->lines += c == '\n';
            j->last = c;
        }
    }
    shell_job_ready(sh);                        // more to read: no sleep (#1079)
    return true;
}

static void run_cmp(shell_t *sh, int argc, char **argv) {
    bool silent = false;
    options_t o;
    options_begin(&o, argc, argv, "s");
    for (int c; (c = options_next(&o)) != OPTIONS_END; silent = true)
        if (c == OPTIONS_BAD) {
            files_bad_option(sh, "cmp", o.why, USAGE);
            return;
        }
    int n = argc - o.at;
    const char *const typed[] = {n > 0 ? argv[o.at] : "", n > 1 ? argv[o.at + 1] : "-"};
    if (n < 1 || n > 2 || !*typed[0] || !*typed[1]) {
        shell_eprintf(sh, "usage: " USAGE "\n");
        shell_job_misused(sh);
        return;
    }
    bool in[] = {!strcmp(typed[0], "-"), !strcmp(typed[1], "-")};
    if ((in[0] && in[1]) || ((in[0] || in[1]) && !shell_input_piped(sh))) {
        shell_eprintf(sh, "cmp: %s\nusage: " USAGE "\n", in[0] && in[1] ? "one of the two must be a file" : "nothing is piped in");
        shell_job_misused(sh);
        return;
    }
    if (!sdcard_mount(sh))                      // says why, and fails the command
        return;
    // Holds file handles and their buffers: FS_HEAP_FILES (fs/fs.h)
    cmp_job_t *j = fs_files_zalloc(HEAP_FILES, sizeof(*j));
    char **names = j ? files_copy_names(2, typed) : NULL;
    if (!names) {
        shell_eprintf(sh, "cmp: out of memory\n");
        shell_job_failed(sh);
        heap_release(HEAP_FILES, j);
        return;
    }
    j->names = names;
    j->silent = silent;
    j->hold = files_hold();
    for (int i = 0; i < 2; i++) {
        j->side[i].name = names[i];
        if (!side_open(sh, j, &j->side[i])) {
            shell_job_failed(sh);
            cmp_end(sh, j);
            return;
        }
    }
    shell_run_job(sh, cmp_step, j);
}

const shell_cmd_t cmp_commands[] = {
    {"cmp", NULL, run_cmp, NULL, SHELL_PATH | SHELL_GLOB | SHELL_STDIN},
    {0},
};
