// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Shell scripts (#685): see script.h.

#include "shell/script.h"

#include <stdio.h>
#include <string.h>

#include "core/heaptag.h"

#define READ_LEN (SHELL_LINE_MAX + 2)   // a whole line, its "\r\n" and nothing more

typedef struct script script_t;
struct script {
    script_t *live_next;        // the scripts running now (script_cwd_nth())
    const shell_t *owner;       // the shell it runs in
    shell_sub_t sub;            // the line running
    const script_fs_t *fs;
    script_id_t id;             // the file, as the first read saw it
    bool have_id;
    bool checking;              // the check runs; else the lines do
    bool line_runs;             // a line's job runs (sub)
    bool cd_seen;               // the check has passed a `cd`: its relative paths are left to the run
    bool cd_run;                // a `cd` line has started
    bool may_fail;              // ... and it started with '-'
    uint32_t off;               // the next line's offset
    unsigned next;              // its number
    unsigned at;                // the number of the line running
    char cwd[SHELL_PATH_MAX];   // the script's working directory
    char cmd[24];               // the running line's command, for messages
    char path[SCRIPT_PATH_MAX];
    char name[64];              // the file as typed, for messages
};

// Every script running now, in any shell, nested ones included: their working directories are
// in use, even between steps, when a shell's own cwd is the prompt's (#784).
static script_t *live;

const char *script_cwd_nth(unsigned i, const shell_t **sh) {
    for (script_t *j = live; j; j = j->live_next)
        if (!i--) {
            *sh = j->owner;
            return j->cwd;      // while a line steps, the shell's own (swapped): in use too
        }
    return NULL;
}

// A line read: its text (NUL-terminated in `buf`), or why not: about the file (LINE_ERROR), or
// about this line (LINE_BAD: too long).
typedef enum { LINE_OK, LINE_END, LINE_ERROR, LINE_BAD } line_read_t;

// Field by field: the structure has padding, whose bytes say nothing.
static bool same_file(const script_id_t *a, const script_id_t *b) {
    return a->card == b->card && a->ino == b->ino && a->gen == b->gen && a->size == b->size &&
           a->mtime == b->mtime && a->mtime_nsec == b->mtime_nsec && a->owner == b->owner &&
           a->mode == b->mode;
}

static line_read_t read_line(script_t *j, char *buf, const char **why) {
    script_id_t id;
    int n = j->fs->read_at(j->owner, j->path, j->off, buf, READ_LEN, &id, why);
    if (n < 0)
        return LINE_ERROR;
    if (!j->have_id) {
        j->have_id = true;              // the first read
        j->id = id;
        if (id.size > SCRIPT_SIZE_MAX) {
            *why = "over 16 KB: not run";
            return LINE_ERROR;
        }
    } else if (!same_file(&id, &j->id)) {
        *why = j->checking ? "the script changed while it was being checked"
                           : "the script changed while running";
        return LINE_ERROR;
    }
    if (n == 0)
        return LINE_END;
    size_t len = (size_t)n;
    char *nl = memchr(buf, '\n', len);
    if (nl) {
        len = (size_t)(nl - buf);
        j->off += (uint32_t)len + 1;
    } else if (len < READ_LEN) {        // the last line, without a newline
        j->off += (uint32_t)len;
    } else {
        *why = "line over 256 bytes";
        return LINE_BAD;
    }
    if (memchr(buf, '\0', len)) {
        *why = "a control character in the line";
        return LINE_BAD;
    }
    if (len && buf[len - 1] == '\r')
        len--;
    if (len > SHELL_LINE_MAX) {
        *why = "line over 256 bytes";
        return LINE_BAD;
    }
    buf[len] = '\0';
    return LINE_OK;
}

// What a line is: nothing to run (blank, a comment), or its command line in *cmd (inside `buf`),
// checked; NULL, or why it can't run. `cwd_unsure`: a `cd` came before, so a relative path naming
// a script can't be looked up (shell_sub_check()). Called with the script's working directory
// swapped in, which is where the line runs.
static const char *parse_line(shell_t *sh, char *buf, char **cmd, bool *may_fail, bool cwd_unsure,
                              char *why, size_t size) {
    *cmd = NULL;
    *may_fail = false;
    for (char *p = buf; *p; p++) {
        if (*p == '\t')
            *p = ' ';
        else if ((unsigned char)*p < 0x20 || *p == 0x7f)
            return "a control character in the line";
    }
    char *p = buf;
    while (*p == ' ')
        p++;
    if (!*p || *p == '#')
        return NULL;
    if (*p == '-') {
        *may_fail = true;
        p++;
        while (*p == ' ')
            p++;
        if (!*p)
            return "nothing after -";
    }
    char *end = p + strlen(p);
    while (end > p && end[-1] == ' ')
        *--end = '\0';
    const char *bad = shell_sub_check(sh, p, cwd_unsure, why, size);
    if (bad)
        return bad;
    *cmd = p;
    return NULL;
}

// A `cd` line: the words after it are the new directory's, and later lines run there.
static bool is_cd(const char *cmd) {
    return !strncmp(cmd, "cd", 2) && (cmd[2] == ' ' || !cmd[2]);
}

static void cwd_swap(shell_t *sh, script_t *j) {
    char tmp[SHELL_PATH_MAX];
    memcpy(tmp, sh->cwd, sizeof(tmp));
    memcpy(sh->cwd, j->cwd, sizeof(tmp));
    memcpy(j->cwd, tmp, sizeof(tmp));
}

typedef enum { END_OK, END_FAILED, END_CUT } end_t;    // CUT: what the script printed isn't all of it

static bool script_end(shell_t *sh, script_t *j, end_t how) {
    if (how == END_CUT)
        shell_job_failed(sh);
    else if (how == END_FAILED)
        shell_job_failed_whole(sh);
    for (script_t **p = &live; *p; p = &(*p)->live_next)
        if (*p == j) {
            *p = j->live_next;
            break;
        }
    heap_release(HEAP_SHELL, j);
    return false;
}

// The check: SCRIPT_CHECK_STEP lines a pass; at the end the lines run from the first.
static bool check_step(shell_t *sh, script_t *j) {
    char buf[READ_LEN + 1], why[96];
    for (int i = 0; i < SCRIPT_CHECK_STEP; i++) {
        const char *bad = NULL;
        line_read_t r = read_line(j, buf, &bad);
        if (r == LINE_END) {
            j->checking = false;
            j->off = 0;
            j->next = 1;
            return true;
        }
        if (r == LINE_OK) {
            char *cmd;
            bool may_fail;
            cwd_swap(sh, j);            // the lines run in the script's directory: so is the check
            bad = parse_line(sh, buf, &cmd, &may_fail, j->cd_seen, why, sizeof(why));
            cwd_swap(sh, j);
            if (!bad && cmd && is_cd(cmd))
                j->cd_seen = true;
        }
        if (bad) {
            if (r == LINE_ERROR)
                shell_eprintf(sh, "sh: %s: %s; nothing ran\n", j->name, bad);
            else
                shell_eprintf(sh, "sh: %s:%u: %s; nothing ran\n", j->name, j->next, bad);
            return script_end(sh, j, END_CUT);
        }
        j->next++;
    }
    return true;
}

// What became of the line: on to the next, or the script's end.
static bool line_result(shell_t *sh, script_t *j, shell_sub_result_t r) {
    j->line_runs = r == SHELL_SUB_RUNS;
    switch (r) {
    case SHELL_SUB_RUNS:
    case SHELL_SUB_DONE:
        return true;
    case SHELL_SUB_FAILED:
        if (j->may_fail)
            return true;
        shell_eprintf(sh, "sh: %s:%u: %s failed; stopped\n", j->name, j->at, j->cmd);
        break;
    case SHELL_SUB_ASKED:
        shell_eprintf(sh, "sh: %s:%u: %s asks a question; stopped\n", j->name, j->at, j->cmd);
        break;
    case SHELL_SUB_SCREEN:
        shell_eprintf(sh, "sh: %s:%u: %s needs the screen; stopped\n", j->name, j->at, j->cmd);
        break;
    }
    return script_end(sh, j, j->sub.cut ? END_CUT : END_FAILED);
}

// The next command line: read, checked again and started. Blank lines and comments are passed
// SCRIPT_CHECK_STEP a pass at most, as the check reads them.
static bool start_next(shell_t *sh, script_t *j) {
    char buf[READ_LEN + 1], why[96];
    for (int i = 0; i < SCRIPT_CHECK_STEP; i++) {
        const char *bad = NULL;
        unsigned no = j->next;
        line_read_t r = read_line(j, buf, &bad);
        if (r == LINE_END)
            return script_end(sh, j, END_OK);
        char *cmd = NULL;
        bool may_fail = false;
        if (r == LINE_OK) {
            cwd_swap(sh, j);            // where the line runs, which is where a path leads
            bad = parse_line(sh, buf, &cmd, &may_fail, false, why, sizeof(why));
            // After a `cd` the check passed a relative path unlooked-at: if only that is wrong
            // (the loose check passes) it is the line's own failure, not a changed file.
            bool path_only = bad && j->cd_run &&
                             !parse_line(sh, buf, &cmd, &may_fail, true, why, sizeof(why));
            cwd_swap(sh, j);
            if (path_only) {
                shell_eprintf(sh, "sh: %s:%u: %s; stopped\n", j->name, no, bad);
                return script_end(sh, j, END_FAILED);
            }
        }
        if (bad && r == LINE_ERROR) {
            shell_eprintf(sh, "sh: %s: %s; stopped at line %u\n", j->name, bad, no);
            return script_end(sh, j, END_CUT);
        }
        if (bad) {                      // it passed the check: the file isn't what was checked
            shell_eprintf(sh, "sh: %s:%u: the script changed while running; stopped\n",
                          j->name, no);
            return script_end(sh, j, END_CUT);
        }
        j->next++;
        if (!cmd)
            continue;                   // blank, or a comment
        j->at = no;
        j->may_fail = may_fail;
        if (is_cd(cmd))
            j->cd_run = true;
        size_t n = strcspn(cmd, " |>");
        if (n >= sizeof(j->cmd))
            n = sizeof(j->cmd) - 1;
        snprintf(j->cmd, sizeof(j->cmd), "%.*s", (int)n, cmd);
        cwd_swap(sh, j);
        shell_sub_result_t res = shell_sub_start(sh, &j->sub, cmd);
        cwd_swap(sh, j);
        return line_result(sh, j, res);
    }
    return true;                        // on from the next line in the next pass
}

static bool script_step(shell_t *sh, void *arg, bool cancel) {
    script_t *j = arg;
    if (cancel) {
        if (j->line_runs) {
            cwd_swap(sh, j);
            shell_sub_step(sh, &j->sub, true);
            cwd_swap(sh, j);
        }
        if (j->checking)
            shell_eprintf(sh, "sh: %s: stopped (%s); nothing ran\n", j->name,
                          shell_stop_reason(sh));
        else
            shell_eprintf(sh, "sh: %s:%u: stopped (%s)\n", j->name, j->at,
                          shell_stop_reason(sh));
        return script_end(sh, j, END_CUT);
    }
    if (j->checking)
        return check_step(sh, j);
    if (!j->line_runs)
        return start_next(sh, j);
    cwd_swap(sh, j);
    shell_sub_result_t r = shell_sub_step(sh, &j->sub, false);
    cwd_swap(sh, j);
    return line_result(sh, j, r);
}

void script_command(shell_t *sh, int argc, char **argv, const script_fs_t *fs) {
    if (argc != 2 || !*argv[1]) {
        shell_eprintf(sh, "usage: sh <file>\n");
        shell_job_misused(sh);
        return;
    }
    unsigned depth = shell_sub_depth(sh);
    if (depth >= SCRIPT_DEPTH_MAX) {
        shell_eprintf(sh, "sh: %s: scripts run scripts %d deep at most\n", argv[1],
                      SCRIPT_DEPTH_MAX);
        shell_job_failed(sh);
        return;
    }
    script_t *j = heap_zalloc(HEAP_SHELL, sizeof(*j));
    if (!j) {
        shell_eprintf(sh, "sh: out of memory\n");
        shell_job_failed(sh);
        return;
    }
    if (!fs->resolve(sh, argv[1], j->path, sizeof(j->path))) {
        heap_release(HEAP_SHELL, j);
        shell_job_failed(sh);
        return;
    }
    j->fs = fs;
    j->sub.depth = depth + 1;
    j->checking = true;
    j->next = 1;
    memcpy(j->cwd, sh->cwd, sizeof(j->cwd));
    snprintf(j->name, sizeof(j->name), "%s", argv[1]);
    j->owner = sh;
    j->live_next = live;
    live = j;
    shell_run_job(sh, script_step, j);
}
