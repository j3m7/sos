// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The tasks fill in a row each (core1_row()); what of it whom is shown, and how, is decided here alone.

#include "shell/ps_cmd.h"

#include <stdio.h>
#include <string.h>

#include "chat/chat.h"
#include "core/core1.h"
#include "core/utf8cut.h"
#if SOS_HAVE_FILES
#include "cron/cron.h"
#endif
#include "script/script_opts.h"
#include "script/script_rights.h"
#include "ssh/sshd.h"

enum { ID, USER, WHERE, STATE, AGE, CPU, MEMORY, COLUMNS };     // and WHAT, which is as wide as it is

typedef struct {
    char at[COLUMNS][24];
} cells_t;

static const struct { char name[8]; bool right; } head[COLUMNS] = {
    [ID] = {"ID", true},   [USER] = {"USER", false}, [WHERE] = {"WHERE", false},  [STATE] = {"STATE", false},
    [AGE] = {"AGE", true}, [CPU] = {"CPU", true},    [MEMORY] = {"MEMORY", true},
};

// The shell as `who` names it, and which job of that shell it is.
static void where_text(const core1_row_t *r, char *to, size_t cap) {
    unsigned n;
#if SOS_HAVE_FILES
    if (r->cron || cron_is_runner(r->shell)) {
        snprintf(to, cap, "cron");
        return;
    }
#endif
    if (!r->shell)
        snprintf(to, cap, "-");
    else if (chat_slot(r->shell, &n))
        snprintf(to, cap, "%u", n);
    else if ((n = sshd_detached_number(r->shell)) != 0)
        snprintf(to, cap, "d%u", n);
    else
        snprintf(to, cap, "-");
    unsigned job = r->shell ? shell_job_number(r->shell, r->line) : 0;
    size_t len = strlen(to);
    if (job)
        snprintf(to + len, cap - len, " %%%u", job);
}

static void age_text(uint32_t s, char *to, size_t cap) {
    if (s < 60)
        snprintf(to, cap, "%lus", (unsigned long)s);
    else if (s < 3600)
        snprintf(to, cap, "%lum", (unsigned long)(s / 60));
    else if (s < 86400)
        snprintf(to, cap, "%luh%02lum", (unsigned long)(s / 3600), (unsigned long)(s / 60 % 60));
    else
        snprintf(to, cap, "%lud%02luh", (unsigned long)(s / 86400), (unsigned long)(s / 3600 % 24));
}

static void cpu_text(uint64_t us, char *to, size_t cap) {
    uint32_t s = (uint32_t)(us / 1000000);
    if (s < 60)
        snprintf(to, cap, "%lu.%lus", (unsigned long)s, (unsigned long)(us / 100000 % 10));
    else if (s < 3600)
        snprintf(to, cap, "%lum%02lus", (unsigned long)(s / 60), (unsigned long)(s % 60));
    else
        age_text(s, to, cap);
}

static void cells(const core1_row_t *r, cells_t *c) {
    static const char state[][9] = {[CORE1_ROW_RUNS] = "runs", [CORE1_ROW_WAITS] = "waits", [CORE1_ROW_ASKS] = "asks",
                                    [CORE1_ROW_STOPPING] = "stopping", [CORE1_ROW_ENDS] = "ends"};
    const size_t cap = sizeof c->at[0];
    snprintf(c->at[ID], cap, "%lu", (unsigned long)r->id);
    snprintf(c->at[USER], cap, "%s", r->user && r->user[0] ? r->user : shell_user_is_root(r->uid) ? "root" : "nobody");
    where_text(r, c->at[WHERE], cap);
    snprintf(c->at[STATE], cap, "%s", state[r->state]);
    age_text(r->age_s, c->at[AGE], cap);
    cpu_text(r->cpu_us, c->at[CPU], cap);
    if (r->mem_bytes)
        script_opts_size_text(r->mem_bytes, c->at[MEMORY], (unsigned)cap);
    else
        snprintf(c->at[MEMORY], cap, "-");
}

static void widen(const cells_t *c, unsigned width[COLUMNS]) {
    for (unsigned i = 0; i < COLUMNS; i++)
        if (strlen(c->at[i]) > width[i])
            width[i] = (unsigned)strlen(c->at[i]);
}

static void line(shell_t *sh, const cells_t *c, const unsigned width[COLUMNS], const char *what, size_t len) {
    for (unsigned i = 0; i < COLUMNS; i++)
        shell_printf(sh, "%*s  ", head[i].right ? (int)width[i] : -(int)width[i], c->at[i]);
    shell_printf(sh, "%.*s\n", (int)len, what);
}

// A name may hold any byte: a newline in it would look like another row.
static void one_line(char *what) {
    for (; *what; what++)
        if ((unsigned char)*what < 0x20 || *what == 0x7f)
            *what = '?';
}

void ps_command(shell_t *sh, int argc, char **argv) {
    (void)argv;
    if (argc > 1) {
        shell_eprintf(sh, "usage: ps\n");
        shell_job_failed(sh);
        return;
    }
    core1_row_t r;
    cells_t c;
    unsigned width[COLUMNS] = {0}, n = 0, used = 0;
    while (core1_row(n, &r)) {
        cells(&r, &c);
        widen(&c, width);
        n++;
    }
    if (!n) {
        shell_printf(sh, "nothing runs (a shell's background commands: 'jobs')\n");
        return;
    }
    for (unsigned i = 0; i < COLUMNS; i++)
        snprintf(c.at[i], sizeof c.at[i], "%.7s", head[i].name);
    widen(&c, width);
    for (unsigned i = 0; i < COLUMNS; i++)
        used += width[i] + 2;
    line(sh, &c, width, "WHAT", 4);
    // The last column of the terminal stays free: text there would make some of them begin a new line.
    size_t most = SIZE_MAX;
    if (shell_has_terminal(sh) && !shell_output_piped(sh)) {
        unsigned columns = shell_width(sh);
        most = columns > used + 1 ? columns - used - 1 : 1;
    }
    for (unsigned i = 0; core1_row(i, &r); i++) {
        cells(&r, &c);
        one_line(r.what);
        const char *what = script_may_control(sh, r.uid) ? r.what : "-";
        size_t len = strlen(what);
        line(sh, &c, width, what, len > most ? utf8_cut(what, len, most) : len);
    }
}
