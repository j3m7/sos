// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The tasks fill in a row each (core1_row()); what of it whom is shown, and how, is decided here alone.

#include "shell/ps_cmd.h"

#include <stdio.h>
#include <string.h>

#include "chat/chat.h"
#include "core/core1.h"
#include "core/heaptag.h"
#include "core/runid.h"
#include "core/utf8cut.h"
#if SOS_HAVE_FILES
#include "cron/cron.h"
#endif
#include "script/script_opts.h"
#include "script/script_rights.h"
#include "shell/termtext.h"
#include "ssh/sshd.h"

enum { ID, USER, WHERE, STATE, AGE, CPU, MEMORY, COLUMNS };     // and WHAT, which is as wide as it is

typedef struct {
    char at[COLUMNS][32];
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

const char *ps_user(const core1_row_t *r) {
    return r->user && r->user[0] ? r->user : shell_user_is_root(r->uid) ? "root" : "nobody";
}

// To two digits: "7", "85", "470" and KB, "1.3", "12" and MB. That is enough, and no finer for others to watch.
static const char *round_text(uint32_t bytes, char *to, size_t cap) {
    uint32_t kb = bytes / 1024 + (bytes % 1024 >= 512), tenths = (kb * 10 + 512) / 1024;
    if (kb < 100)
        snprintf(to, cap, "%lu", (unsigned long)(kb ? kb : 1));
    else if (kb < 995)
        snprintf(to, cap, "%lu", (unsigned long)((kb + 5) / 10 * 10));
    else if (tenths < 100)
        snprintf(to, cap, "%lu.%lu", (unsigned long)(tenths / 10), (unsigned long)(tenths % 10));
    else
        snprintf(to, cap, "%lu", (unsigned long)((kb + 512) / 1024));
    return kb < 995 ? "KB" : "MB";
}

// Who sees how much of its memory a program uses, which moves with what it does: everybody, as elsewhere. Only here is it decided.
static bool shows_use(const shell_t *sh, const core1_row_t *r) {
    (void)sh, (void)r;
    return true;
}

// "1.1 of 4.0 MB", "85 KB of 4.0 MB".
static void use_text(const core1_row_t *r, char *to, size_t cap) {
    char used[8], given[8];
    const char *u = round_text(r->used_bytes, used, sizeof used), *g = round_text(r->mem_bytes, given, sizeof given);
    snprintf(to, cap, "%s%s%s of %s %s", used, strcmp(u, g) ? " " : "", strcmp(u, g) ? u : "", given, g);
}

static void cells(const shell_t *sh, const core1_row_t *r, cells_t *c) {
    static const char state[][9] = {[CORE1_ROW_RUNS] = "runs", [CORE1_ROW_WAITS] = "waits", [CORE1_ROW_ASKS] = "asks",
                                    [CORE1_ROW_STOPPING] = "stopping", [CORE1_ROW_ENDS] = "ends"};
    const size_t cap = sizeof c->at[0];
    snprintf(c->at[ID], cap, "%lu", (unsigned long)r->id);
    snprintf(c->at[USER], cap, "%s", ps_user(r));
    where_text(r, c->at[WHERE], cap);
    snprintf(c->at[STATE], cap, "%s", state[r->state]);
    age_text(r->age_s, c->at[AGE], cap);
    cpu_text(r->cpu_us, c->at[CPU], cap);
    if (r->mem_bytes && r->used_bytes && shows_use(sh, r))
        use_text(r, c->at[MEMORY], cap);
    else if (r->mem_bytes)
        script_opts_size_text(r->mem_bytes, c->at[MEMORY], (unsigned)cap);
    else
        snprintf(c->at[MEMORY], cap, "-");
    if (r->slow_stack) {
        size_t len = strlen(c->at[MEMORY]);
        snprintf(c->at[MEMORY] + len, cap - len, " slow stack");
    }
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

// Everybody may see what runs by its name; its path and arguments are for who started it, and root
// (docs/design/ps-kill.md §4).
static void name_only(core1_row_t *r) {
    size_t len = strlen(r->what), at = r->name_at < len ? r->name_at : len;
    size_t n = r->name_len < len - at ? r->name_len : len - at;
    if (!n) {
        strcpy(r->what, "-");
        return;
    }
    memmove(r->what, r->what + at, n);
    r->what[n] = '\0';
}

// A name may hold any byte: a newline in it would look like another row.
static void one_line(core1_row_t *r) {
    termtext_line(r->what, sizeof r->what - 1, r->what);
}

static void list(shell_t *sh) {
    core1_row_t r;
    cells_t c;
    unsigned width[COLUMNS] = {0}, n = 0, used = 0;
    while (core1_row(n, &r)) {
        cells(sh, &r, &c);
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
        cells(sh, &r, &c);
        if (!script_may_control(sh, r.uid))
            name_only(&r);
        one_line(&r);
        size_t len = strlen(r.what);
        line(sh, &c, width, r.what, len > most ? utf8_cut(r.what, len, most) : len);
    }
}

typedef struct {
    unsigned next, again;
    uint32_t last;                      // the ID of the one before `next`
} looks_t;

// A look at one of them in each step, then the list: a look takes up to 2.5 ms. When one ends meanwhile the others move up, and it
// begins again, a few times at most.
static bool look_step(shell_t *sh, void *arg, bool cancel) {
    looks_t *l = arg;
    core1_row_t r;
    if (!cancel && l->next && l->again < 4 && (!core1_row(l->next - 1, &r) || r.id != l->last)) {
        l->again++;
        l->next = 0;
    }
    if (!cancel && core1_row(l->next, &r)) {
        if (r.looks)
            core1_row_look(l->next);
        l->next++;
        l->last = r.id;
        return true;
    }
    heap_release(HEAP_SHELL, l);
    if (!cancel)
        list(sh);
    return false;
}

void ps_command(shell_t *sh, int argc, char **argv) {
    // `ps aux`, `ps -ef`: everything there is, which is what it shows anyway.
    for (int i = 1; i < argc; i++) {
        const char *w = argv[i] + (argv[i][0] == '-');
        if ((*w && !w[strspn(w, "aAefuxw")]) || (i == argc - 1 && !strcmp(argv[i], "--")))
            continue;
        shell_eprintf(sh, "ps: %.40s: unknown option\nusage: ps\n", argv[i]);
        shell_job_misused(sh);
        return;
    }
    core1_row_t r;
    bool looks = false;
    for (unsigned i = 0; core1_row(i, &r); i++)
        looks |= r.looks;
    looks_t *l = looks ? heap_zalloc(HEAP_SHELL, sizeof *l) : NULL;
    if (l)
        shell_run_job(sh, look_step, l);
    else
        list(sh);                       // without memory for it, what was seen before
}

uint32_t shell_job_runid(const shell_t *sh, unsigned job) {
    core1_row_t r;
    for (unsigned i = 0; core1_row(i, &r); i++)
        if (r.shell == sh && shell_job_number(sh, r.line) == job)
            return r.id;
    return 0;
}

// --- `kill` -------------------------------------------------------------------------------------------------------

// A whole number without a sign or a 0 in front; 0: it isn't one. One too large for an ID is nobody's.
static uint32_t id_of(const char *s) {
    uint32_t n = 0;
    if (*s == '0')
        return 0;
    for (; *s >= '0' && *s <= '9'; s++)
        n = n > (UINT32_MAX - 9) / 10 ? UINT32_MAX : n * 10 + (uint32_t)(*s - '0');
    return *s ? 0 : n;
}

static void kill_one(shell_t *sh, uint32_t id) {
    core1_row_t r;
    const char *why;
    for (unsigned i = 0; core1_row(i, &r); i++)
        if (r.id == id)
            goto found;
    if (id < RUNID_FIRST)
        shell_eprintf(sh, "kill: no program %lu; for job %lu of this shell: kill %%%lu\n", (unsigned long)id,
                      (unsigned long)id, (unsigned long)id);
    else
        shell_eprintf(sh, "kill: no program %lu ('ps')\n", (unsigned long)id);
    shell_job_failed(sh);
    return;
found:
    if (!script_may_control(sh, r.uid)) {
        shell_eprintf(sh, "kill: %lu was started by %s: only they and root may stop it\n", (unsigned long)id, ps_user(&r));
        shell_job_failed(sh);
        return;
    }
    one_line(&r);
    if ((why = core1_kill(id)) != NULL) {
        shell_eprintf(sh, "kill: %lu %s goes on: %s\n", (unsigned long)id, r.what, why);
        shell_job_failed(sh);
        return;
    }
    shell_eprintf(sh, "stopping %lu %s\n", (unsigned long)id, r.what);
}

void kill_command(shell_t *sh, int argc, char **argv) {
    // There are no signals: what Linux has for "end" and "end at once" is what kill does anyway.
    static const char *const ends[] = {"-9", "-KILL", "-15", "-TERM"};
    int first = 1;
    for (unsigned k = 0; argc > 2 && k < sizeof(ends) / sizeof(ends[0]); k++)
        if (!strcmp(argv[1], ends[k]))
            first = 2;
    if (argc == first + 1 && argv[first][0] == '%') {
        argv[first - 1] = argv[0];              // (its messages name the command)
        shell_kill_command(sh, 2, argv + first - 1);
        return;
    }
    bool good = argc > 1;
    for (int i = first; i < argc && good; i++)      // all of them first: a wrong word stops nothing
        good = id_of(argv[i]) != 0;
    if (!good) {
        if (argc > 1 && argv[1][0] == '-')
            shell_eprintf(sh, "kill: there are no signals: a program or script that doesn't end when asked is cut off\n");
        shell_eprintf(sh, "usage: kill <id>...  ('ps')\n       kill %%<n>    ('jobs')\n");
        shell_job_misused(sh);
        return;
    }
    for (int i = first; i < argc; i++)
        kill_one(sh, id_of(argv[i]));
}
