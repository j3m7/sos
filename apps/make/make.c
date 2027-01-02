// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See make.h.

#include "make.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "files/path.h"
#include "makefile.h"
#include "shell/words.h"

#define CLEAN_WAIT_US 30000000u         // how long somebody may keep a half-written file open
#define CLEAN_SOON_US 4000000u          // ... after Ctrl-C: SOS ends make a second later
#define CLEAN_AGAIN_US 50000u
#define FUTURE_S 2
#define NEVER fs_time_s(INT64_MAX)      // later than any file

enum { ST_NEW, ST_OPEN, ST_DONE };      // mk_file_t.state

static mk_t *mk;
static struct {
    uint32_t card;                      // the card it began on
    char *text, *included;              // the Makefile, and the file it includes, while they are read
    mk_file_t *self;                    // ... and as a file
    bool dry, all;                      // -n, -B
    bool ran;                           // something was made for this goal
    bool warned;                        // a file from the future
    bool have_now;
    fs_time_t now;                      // ... at the start, or when it was last asked
    unsigned line;                      // the running one's
    const char *file;                   // the Makefile as typed, for messages
    char cwd[PATH_MOST];                // where make works
    char path[PATH_MOST];
    char why[128];
} job;

static bool bad_makefile(void) {
    if (mk_from(mk))
        os_complain("make: %s:%u: %s\n", mk_from(mk), mk_why_line(mk), mk_why(mk));
    else if (mk_why_line(mk))
        os_complain("make: %s:%u: %s\n", job.file, mk_why_line(mk), mk_why(mk));
    else
        os_complain("make: %s\n", mk_why(mk));
    return false;
}

// --- a half-written target ---------------------------------------------------------------------

// Takes away what the recipe of job.path's file left, unless it is as it `was` before. `stopped`: nobody hears make any more, but the log.
static void clean(const mk_file_t *f, const make_stat_t *was, bool stopped) {
    uint64_t until = os_us() + (stopped ? CLEAN_SOON_US : CLEAN_WAIT_US);
    make_stat_t st;
    const char *why;
    for (make_rm_t is = MAKE_BUSY; is == MAKE_BUSY;) {
        if (os_card() != job.card) {        // its path means another file now, or none
            why = "the card was changed";
            break;
        }
        why = os_look(job.path, &st);
        if (why)
            break;
        // Untouched, however it is dated.
        if (!st.exists || !st.is_file || (was->exists && st.ino == was->ino && st.gen == was->gen && st.size == was->size &&
                                          fs_time_same(st.mtime, was->mtime)))
            return;
        is = os_remove(job.path, &why);
        if (is == MAKE_GONE)
            why = NULL;
        else if (is == MAKE_BUSY && os_us() >= until)
            break;
        else if (is == MAKE_BUSY)           // a program that was stopped has its file a moment longer
            os_wait(CLEAN_AGAIN_US);
        if (is == MAKE_BUSY && !stopped && os_left()) {     // Ctrl-C while it waits: now there is less time
            stopped = true;
            until = os_us() + CLEAN_SOON_US;
        }
    }
    if (stopped && why)
        os_log("%s may be half-written and is still there: %s", job.path, why);
    else if (stopped)
        os_log("removed %s: its recipe was stopped", job.path);
    else if (why)
        os_complain("make: %s may be half-written and is still there: %s\n", f->name, why);
    else
        os_complain("make: removed %s\n", f->name);
}

// --- the walk ----------------------------------------------------------------------------------

static bool look_at(const char *name, make_stat_t *st, const char **why) {
    if (os_card() != job.card)
        *why = "the card was changed";
    else if (!path_resolve(job.cwd, name, job.path, sizeof(job.path)))
        *why = "path too long";
    else
        *why = os_look(job.path, st);
    return !*why;
}

// What the card says of `f`, once; again after its recipe.
static bool look(mk_file_t *f) {
    make_stat_t st = {0};
    const char *why;
    f->looked = true;
    if (f->phony)
        return true;
    if (!look_at(f->name, &st, &why)) {
        os_complain("make: %s: %s\n", f->name, why);
        return false;
    }
    f->exists = st.exists;
    f->is_file = st.is_file;
    f->ino = st.ino;
    f->gen = st.gen;
    f->size = st.size;
    f->mtime = st.mtime;
    if (st.exists && job.have_now && st.mtime.sec > job.now.sec + FUTURE_S && !job.warned) {
        fs_time_t now;                  // the run may have taken hours
        if (os_now(&now))
            job.now = now;
        if (st.mtime.sec > job.now.sec + FUTURE_S) {
            job.warned = true;
            os_complain("make: warning: %s is dated in the future: what is made may be incomplete\n", f->name);
        }
    }
    return true;
}

static bool needs(const mk_file_t *f, const mk_file_t *d) {
    for (const mk_dep_t *x = f->deps; x; x = x->next)
        if (x->file == d)
            return true;
    return false;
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

// Gives `f`, which has no recipe, the pattern rule that makes it: the one with the shortest stem, of those the first. Or none, where it
// does without.
static bool find_rule(mk_file_t *f) {
    // Of those whose files are there or have rules, and of those that miss only files the Makefile names elsewhere.
    const mk_pattern_t *best = NULL, *maybe = NULL;
    size_t best_stem = 0, maybe_stem = 0;
    const char *chain = NULL;           // a file that another pattern would make, for a pattern that fits but for that
    for (const mk_pattern_t *p = mk_patterns(mk); p; p = p->next) {
        const size_t stem = mk_stem(mk, p, f->name);
        bool fits = stem != 0, misses = false, unnamed = false;
        const char *through = NULL;
        for (const mk_name_t *dep = p->deps; fits && dep; dep = dep->next) {
            char name[MK_NAME_MAX + 1];
            fits = mk_dep_name(p, dep, f->name, name, sizeof(name));
            if (!fits)
                break;
            mk_file_t *d = mk_file(mk, name);
            if (!d)
                return bad_makefile();
            if (!d->target && !d->looked && !look(d))
                return false;
            if (d->target || d->exists || needs(f, d))      // one that f's own rules name is made for f in any case
                continue;
            bool made = false;
            for (const mk_pattern_t *q = mk_patterns(mk); q && !made; q = q->next)
                made = q != p && mk_stem(mk, q, d->name);
            if (made)
                through = d->name;
            fits = d->mentioned || made;
            misses = true;
            unnamed = unnamed || !d->mentioned;
        }
        if (!fits)
            continue;
        if (!misses && (!best || stem < best_stem)) {
            best = p;
            best_stem = stem;
        }
        if (through)
            chain = through;
        if (misses && !unnamed && (!maybe || stem < maybe_stem)) {
            maybe = p;
            maybe_stem = stem;
        }
    }
    if (!best && chain) {
        os_complain("make: %s: two pattern rules in a row, through %s, aren't known here: write a rule for %s\n", f->name, chain, chain);
        return false;
    }
    const mk_pattern_t *p = best ? best : maybe;
    if (p && !mk_apply(mk, p, f))
        return bad_makefile();
    if (!p && !f->target && !f->exists) {
        if (f->parent)
            os_complain("make: no rule makes %s, which %s needs\n", f->name, f->parent->name);
        else
            os_complain("make: no rule makes %s\n", f->name);
        return false;
    }
    if (!p && f->target && wants_built_in(f)) {
        os_complain("make: %s:%u: %s has no recipe, and this make has no rules of its own\n", f->from ? f->from : job.file, f->line,
                    f->name);
        return false;
    }
    return true;
}

static bool must_make(const mk_file_t *f) {
    if (job.all || f->phony || !f->exists)
        return true;
    for (const mk_dep_t *d = f->deps; d; d = d->next) {
        const mk_file_t *x = d->file;
        // Made in this run and of the same moment as f: later than f all the same.
        if (!x->exists || fs_time_after(x->mtime, f->mtime) || (x->changed && fs_time_same(x->mtime, f->mtime)))
            return true;
    }
    return false;
}

// --- a recipe ------------------------------------------------------------------------------------

// The recipe's line at `l`, ready for the shell in *cmd, or "" if there is nothing in it. False after saying
// why not.
static bool ready_line(const mk_file_t *f, const mk_line_t *l, const char **cmd, bool *hush, bool *may_fail) {
    *hush = *may_fail = false;
    char *s = mk_expand_line(mk, f, l);
    if (!s) {
        os_complain("make: %s:%u: %s\n", job.file, l->line, mk_why(mk));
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
    else if (!comment) {
        why = mk_shell_line(s);
        if (!why)                       // `a || { b; }`: said before the first line runs
            why = words_list_check(s);
    } else if (strstr(s, "\\\n"))        // /bin/sh runs the next line
        why = "a comment doesn't go on in the next line: take the \\ at its end away";
    size_t n = strlen(s);
    while (n && s[n - 1] == ' ' && (n < 2 || s[n - 2] != '\\'))
        s[--n] = '\0';
    if (!why && !comment && n > LINE_MOST) {
        snprintf(job.why, sizeof(job.why), "the line has %u bytes, the shell takes %u: put options into a file "
                 "(cc @file)", (unsigned)n, LINE_MOST);
        why = job.why;
    }
    if (why) {
        os_complain("make: %s:%u: %s\n", job.file, l->line, why);
        return false;
    }
    *cmd = comment ? "" : s;
    return true;
}

static bool failed(const mk_file_t *f, const char *what) {
    os_complain("make: %s:%u: %s: %s; stopped\n", job.file, job.line, f->name, what);
    return false;
}

// Runs the recipe's lines. False when it ends there; *stopped: by Ctrl-C.
static bool run_lines(const mk_file_t *f, bool *stopped) {
    for (const mk_line_t *l = f->recipe; l; l = l->next) {
        const char *cmd, *why = NULL;
        bool hush, may_fail;
        job.line = l->line;
        if (os_card() != job.card)
            return failed(f, "the card was changed");
        if (!ready_line(f, l, &cmd, &hush, &may_fail))      // out of memory: it was looked at before
            return failed(f, "failed");
        if (!*cmd)
            continue;
        job.ran = true;
        if (!hush || job.dry)
            os_say("%s\n", cmd);
        if (job.dry)
            continue;
        if (!os_said())
            return failed(f, "what it says can't be written");
        switch (os_line(cmd, &why)) {
        case LINE_DONE:
            break;
        case LINE_BAD:
            os_complain("make: %s:%u: %s\n", job.file, job.line, why);
            // fall through
        case LINE_FAILED:
            if (!may_fail)
                return failed(f, "failed");
            os_complain("make: %s:%u: %s: failed, ignored\n", job.file, job.line, f->name);
            break;
        case LINE_ENDED:
            return failed(f, why);
        case LINE_STOPPED:
            *stopped = true;
            return false;
        }
    }
    return true;
}

// Makes `f` by its recipe.
static bool run_recipe(mk_file_t *f) {
    for (const mk_line_t *l = f->recipe; l; l = l->next) {      // the whole of it, before its first line runs
        const char *cmd;
        bool hush, may_fail;
        if (!ready_line(f, l, &cmd, &hush, &may_fail))
            return false;
    }
    bool stopped = false;
    if (job.dry) {
        if (!run_lines(f, &stopped))
            return false;
        f->exists = !f->phony;              // as if it were made
        f->mtime = NEVER;
        f->changed = true;
        return true;
    }
    if (!look(f))                           // another recipe may have written it since
        return false;
    fs_time_t began;
    if (!os_now(&began))
        began = NEVER;
    const mk_file_t was = *f;
    if (!run_lines(f, &stopped)) {
        const make_stat_t before = {was.exists, was.is_file, was.ino, was.gen, was.size, was.mtime};
        if (!f->phony && path_resolve(job.cwd, f->name, job.path, sizeof(job.path)))
            clean(f, &before, stopped);
        return false;
    }
    if (!look(f))
        return false;
    // A time without a fraction may have lost it (tar, unzip): the second the recipe began in is enough then.
    if (!f->mtime.nsec)
        began = fs_time_s(began.sec);
    f->changed = !was.exists || !fs_time_same(f->mtime, was.mtime) || !fs_time_after(began, f->mtime) ||
                 f->ino != was.ino || f->size != was.size;
    return true;
}

// Makes `goal` and all it needs, each after what it needs itself.
static bool walk(mk_file_t *goal) {
    job.ran = false;
    goal->parent = NULL;
    for (mk_file_t *f = goal; f;) {
        if (f->state == ST_NEW) {
            if (!f->looked && !look(f))
                return false;
            if (!f->has_recipe && !f->phony && !find_rule(f))
                return false;
            f->state = ST_OPEN;
            f->at = f->deps;
        }
        while (f->state != ST_DONE && f->at && f->at->file->state == ST_DONE)
            f->at = f->at->next;
        if (f->state != ST_DONE && f->at) {
            mk_file_t *d = f->at->file;
            if (d->state != ST_NEW) {
                os_complain("make: %s needs %s, which needs it\n", f->name, d->name);
                return false;
            }
            d->parent = f;
            f = d;
            continue;
        }
        if (f->state != ST_DONE && f->recipe && must_make(f) && !run_recipe(f))
            return false;
        f->state = ST_DONE;                 // up to date, or as good as it gets: back to who needs it
        f = f->parent;
    }
    if (!job.ran && goal->has_recipe && !goal->phony)
        os_say("make: %s is up to date\n", goal->name);
    else if (!job.ran)
        os_say("make: nothing to do for %s\n", goal->name);
    return true;
}

// --- the Makefile ----------------------------------------------------------------------------------

// The file `-include` wants next, handed to the reader.
static bool include(void) {
    const char *name = mk_wants(mk), *why;
    make_stat_t st;
    size_t len = 0;
    free(job.included);                     // the last one's: it is read
    job.included = NULL;
    if (look_at(name, &st, &why) && st.exists)
        why = st.is_file ? os_load(job.path, MK_TEXT_MAX, &job.included, &len) : "not a file";
    if (why) {
        os_complain("make: %s: %s\n", name, why);
        return false;
    }
    return mk_include(mk, job.included, len) || bad_makefile();
}

// Does a rule make the file `name`? GNU make would run it for a file it reads, and begin anew.
static bool has_rule(const mk_file_t *f, const char *name) {
    bool made = f && f->target;
    for (const mk_pattern_t *p = mk_patterns(mk); p && !made; p = p->next)
        made = mk_stem(mk, p, name) != 0;
    return made;
}

static bool read_all(void) {
    for (bool done = false; !done;) {
        while (mk_wants(mk))    // one that isn't there has no text to read
            if (!include())
                return false;
        if (!mk_read(mk, &done))
            return bad_makefile();
    }
    if (has_rule(job.self, job.self->name)) {
        os_complain("make: %s: a rule that makes the Makefile itself isn't known here\n", job.file);
        return false;
    }
    for (const mk_name_t *n = mk_included(mk); n; n = n->next) {
        mk_file_t *f = mk_find(mk, n->text);
        if (f && f->seen)
            continue;
        if (f)
            f->seen = true;
        if (has_rule(f, n->text)) {
            os_complain("make: %s: a rule that makes an included file isn't known here\n", n->text);
            return false;
        }
    }
    return true;
}

// The Makefile: `name`, or the first of the usual names that is there, and its path in job.path. NULL, or why not.
static const char *find_makefile(const char *name) {
    static const char *const USUAL[] = {"GNUmakefile", "makefile", "Makefile"};
    make_stat_t st;
    const char *why;
    if (name) {
        job.file = name;
        if (!look_at(name, &st, &why))
            return why;
        return !st.exists ? "no such file" : st.is_file ? NULL : "not a file";
    }
    for (unsigned i = 0; i < sizeof(USUAL) / sizeof(*USUAL); i++) {
        job.file = USUAL[i];
        if (!look_at(USUAL[i], &st, &why))
            return why;
        if (st.exists && st.is_file)
            return NULL;
    }
    return "no such file here (-f <file> names another)";
}

// --- the command -----------------------------------------------------------------------------------

static bool refuse(const char *why) {
    os_complain("make: %s\n", why);
    return false;
}

static bool run(int argc, char **argv, mk_file_t **goals) {
    const char *file = NULL;
    int n = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-f") && !file && i + 1 < argc && argv[i + 1][0]) {
            file = argv[++i];
        } else if (a[0] == '-' && a[1] && !a[1 + strspn(a + 1, "nB")]) {
            job.dry = job.dry || strchr(a, 'n');
            job.all = job.all || strchr(a, 'B');
        } else if (!a[0] || a[0] == '-') {
            return refuse("usage: make [-n] [-B] [-f <file>] [NAME=value] [<target>...]");
        } else if (strchr(a, '=')) {
            if (!mk_set(mk, a))
                return bad_makefile();
        } else if (strlen(a) > MK_NAME_MAX || !(goals[n++] = mk_file(mk, a))) {
            return refuse("too long a name, or out of memory");
        }
    }
    const char *no = os_may_run();          // at once, and not only when something is out of date
    if (no)
        return refuse(no);
    const char *cwd = os_cwd();
    if (!cwd || strlen(cwd) >= sizeof(job.cwd))
        return refuse("the path of the working directory is too long");
    strcpy(job.cwd, cwd);
    job.have_now = os_now(&job.now);
    if (!job.have_now && !job.all)
        return refuse("the clock isn't set, so the files' times say nothing: set it (man timectl), or make everything with -B");
    job.card = os_card();
    const char *why = find_makefile(file);
    size_t len = 0;
    if (!why)
        why = os_load(job.path, MK_TEXT_MAX, &job.text, &len);
    if (!why && !(job.self = mk_file(mk, job.file)))
        why = "out of memory";
    if (why) {
        os_complain("make: %s: %s\n", job.file, why);
        return false;
    }
    if (!mk_text(mk, job.text, len))
        return bad_makefile();
    if (!read_all())
        return false;
    if (!n && !(goals[n++] = mk_first(mk))) {
        os_complain("make: %s: no target in it\n", job.file);
        return false;
    }
    for (int i = 0; i < n; i++)
        if (!walk(goals[i]))
            return false;
    return true;
}

int make_main(int argc, char **argv) {
    memset(&job, 0, sizeof(job));
    mk = mk_new();
    mk_file_t **goals = calloc((size_t)argc + 1, sizeof(*goals));
    bool ok = mk && goals ? run(argc, argv, goals) : refuse("out of memory");
    ok = (os_said() || refuse("what it says can't be written")) && ok;
    free(goals);
    free(job.text);
    free(job.included);
    mk_free(mk);
    return ok ? 0 : 1;
}
