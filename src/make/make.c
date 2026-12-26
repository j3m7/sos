// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See make.h.

#include "make/make.h"

#include <stdio.h>
#include <string.h>

#include "core/heaptag.h"
#include "make/makefile.h"
#include "shell/script.h"
#include "shell/words.h"

#define LOOKS 8                         // files looked at in one pass
#define SCRATCH (SHELL_LINE_MAX + 1)
#define CLEAN_WAIT_US 30000000u         // how long a stopped program may keep its file
#define CLEAN_AGAIN_US 50000u
#define FUTURE_S 2

enum { ST_NEW, ST_OPEN, ST_DONE };      // mk_file_t.state

// A target that may be half-written: what it was before its recipe.
typedef struct clean {
    struct clean *next;
    const make_fs_t *fs;
    const void *who;
    make_stat_t was;
    int64_t began;                      // the second its recipe began in
    uint64_t until_us, next_us;
    char path[SCRIPT_PATH_MAX];
} clean_t;

typedef enum { AT_WAIT, AT_WALK, AT_RECIPE, AT_CLEAN } at_t;

typedef struct make {
    struct make *live_next;
    const shell_t *owner;
    shell_sub_t sub;
    const make_fs_t *fs;
    const void *who;
    mk_t *mk;
    clean_t *clean;
    at_t at;
    bool dry, all;                      // -n, -B
    bool line_runs, may_fail;
    bool ran;                           // something was made for this goal
    bool warned;                        // a file from the future
    bool have_now;
    int64_t now;                        // ... at the start, or when it was last asked
    int64_t began;                      // the second the recipe began in; INT64_MAX: no clock
    mk_file_t *cur;                     // the file being walked, or made
    const mk_line_t *next;              // its recipe's next line
    unsigned line;                      // the running one's
    mk_file_t *goals[SHELL_WORDS_MAX];
    unsigned ngoals, goal;              // how many, and the one being made
    char file[64];                      // the Makefile as typed, for messages
    char cwd[SHELL_PATH_MAX];           // where make works
    char line_cwd[SHELL_PATH_MAX];      // the line's; the shell's own while the line is stepped
    char path[SCRIPT_PATH_MAX];
    char scratch[SCRATCH];
    char why[128];
} make_t;

static make_t *live;
static clean_t *cleaning;               // runs that were stopped

const char *make_cwd_nth(unsigned i, const shell_t **sh) {
    for (make_t *j = live; j; j = j->live_next, i -= 2)
        if (i < 2) {
            *sh = j->owner;
            return i ? j->line_cwd : j->cwd;
        }
    return NULL;
}

// --- a half-written target ---------------------------------------------------------------------

// True when it is dealt with; *said is why it was kept, "" if it is gone, NULL if there was nothing to do.
static bool clean_step(clean_t *c, const char **said) {
    *said = NULL;
    uint64_t now = c->fs->us();
    if (now < c->next_us)
        return false;
    c->next_us = now + CLEAN_AGAIN_US;
    bool late = now >= c->until_us;
    if (c->fs->stopping() && !late)
        return false;
    make_stat_t st;
    const char *why = c->fs->look(c->who, c->path, &st);
    if (why) {
        *said = why;
        return true;
    }
    if (!st.exists || !st.is_file || (c->was.exists && st.ino == c->was.ino && st.gen == c->was.gen &&
                                      st.size == c->was.size && st.mtime == c->was.mtime && st.mtime < c->began))
        return true;
    switch (c->fs->remove(c->who, c->path, &why)) {
    case MAKE_GONE:
        *said = "";
        return true;
    case MAKE_BUSY:
        if (!late)
            return false;
        break;
    case MAKE_KEPT:
        break;
    }
    *said = why;
    return true;
}

void make_poll(void) {
    for (clean_t **p = &cleaning; *p;) {
        clean_t *c = *p;
        const char *said;
        if (!clean_step(c, &said)) {
            p = &c->next;
            continue;
        }
        if (said)
            c->fs->note(c->path, *said ? said : NULL);
        *p = c->next;
        heap_release(HEAP_SHELL, c);
    }
}

// --- the end -----------------------------------------------------------------------------------

static bool end(shell_t *sh, make_t *j, bool failed) {
    if (failed)
        shell_job_failed(sh);
    for (make_t **p = &live; *p; p = &(*p)->live_next)
        if (*p == j) {
            *p = j->live_next;
            break;
        }
    mk_free(j->mk);
    heap_release(HEAP_SHELL, j->clean);
    heap_release(HEAP_SHELL, j);
    return false;
}

static bool bad_makefile(shell_t *sh, make_t *j) {
    if (mk_why_line(j->mk))
        shell_eprintf(sh, "make: %s:%u: %s\n", j->file, mk_why_line(j->mk), mk_why(j->mk));
    else
        shell_eprintf(sh, "make: %s\n", mk_why(j->mk));
    return end(sh, j, true);
}

// --- the walk ----------------------------------------------------------------------------------

static bool look_at(make_t *j, const char *name, make_stat_t *st, const char **why) {
    if (!j->fs->resolve(j->cwd, name, j->path, sizeof(j->path)))
        *why = "path too long";
    else
        *why = j->fs->look(j->who, j->path, st);
    return !*why;
}

// What the card says of `f`, once; again after its recipe.
static bool look(shell_t *sh, make_t *j, mk_file_t *f) {
    make_stat_t st = {0};
    const char *why;
    f->looked = true;
    if (f->phony)
        return true;
    if (!look_at(j, f->name, &st, &why)) {
        shell_eprintf(sh, "make: %s: %s\n", f->name, why);
        return false;
    }
    f->exists = st.exists;
    f->is_file = st.is_file;
    f->ino = st.ino;
    f->gen = st.gen;
    f->size = st.size;
    f->mtime = st.mtime;
    if (st.exists && j->have_now && st.mtime > j->now + FUTURE_S && !j->warned) {
        int64_t now;                    // the run may have taken hours
        if (j->fs->now(&now))
            j->now = now;
        if (st.mtime > j->now + FUTURE_S) {
            j->warned = true;
            shell_eprintf(sh, "make: warning: %s is dated in the future: what is made may be incomplete\n",
                          f->name);
        }
    }
    return true;
}

// Finds the pattern rule for `f`, which has no recipe: the one with the shortest stem, of those the
// first, whose files are all there or have rules. False after an error.
static bool find_pattern(shell_t *sh, make_t *j, mk_file_t *f) {
    const mk_pattern_t *best = NULL;
    size_t best_stem = 0;
    char name[MK_NAME_MAX + 1];
    for (const mk_pattern_t *p = mk_patterns(j->mk); p; p = p->next) {
        size_t stem = mk_stem(p, f->name);
        if (!stem || (best && stem >= best_stem))
            continue;
        bool all = true;
        for (const mk_name_t *d = p->deps; d && all; d = d->next) {
            all = mk_dep_name(p, d, f->name, name, sizeof(name));
            if (!all)
                break;
            mk_file_t *known = mk_file(j->mk, name);
            if (!known) {
                bad_makefile(sh, j);
                return false;
            }
            if (!known->target && !known->looked && !look(sh, j, known)) {
                end(sh, j, true);
                return false;
            }
            all = known->target || known->exists;
        }
        if (all) {
            best = p;
            best_stem = stem;
        }
    }
    if (best && !mk_apply(j->mk, best, f)) {
        bad_makefile(sh, j);
        return false;
    }
    return true;
}

// A rule without a recipe is right for a name that stands for others (`all: prog`), but one like
// `main.o: main.c` leaves the recipe to GNU make's own rules, which this make hasn't.
static bool wants_built_in(const mk_file_t *f) {
    size_t n = strlen(f->name);
    if (n > 2 && !strcmp(f->name + n - 2, ".o"))
        return true;
    const char *slash = strrchr(f->name, '/'), *dot = strrchr(f->name, '.');
    size_t stem = dot && dot != f->name && (!slash || dot > slash + 1) ? (size_t)(dot - f->name) : n;
    for (const mk_dep_t *d = f->deps; d; d = d->next)
        if (d->file != f && !strncmp(d->file->name, f->name, stem) && d->file->name[stem] == '.' &&
            !strchr(d->file->name + stem, '/'))
            return true;
    return false;
}

static bool open_file(shell_t *sh, make_t *j, mk_file_t *f) {
    f->state = ST_OPEN;
    if (!f->looked && !look(sh, j, f))
        return end(sh, j, true);
    if (!f->has_recipe && !f->phony) {
        if (!find_pattern(sh, j, f))
            return false;
        if (!f->has_recipe && !f->target && !f->exists) {
            if (f->parent)
                shell_eprintf(sh, "make: no rule makes %s, which %s needs\n", f->name, f->parent->name);
            else
                shell_eprintf(sh, "make: no rule makes %s\n", f->name);
            return end(sh, j, true);
        }
        if (!f->has_recipe && f->target && wants_built_in(f)) {
            shell_eprintf(sh, "make: %s:%u: %s has no recipe, and this make has no rules of its own\n",
                          j->file, f->line, f->name);
            return end(sh, j, true);
        }
    }
    f->at = f->deps;
    return true;
}

static bool must_make(const make_t *j, const mk_file_t *f) {
    if (j->all || f->phony || !f->exists)
        return true;
    for (const mk_dep_t *d = f->deps; d; d = d->next) {
        const mk_file_t *x = d->file;
        // Made in this run and of the same second as f: later than f all the same.
        if (!x->exists || x->mtime > f->mtime || (x->changed && x->mtime == f->mtime))
            return true;
    }
    return false;
}

// `f` is up to date, or as good as it gets: back to who needs it.
static bool done_with(shell_t *sh, make_t *j, mk_file_t *f) {
    f->state = ST_DONE;
    j->cur = f->parent;
    if (j->cur)
        return true;
    if (!j->ran) {
        if (f->has_recipe && !f->phony)
            shell_printf(sh, "make: %s is up to date\n", f->name);
        else
            shell_printf(sh, "make: nothing to do for %s\n", f->name);
    }
    j->goal++;
    j->ran = false;
    return true;
}

// The recipe's line at `l`, ready for the shell in *cmd, or "" if there is nothing in it.
static bool ready_line(shell_t *sh, make_t *j, const mk_line_t *l, const char **cmd, bool *hush,
                       bool *may_fail) {
    *hush = *may_fail = false;
    char *s = mk_expand_line(j->mk, j->cur, l);
    if (!s) {
        bad_makefile(sh, j);
        return false;
    }
    for (;; s++) {
        if (*s == '@')
            *hush = true;
        else if (*s == '-')
            *may_fail = true;
        else if (*s != ' ' && *s != '\t')
            break;
    }
    const char *why = NULL;
    bool comment = *s == '#';
    if (*s == '+')
        why = "+ before a line isn't known here";
    else if (!comment)
        why = mk_shell_line(s);
    size_t n = strlen(s);
    while (n && s[n - 1] == ' ' && (n < 2 || s[n - 2] != '\\'))
        s[--n] = '\0';
    if (!why && !comment && n > SHELL_LINE_MAX) {
        snprintf(j->why, sizeof(j->why), "the line has %u bytes, the shell takes %d: put options into a file "
                 "(cc @file)", (unsigned)n, SHELL_LINE_MAX);
        why = j->why;
    }
    if (why) {
        shell_eprintf(sh, "make: %s:%u: %s\n", j->file, l->line, why);
        end(sh, j, true);
        return false;
    }
    *cmd = comment ? "" : s;
    return true;
}

static bool start_recipe(shell_t *sh, make_t *j, mk_file_t *f) {
    const char *cmd;
    bool hush, may_fail;
    for (const mk_line_t *l = f->recipe; l; l = l->next)
        if (!ready_line(sh, j, l, &cmd, &hush, &may_fail))
            return false;
    j->next = f->recipe;
    j->line = f->recipe->line;
    j->at = AT_RECIPE;
    if (!j->fs->now(&j->began))
        j->began = INT64_MAX;
    if (!j->dry && !f->phony) {
        *j->clean = (clean_t){.fs = j->fs, .who = j->who, .began = j->began,
                              .was = {f->exists, f->is_file, f->ino, f->gen, f->size, f->mtime}};
        if (!j->fs->resolve(j->cwd, f->name, j->clean->path, sizeof(j->clean->path))) {
            shell_eprintf(sh, "make: %s: path too long\n", f->name);
            return end(sh, j, true);
        }
    }
    return true;
}

static bool walk(shell_t *sh, make_t *j) {
    for (int i = 0; i < LOOKS; i++) {
        mk_file_t *f = j->cur;
        if (!f) {
            if (j->goal >= j->ngoals)
                return end(sh, j, false);
            f = j->goals[j->goal];
            f->parent = NULL;
            j->cur = f;
            if (f->state == ST_DONE) {          // a goal given twice, or made for another
                if (!done_with(sh, j, f))
                    return false;
                continue;
            }
        }
        if (f->state == ST_NEW) {
            if (!open_file(sh, j, f))
                return false;
            continue;
        }
        while (f->at && f->at->file->state == ST_DONE)
            f->at = f->at->next;
        if (f->at) {
            mk_file_t *d = f->at->file;
            if (d->state == ST_OPEN) {
                shell_eprintf(sh, "make: %s needs %s, which needs it\n", f->name, d->name);
                return end(sh, j, true);
            }
            d->parent = f;
            j->cur = d;
            continue;
        }
        if (!f->recipe || !must_make(j, f)) {
            if (!done_with(sh, j, f))
                return false;
            continue;
        }
        if (!start_recipe(sh, j, f))
            return false;
        break;
    }
    shell_job_ready(sh);
    return true;
}

// --- a recipe ------------------------------------------------------------------------------------

static void cwd_swap(shell_t *sh, make_t *j) {
    char tmp[SHELL_PATH_MAX];
    memcpy(tmp, sh->cwd, sizeof(tmp));
    memcpy(sh->cwd, j->line_cwd, sizeof(tmp));
    memcpy(j->line_cwd, tmp, sizeof(tmp));
}

static bool recipe_failed(shell_t *sh, make_t *j, const char *what) {
    shell_eprintf(sh, "make: %s:%u: %s: %s; stopped\n", j->file, j->line, j->cur->name, what);
    if (j->cur->phony)
        return end(sh, j, true);
    j->clean->until_us = j->fs->us() + CLEAN_WAIT_US;
    j->at = AT_CLEAN;
    return true;
}

static bool line_result(shell_t *sh, make_t *j, shell_sub_result_t r) {
    j->line_runs = r == SHELL_SUB_RUNS;
    switch (r) {
    case SHELL_SUB_RUNS:
        return true;
    case SHELL_SUB_DONE:
        shell_job_ready(sh);
        return true;
    case SHELL_SUB_FAILED:
        if (!j->may_fail)
            return recipe_failed(sh, j, "failed");
        shell_eprintf(sh, "make: %s:%u: %s: failed, ignored\n", j->file, j->line, j->cur->name);
        return true;
    case SHELL_SUB_ASKED:
        return recipe_failed(sh, j, "asks a question");
    case SHELL_SUB_SCREEN:
        return recipe_failed(sh, j, "needs the screen");
    }
    return true;
}

static bool recipe_step(shell_t *sh, make_t *j) {
    if (j->line_runs) {
        cwd_swap(sh, j);
        shell_sub_result_t r = shell_sub_step(sh, &j->sub, false);
        cwd_swap(sh, j);
        return line_result(sh, j, r);
    }
    mk_file_t *f = j->cur;
    if (!j->next) {                             // made
        j->at = AT_WALK;
        if (j->dry) {                           // as if it were
            f->exists = !f->phony;
            f->mtime = INT64_MAX;
            f->changed = true;
        } else {
            mk_file_t was = *f;
            if (!look(sh, j, f))
                return end(sh, j, true);
            f->changed = !was.exists || f->mtime != was.mtime || f->mtime >= j->began || f->ino != was.ino || f->size != was.size;
        }
        shell_job_ready(sh);
        return done_with(sh, j, f);
    }
    if (!shell_job_room(sh, SHELL_LINE_MAX + 2))
        return true;
    const mk_line_t *l = j->next;
    const char *cmd;
    bool hush;
    if (!ready_line(sh, j, l, &cmd, &hush, &j->may_fail))
        return false;
    j->next = l->next;
    j->line = l->line;
    if (!*cmd) {
        shell_job_ready(sh);
        return true;
    }
    j->ran = true;
    if (!hush || j->dry)
        shell_printf(sh, "%s\n", cmd);
    if (j->dry) {
        shell_job_ready(sh);
        return true;
    }
    snprintf(j->scratch, sizeof(j->scratch), "%s", cmd);
    memcpy(j->line_cwd, j->cwd, sizeof(j->cwd));
    cwd_swap(sh, j);
    const char *bad = shell_sub_check(sh, j->scratch, false, j->why, sizeof(j->why));
    shell_sub_result_t r = bad ? SHELL_SUB_FAILED : shell_sub_start(sh, &j->sub, j->scratch);
    cwd_swap(sh, j);
    if (bad)
        shell_eprintf(sh, "make: %s:%u: %s\n", j->file, j->line, bad);
    return line_result(sh, j, r);
}

static bool make_step(shell_t *sh, void *arg, bool cancel) {
    make_t *j = arg;
    if (cancel) {
        if (j->line_runs) {
            cwd_swap(sh, j);
            shell_sub_step(sh, &j->sub, true);
            cwd_swap(sh, j);
        }
        if (j->at == AT_WAIT || j->at == AT_WALK)
            shell_eprintf(sh, "make: stopped (%s)\n", shell_stop_reason(sh));
        else
            shell_eprintf(sh, "make: %s:%u: %s: stopped (%s)\n", j->file, j->line, j->cur->name,
                          shell_stop_reason(sh));
        if (!j->dry && (j->at == AT_RECIPE || j->at == AT_CLEAN) && !j->cur->phony) {
            clean_t *c = j->clean;              // make_poll() goes on with it
            j->clean = NULL;
            c->until_us = j->fs->us() + CLEAN_WAIT_US;
            c->next_us = 0;
            c->next = cleaning;
            cleaning = c;
        }
        return end(sh, j, true);
    }
    switch (j->at) {
    case AT_WAIT:                               // for what the last run left
        if (cleaning) {
            shell_job_wait_until(sh, j->fs->us() + CLEAN_AGAIN_US);
            return true;
        }
        j->at = AT_WALK;
        return walk(sh, j);
    case AT_WALK:
        return walk(sh, j);
    case AT_RECIPE:
        return recipe_step(sh, j);
    case AT_CLEAN: {
        const char *said;
        if (!clean_step(j->clean, &said)) {
            shell_job_wait_until(sh, j->fs->us() + CLEAN_AGAIN_US);
            return true;
        }
        if (said && *said)
            shell_eprintf(sh, "make: %s may be half-written and is still there: %s\n", j->cur->name, said);
        else if (said)
            shell_eprintf(sh, "make: removed %s\n", j->cur->name);
        return end(sh, j, true);
    }
    }
    return true;
}

// --- the command -----------------------------------------------------------------------------------

// Does this shell run a recipe's line now, or a script's that one runs?
static bool in_recipe(const shell_t *sh) {
    for (const shell_sub_t *s = sh->job.route; s; s = s->outer.route)
        for (const make_t *j = live; j; j = j->live_next)
            if (s == &j->sub)
                return true;
    return false;
}

static void refuse(shell_t *sh, make_t *j, const char *what, const char *why) {
    if (what)
        shell_eprintf(sh, "make: %s: %s\n", what, why);
    else
        shell_eprintf(sh, "make: %s\n", why);
    if (j)
        end(sh, j, true);
    else
        shell_job_failed(sh);
}

// The Makefile: `name`, or the first of the usual names that is there. NULL, or why not.
static const char *find_makefile(make_t *j, const char *name) {
    static const char *const USUAL[] = {"GNUmakefile", "makefile", "Makefile"};
    make_stat_t st;
    const char *why;
    if (name) {
        snprintf(j->file, sizeof(j->file), "%s", name);
        if (!look_at(j, name, &st, &why))
            return why;
        return !st.exists ? "no such file" : st.is_file ? NULL : "not a file";
    }
    for (unsigned i = 0; i < sizeof(USUAL) / sizeof(*USUAL); i++) {
        snprintf(j->file, sizeof(j->file), "%s", USUAL[i]);
        if (!look_at(j, USUAL[i], &st, &why))
            return why;
        if (st.exists && st.is_file)
            return NULL;
    }
    return "no such file here (-f <file> names another)";
}

void make_command(shell_t *sh, int argc, char **argv, const make_fs_t *fs) {
    static const char USAGE[] = "usage: make [-n] [-B] [-f <file>] [NAME=value] [<target>...]";
    if (in_recipe(sh)) {
        refuse(sh, NULL, NULL, "a recipe can't run make");
        return;
    }
    unsigned depth = shell_sub_depth(sh);
    if (depth >= SCRIPT_DEPTH_MAX) {
        refuse(sh, NULL, NULL, "too many scripts running scripts");
        return;
    }
    make_t *j = heap_zalloc(HEAP_SHELL, sizeof(*j));
    if (!j) {
        refuse(sh, NULL, NULL, "out of memory");
        return;
    }
    j->fs = fs;
    j->owner = sh;
    j->who = fs->who(sh);
    j->sub.depth = depth + 1;
    memcpy(j->cwd, sh->cwd, sizeof(j->cwd));
    memcpy(j->line_cwd, sh->cwd, sizeof(j->line_cwd));
    j->live_next = live;
    live = j;
    j->clean = heap_zalloc(HEAP_SHELL, sizeof(*j->clean));
    j->mk = mk_new();
    if (!j->clean || !j->mk) {
        refuse(sh, j, NULL, "out of memory");
        return;
    }
    const char *file = NULL;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-f") && i + 1 < argc && argv[i + 1][0]) {
            file = argv[++i];
        } else if (a[0] == '-' && a[1] && !a[1 + strspn(a + 1, "nB")]) {
            j->dry = j->dry || strchr(a, 'n');
            j->all = j->all || strchr(a, 'B');
        } else if (!a[0] || a[0] == '-') {
            refuse(sh, j, NULL, USAGE);
            return;
        } else if (strchr(a, '=')) {
            if (!mk_set(j->mk, a)) {
                bad_makefile(sh, j);
                return;
            }
        } else if (strlen(a) > MK_NAME_MAX || j->ngoals == SHELL_WORDS_MAX ||
                   !(j->goals[j->ngoals++] = mk_file(j->mk, a))) {
            refuse(sh, j, NULL, "too many or too long names, or out of memory");
            return;
        }
    }
    j->have_now = fs->now(&j->now);
    if (!j->have_now && !j->all) {
        refuse(sh, j, NULL, "the clock isn't set, so the files' times say nothing: set it (man timectl), or "
               "make everything with -B");
        return;
    }
    if (!fs->mount(sh)) {
        end(sh, j, true);
        return;
    }
    const char *why = find_makefile(j, file);
    char *text = NULL;
    size_t len = 0;
    if (!why)
        why = fs->load(j->who, j->path, MK_TEXT_MAX, &text, &len);
    if (why) {
        refuse(sh, j, j->file, why);
        return;
    }
    bool good = mk_read(j->mk, text, len);
    heap_release(HEAP_SHELL, text);
    if (!good) {
        bad_makefile(sh, j);
        return;
    }
    if (!j->ngoals && !(j->goals[j->ngoals++] = mk_first(j->mk))) {
        refuse(sh, j, j->file, "no target in it");
        return;
    }
    shell_run_job(sh, make_step, j);
}
