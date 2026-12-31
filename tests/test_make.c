// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `make` (src/make/make.c, makefile.c) over directories of this PC, with the shell stood in for: a recipe's
// line goes to /bin/sh. What it runs is compared with what GNU make (`make -r`) runs for the same files:
// projects written here, and random ones. Then what is SOS's own: what is refused, the clock, -n, what
// becomes of a half-written target, Ctrl-C.

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "core/heaptag.h"
#include "make/make.h"
#include "make/makefile.h"
#include "test.h"

// --- the shell, stood in for -------------------------------------------------------------------

static shell_t sh;
static char said[16384];                // all it printed
static shell_job_fn job;
static void *job_arg;
static bool failed;
static bool room = true;
static int sub_runs;                    // `wait`: the steps it still takes
static unsigned lines;                  // recipe lines run

static void say(const char *fmt, va_list ap) {
    size_t n = strlen(said);
    vsnprintf(said + n, sizeof(said) - n, fmt, ap);
}
void shell_printf(shell_t *s, const char *fmt, ...) {
    (void)s;
    va_list ap;
    va_start(ap, fmt);
    say(fmt, ap);
    va_end(ap);
}
void shell_eprintf(shell_t *s, const char *fmt, ...) {
    (void)s;
    va_list ap;
    va_start(ap, fmt);
    say(fmt, ap);
    va_end(ap);
}
void shell_job_failed(shell_t *s) {
    (void)s;
    failed = true;
}
void shell_run_job(shell_t *s, shell_job_fn step, void *arg) {
    (void)s;
    job = step;
    job_arg = arg;
}
void shell_job_ready(shell_t *s) {
    (void)s;
}
void shell_job_wait_until(shell_t *s, uint64_t at_us) {
    (void)s, (void)at_us;
}
bool shell_job_room(shell_t *s, int need) {
    (void)s, (void)need;
    return room;
}
const char *shell_sub_check(shell_t *s, const char *line, bool cwd_unsure, char *why, size_t size) {
    (void)s, (void)cwd_unsure;
    if (strncmp(line, "nosuch", 6))
        return NULL;
    snprintf(why, size, "nosuch: unknown command");
    return why;
}

static const make_fs_t fs;

static shell_sub_result_t run_line(shell_t *s, const char *line) {
    lines++;
    if (!strcmp(line, "ask"))
        return SHELL_SUB_ASKED;
    if (!strcmp(line, "make")) {
        static char name[] = "make";
        char *argv[] = {name, NULL};
        failed = false;
        make_command(s, 1, argv, &fs);
        bool bad = failed;
        failed = false;
        return bad ? SHELL_SUB_FAILED : SHELL_SUB_DONE;
    }
    if (!strncmp(line, "cd ", 3) && !strpbrk(line, "&;|")) {
        snprintf(s->cwd, sizeof(s->cwd), "%s", line + 3);
        return SHELL_SUB_DONE;
    }
    char cmd[1024];
    snprintf(cmd, sizeof(cmd), "cd '%s' && { %s\n}", s->cwd, line);
    return system(cmd) ? SHELL_SUB_FAILED : SHELL_SUB_DONE;
}
shell_sub_result_t shell_sub_start(shell_t *s, shell_sub_t *sub, const char *line) {
    shell_sub_t *was = s->job.route;
    s->job.route = sub;
    shell_sub_result_t r;
    if (!strncmp(line, "wait ", 5)) {   // `wait <n> <command>`: n steps after it
        char *end;
        sub_runs = (int)strtol(line + 5, &end, 10);
        r = run_line(s, end + 1) == SHELL_SUB_DONE ? SHELL_SUB_RUNS : SHELL_SUB_FAILED;
    } else {
        r = run_line(s, line);
    }
    s->job.route = was;
    return r;
}
shell_sub_result_t shell_sub_step(shell_t *s, shell_sub_t *sub, bool cancel) {
    (void)s, (void)sub;
    return cancel ? SHELL_SUB_FAILED : --sub_runs > 0 ? SHELL_SUB_RUNS : SHELL_SUB_DONE;
}

// --- the card: a directory of this PC -----------------------------------------------------------

static bool clock_set = true, stopping, busy;
static uint64_t now_us;
static char noted[256];

static bool t_mount(shell_t *s) {
    (void)s;
    return true;
}
static const void *t_who(const shell_t *s) {
    return s;
}
static bool t_resolve(const char *cwd, const char *name, char *path, size_t size) {
    int n = *name == '/' ? snprintf(path, size, "%s", name) : snprintf(path, size, "%s/%s", cwd, name);
    return n >= 0 && (size_t)n < size;
}
static const char *t_look(const void *who, const char *path, make_stat_t *st) {
    CHECK(who == &sh);
    struct stat s;
    *st = (make_stat_t){0};
    if (stat(path, &s))
        return errno == ENOENT || errno == ENOTDIR ? NULL : "failed";
    *st = (make_stat_t){.exists = true, .is_file = S_ISREG(s.st_mode), .ino = (uint32_t)s.st_ino,
                        .size = (uint64_t)s.st_size, .mtime = {s.st_mtim.tv_sec, (uint32_t)s.st_mtim.tv_nsec}};
    return NULL;
}
static const char *t_load(const void *who, const char *path, size_t max, char **text, size_t *len) {
    (void)who;
    FILE *f = fopen(path, "rb");
    if (!f)
        return "no such file";
    *text = heap_alloc(HEAP_SHELL, max + 1);
    *len = fread(*text, 1, max, f);
    fclose(f);
    return NULL;
}
static make_rm_t t_remove(const void *who, const char *path, const char **why) {
    (void)who;
    *why = "the file is open";
    if (busy)
        return MAKE_BUSY;
    return unlink(path) ? MAKE_KEPT : MAKE_GONE;
}
static fs_time_t clock_at;              // the clock stands here; 0: the PC's
static bool t_now(fs_time_t *t) {
    if (clock_at.sec) {
        *t = clock_at;
        return clock_set;
    }
    struct timespec s;
    clock_gettime(CLOCK_REALTIME_COARSE, &s);       // what the PC dates files with: a tick behind the other
    *t = (fs_time_t){.sec = s.tv_sec, .nsec = (uint32_t)s.tv_nsec};
    return clock_set;
}
static bool t_stopping(void) {
    return stopping;
}
static uint64_t t_us(void) {
    return now_us;
}
static void t_note(const char *path, const char *why) {
    snprintf(noted, sizeof(noted), "%s %s", strrchr(path, '/') + 1, why ? why : "removed");
}
static uint32_t the_card = 1;
static uint32_t t_card(void) {
    return the_card;
}
static const char *others_file;         // one that others can change
static bool t_warn(shell_t *s, const char *path) {
    const char *slash = strrchr(path, '/');
    if (!others_file || strcmp(slash ? slash + 1 : path, others_file))
        return false;
    shell_eprintf(s, "make: warning: %s\n", others_file);
    return true;
}
static const make_fs_t fs = {t_card, t_mount, t_who, t_resolve, t_look, t_load, t_warn, t_remove, t_now, t_stopping, t_us, t_note};

// --- helpers --------------------------------------------------------------------------------------

static char top[64];

static void sys(const char *fmt, ...) {
    char cmd[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(cmd, sizeof(cmd), fmt, ap);
    va_end(ap);
    CHECK_EQ(system(cmd), 0);
}

// An empty directory to work in, `name` below the test's own.
static void fresh(const char *name) {
    sys("rm -rf '%s/%s' && mkdir '%s/%s'", top, name, top, name);
    snprintf(sh.cwd, sizeof(sh.cwd), "%s/%s", top, name);
}

static void put(const char *name, const char *text) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", sh.cwd, name);
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL);
    if (f) {
        fputs(text, f);
        fclose(f);
    }
}

static time_t laid_at;                  // what a whole project's dates count from; 0: now

// `name`, dated `ago` seconds before then.
static void put_old(const char *name, int ago) {
    put(name, "x\n");
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", sh.cwd, name);
    time_t at = (laid_at ? laid_at : time(NULL)) - ago;
    struct timespec t[2] = {{.tv_sec = at}, {.tv_sec = at}};
    CHECK_EQ(utimensat(AT_FDCWD, path, t, 0), 0);
}

static bool there(const char *name) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", sh.cwd, name);
    return access(path, F_OK) == 0;
}

static void slurp(const char *name, char *out, size_t size) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", sh.cwd, name);
    FILE *f = fopen(path, "rb");
    size_t n = f ? fread(out, 1, size - 1, f) : 0;
    out[n] = '\0';
    if (f)
        fclose(f);
}

static void start(const char *args) {
    static char text[512];
    char *argv[40];
    int argc = 0;
    snprintf(text, sizeof(text), "make %s", args);
    for (char *p = strtok(text, " "); p && argc < 39; p = strtok(NULL, " "))
        argv[argc++] = p;
    argv[argc] = NULL;
    said[0] = '\0';
    failed = false;
    job = NULL;
    lines = 0;
    make_command(&sh, argc, argv, &fs);
}

static bool step(bool cancel) {
    now_us += 60000;
    if (job && !job(&sh, job_arg, cancel))
        job = NULL;
    return job != NULL;
}

// Runs `make <args>`: whether it succeeded.
static bool make(const char *args) {
    start(args);
    for (int i = 0; job && i < 100000; i++)
        step(false);
    CHECK(job == NULL);
    const shell_t *who;
    CHECK(make_cwd_nth(0, &who) == NULL);
    return !failed;
}

static bool has(const char *text) {
    if (strstr(said, text))
        return true;
    fprintf(stderr, "not said: %s\nbut: %s\n", text, said);
    return false;
}

// The project that `lay` puts down, made by both with `args`, twice: the same commands in the same order,
// and the same success. The recipes write their names to `log`. Files of one age get one date, also when a
// second ends while they are laid.
static bool same(void (*lay)(void), const char *args) {
    char ours[2][4096], theirs[2][4096];
    bool ok[2], gnu_ok[2];
    laid_at = time(NULL);
    fresh("gnu");
    lay();
    for (int i = 0; i < 2; i++) {
        char cmd[512];
        snprintf(cmd, sizeof(cmd), "cd '%s' && env -i PATH=\"$PATH\" '%s' -r %s >out 2>&1", sh.cwd, GNU_MAKE, args);
        gnu_ok[i] = system(cmd) == 0;
        slurp("log", theirs[i], sizeof(theirs[i]));
    }
    fresh("ours");
    lay();
    laid_at = 0;
    for (int i = 0; i < 2; i++) {
        ok[i] = make(args);
        slurp("log", ours[i], sizeof(ours[i]));
    }
    bool good = true;
    for (int i = 0; i < 2; i++)
        if (strcmp(ours[i], theirs[i]) || ok[i] != gnu_ok[i]) {
            fprintf(stderr, "make %s, run %d: ours %s\n%sGNU's %s\n%slast said: %s\n", args, i + 1,
                    ok[i] ? "succeeded" : "failed", ours[i], gnu_ok[i] ? "succeeded" : "failed", theirs[i], said);
            good = false;
        }
    return good;
}

// --- with GNU make --------------------------------------------------------------------------------

static const char *text;                // the Makefile of the next project
static void lay_text(void) {
    put("Makefile", text);
    put_old("a.c", 100);
    put_old("b.c", 90);
    put_old("a.h", 80);
    sys("mkdir '%s/src'", sh.cwd);
    put_old("src/c.c", 70);
    put("ok.d", "# made by cc\na.o: a.c \\\n  a.h\n");
    put("bad1.d", "a.o: a.c\n\ttouch x\n");
    put("bad2.d", "X = 1\n");
    put("bad3.d", "-include ok.d\n");
    put("bad4.d", "\na.o: \\");
    put("v.d", "$(T): $(D)\n");
}

#define DO "\techo $@: $^ : $< >> log\n\tcp a.c $@\n"

TEST(projects) {
    static const char *const FILES[] = {
        "OBJS = a.o b.o\nprog: $(OBJS)\n" DO "%.o: %.c a.h\n" DO,
        "all: prog\nprog: a.o b.o src/c.o\n" DO "%.o: %.c\n" DO ".PHONY: all\n",
        "X := a\nY = $(X).o\nX = b\nprog: $(Y)\n" DO "%.o: %.c\n" DO,
        "S = a.c  b.c\t a.c\nprog: $(S:.c=.o) $(S)\n" DO "%.o: %.c\n" DO,
        "prog: a.o\na.o: a.h\na.o: a.c\n" DO "a.o: b.c\nprog: b.c\n" DO,
        "prog: ./a.o ./././b.o\n" DO "%.o: %.c\n" DO,
        "%.o: %.c\n\techo general $@ >> log\n\ttouch $@\nsrc/%.o: src/%.c\n\techo special $@ >> log\n\ttouch $@\n"
        "prog: a.o src/c.o\n" DO,
        "%.o: %.c\n" DO "a.o: a.h\nprog: a.o\n" DO,         // the rule's files come before the target's own
        "%.x: %.none\n" DO "%.x: %.c\n" DO "prog: a.x\n" DO,
        "%.x: a.c\n" DO "prog: z.x z.y\n" DO "z.y: z.x\n" DO,
        "# a comment \\\n goes on: here\nprog: a.c \\\n   b.c   \\\n\ta.h # and here\n" DO,
        "prog: a.c\n\techo one \\\n\ttwo \\\n   three >> log\n\ttouch prog\n",
        "prog:a.c\n\t@echo '$$HOME' \"x\" >> log\n\n# between\n\n\t-false\n\t @ - false\n\ttouch prog\n",
        "prog: a.c\n\tfalse\n\techo no >> log\n",
        "prog: a.c\n\techo a#b '# c' >> log # use (this), `x` & $$HOME \"\n\ttrue;# and [that]\n\tcp a.c prog # {\n",
        "prog: a.c\n\tfalse || echo $$? >> log; echo \"$$?\" '$$?' >> log\n\t-false\n\techo $$? >> log\n\ttouch prog\n",
        "prog: b.c none\n" DO, "prog: b.c\n" DO "none.o: gone\n", "all: x y\nx: y\n\techo x >> log\ny:\n\techo y >> log\n",
        "Q = @\nprog: a.c\n\t$(Q)echo q >> log\n\t$Qtouch $@\n",
        "a.c:\n\techo no >> log\nprog: a.c\n" DO,
        ".PHONY: clean\nprog: a.c\n" DO "clean:\n\techo clean >> log\n\trm prog\n",
        "FORCE:\nprog: a.c FORCE\n" DO,
        "e =\nprog: $(e) a.c$(e)\n" DO "\t$(e)\n",
        "prog: a.c\r\n\techo crlf >> log\r\n\ttouch prog\r\n",
        "A.B-c_1 = b.c\nprog: ${A.B-c_1}\n" DO,
        "S = src/c.c a.cc .c\nprog:\n\techo $(S:.c=.o) $(S:=.x) >> log\n",
        "all: a.o\na.o: a.x a.h\n%.o: %.x\n" DO "%.x: %.c\n" DO,       // a.o names a.x itself: no chain
        "all: a.o\na.o: a.x\n%.o: %.x gone.h\n" DO "%.o: %.c\n" DO "%.x: %.c\n" DO,
        "all: a.x\n%.x: %.y gone\n" DO "%.y: %.c\n" DO "a.x:\n\techo own >> log\n",
        "prog: a.c\n\techo one >> log && touch $@\n\techo two >> log;echo three >> log\n",
        "prog: a.c\n\tfalse && echo no >> log\n\techo no >> log\n",
        "prog: a.c\n\tfalse || echo yes >> log\n\ttrue || echo no >> log\n\ttouch $@\n",
        "prog: a.c\n\tfalse; echo goes on >> log\n\ttouch $@\n",           // a line goes by its last part
        "prog: a.c\n\techo x >> log; false\n\techo no >> log\n",
        "prog: a.c\n\t-false && echo no >> log\n\tfalse&&echo no >> log||echo or >> log;\n\ttouch $@\n",
        "prog: a.c\n\tcd src && echo in >> ../log\n\techo out >> log\n\ttouch $@\n",
        "prog: a.c\n\techo a && \\\n\t  echo b >> log ; \\\n\techo c >> log\n\ttouch $@\n",
        "prog: x.o\n" DO "x.o: ;\n",
    };
    for (unsigned i = 0; i + 1 < sizeof(FILES) / sizeof(*FILES); i++) {
        text = FILES[i];
        if (!same(lay_text, "")) {
            fprintf(stderr, "project %u:\n%s", i, text);
            CHECK(false);
        }
        CHECK(same(lay_text, "-B"));
        CHECK(same(lay_text, "-n"));
    }
    text = "V = one\nW := $(V)\nprog: a.c\n\techo $(V) $(W) $(CC) >> log\n\ttouch $@\nother: b.c\n" DO;
    CHECK(same(lay_text, "V=two"));
    CHECK(same(lay_text, "CC=gcc other prog other"));
    CHECK(same(lay_text, "other -B V=3"));
    CHECK(same(lay_text, "./other nothere"));
    CHECK(same(lay_text, "a.c"));
}

// Random projects: f0..f9, each from later ones only. Some have no recipe, or one that leaves its file as it
// is, or are phony, or fail; the files are there or not, dated anyhow.
static unsigned seed;
static unsigned rnd(unsigned n) {
    seed = seed * 1103515245u + 12345u;
    return (seed >> 16) % n;
}
static unsigned project;
// By hand, more of them: MAKE_PROJECTS=<first>-<last>.
static unsigned projects_to(unsigned usual) {
    const char *more = getenv("MAKE_PROJECTS"), *dash = more ? strchr(more, '-') : NULL;
    project = dash ? (unsigned)strtoul(more, NULL, 10) : 1;
    return dash ? (unsigned)strtoul(dash + 1, NULL, 10) : usual;
}
static void lay_random(void) {
    char mk[4096] = "all: f0 f1\n";
    seed = project;
    size_t n = strlen(mk);
    for (int i = 0; i < 10; i++) {
        char name[8];
        snprintf(name, sizeof(name), "f%d", i);
        bool leaf = i > 6 || !rnd(6);
        if (leaf || rnd(3))
            put_old(name, 10 * (int)(1 + rnd(12)));
        if (leaf)
            continue;
        if (!rnd(8))
            n += (size_t)snprintf(mk + n, sizeof(mk) - n, ".PHONY: %s\n", name);
        n += (size_t)snprintf(mk + n, sizeof(mk) - n, "%s:", name);
        for (int d = i + 1; d < 10; d++)
            if (!rnd(3))
                n += (size_t)snprintf(mk + n, sizeof(mk) - n, " f%d", d);
        unsigned kind = rnd(12);
        n += (size_t)snprintf(mk + n, sizeof(mk) - n, "\n%s",
                              kind == 0   ? ""
                              : kind == 1 ? "\t@echo $@ leaves $^ >> log\n"
                              : kind == 2 ? "\techo $@ fails >> log\n\tfalse\n"
                                          : "\techo $@ from $^ >> log\n\ttouch $@\n");
    }
    put("Makefile", mk);
}

TEST(random_projects) {
    for (unsigned n = projects_to(80); project <= n; project++)
        if (!same(lay_random, project % 5 ? "" : "-B")) {
            char mk[4096];
            slurp("Makefile", mk, sizeof(mk));
            fprintf(stderr, "random project %u:\n%s", project, mk);
            CHECK(false);
            break;
        }
}

// Random projects of pattern rules, variables and a directory. What ours refuses isn't compared, but counted.
// A file made in the first run can be a new source, in the second, for one made before it: the sleep, a tick of
// the kernel's clock at least, keeps their dates apart.
static void lay_patterns(void) {
    static const char *const ENDS[] = {".o", ".c", ".x", ".h"};
    static const char *const RULES[] = {
        "%.o: %.c", "%.o: %.x", "%.o: %.c a.h", "s/%.o: s/%.c", "%.x: %.h", "a%.o: a%.c", "%.o: %.h %.c", "%b.o: a.c",
        "s/%.x: %.h", "%.x:",
    };
    char mk[4096] = "O = .o\n";
    seed = project;
    size_t n = strlen(mk);
    unsigned used = 0;
    sys("mkdir '%s/s'", sh.cwd);
    for (unsigned i = 0; i < 24; i++) {
        char name[16];
        snprintf(name, sizeof(name), "%s%s%s", i & 1 ? "s/" : "", i & 2 ? "a" : i & 4 ? "b" : "ab", ENDS[i / 8 + (i & 4 ? 1 : 0)]);
        if (rnd(3))
            put_old(name, 10 * (int)(1 + rnd(12)));
    }
    n += (size_t)snprintf(mk + n, sizeof(mk) - n, "S = a.o %s\nall: $(S) %s ab$(O)\n", rnd(2) ? "s/a.o" : "b.c",
                          rnd(2) ? "$(S:.o=.x)" : "s/b.x");
    for (unsigned i = 2 + rnd(4); i; i--) {
        unsigned k = rnd(10);
        if (used & 1u << k)
            continue;
        used |= 1u << k;
        n += (size_t)snprintf(mk + n, sizeof(mk) - n, "%s\n\techo rule %u $@ $< $^ >> log\n\tsleep 0.01\n\ttouch $@\n", RULES[k], k);
    }
    if (rnd(2))
        n += (size_t)snprintf(mk + n, sizeof(mk) - n, "a.o s/ab.o: %s a.h\n", rnd(2) ? "b.h" : "s/b.c");
    if (!rnd(3))
        n += (size_t)snprintf(mk + n, sizeof(mk) - n, "other: s/a.c a.x\n");
    put("Makefile", mk);
}

TEST(random_patterns) {
    unsigned compared = 0, made = 0, n = 0;
    for (unsigned last = projects_to(100); project <= last; project++, n++) {
        fresh("ours");
        lay_patterns();
        bool ok = make("");
        made += ok && lines;
        if (strstr(said, "two pattern rules") || strstr(said, "no rules of its own"))
            continue;
        compared++;
        if (!same(lay_patterns, "")) {
            char mk[4096];
            slurp("Makefile", mk, sizeof(mk));
            fprintf(stderr, "random project %u:\n%s", project, mk);
            CHECK(false);
            break;
        }
    }
    printf("%u of %u compared, %u made something and succeeded\n", compared, n, made);
    CHECK(compared > n / 3 && made > n / 20);
}

// Random projects whose recipes write `.d` files, as `cc -MD` does, in whatever state the last run left them.
static void lay_included(void) {
    static const char *const OBJS[] = {"a", "b", "s/c"};
    seed = project;
    char mk[1024], path[600];
    bool h0 = !rnd(3);                                  // the pattern names it: then it is there
    sys("mkdir '%s/s'", sh.cwd);
    put("dep", "#!/bin/sh\ncp \"${1%.o}.deps\" \"${1%.o}.d\"\n");
    sys("chmod +x '%s/dep'", sh.cwd);
    for (int i = 0; i < 5; i++) {
        snprintf(path, sizeof(path), "%sh%d.h", i > 2 ? "s/" : "", i);
        if (rnd(12) || (!i && h0))
            put_old(path, 10 * (int)(1 + rnd(12)));
    }
    for (int o = 0; o < 3; o++) {
        for (int now = 0; now < 2; now++) {             // what the last run found, and what this one will
            char d[600];
            size_t n = (size_t)snprintf(d, sizeof(d), "%s.o: \\\n  %s.c", OBJS[o], OBJS[o]);
            unsigned which = rnd(32);
            for (int i = 0; i < 5; i++)
                if (which & 1u << i)
                    n += (size_t)snprintf(d + n, sizeof(d) - n, " \\\n  %s%sh%d.h", rnd(4) ? "" : "./", i > 2 ? "s/" : "", i);
            n += (size_t)snprintf(d + n, sizeof(d) - n, "\n");
            for (int i = 0; i < 5 && project % 2; i++)  // -MP
                if (which & 1u << i)
                    n += (size_t)snprintf(d + n, sizeof(d) - n, "%sh%d.h:\n", i > 2 ? "s/" : "", i);
            snprintf(path, sizeof(path), "%s.%s", OBJS[o], now ? "deps" : "d");
            if (now || rnd(4))
                put(path, d);
        }
        snprintf(path, sizeof(path), "%s.c", OBJS[o]);
        put_old(path, 10 * (int)(1 + rnd(12)));
        snprintf(path, sizeof(path), "%s.o", OBJS[o]);
        if (rnd(5))
            put_old(path, 5 + 10 * (int)rnd(12));
    }
    if (rnd(2))
        put_old("prog", (int)rnd(60));
    bool first = !rnd(4);                               // the first target is an included file's then
    snprintf(mk, sizeof(mk), "OBJS = a.o b.o s/c.o\n%sprog: $(OBJS)\n\techo $@ from $^ >> log\n\ttouch $@\n"
             "%%.o: %%.c%s\n\techo $@ of $< and $^ >> log\n\t./dep $@\n\ttouch $@\n%s",
             first ? "-include $(OBJS:.o=.d)\n" : "", h0 ? " h0.h" : "",
             first ? "" : rnd(2) ? "-include $(OBJS:.o=.d) none.d\n" : "-include a.d ./b.d\n-include s/c.d\n");
    put("Makefile", mk);
}

TEST(random_included) {
    unsigned made = 0, n = 0;
    for (unsigned last = projects_to(80); project <= last; project++, n++) {
        if (!same(lay_included, "")) {
            sys("cd '%s' && head -50 Makefile *.d s/*.d >&2", sh.cwd);
            fprintf(stderr, "random project %u\n", project);
            CHECK(false);
            break;
        }
        made += there("log");
    }
    printf("%u of %u made something\n", made, n);
    CHECK(made > n / 2);
}

// A change to a header compiles what includes it, and only that.
TEST(headers) {
    fresh("ours");
    put_old("a.c", 100), put_old("b.c", 100), put_old("a.h", 90), put_old("b.h", 90);
    put("dep", "#!/bin/sh\necho \"$1.o: $1.c $1.h\" > $1.d\n");
    sys("chmod +x '%s/dep'", sh.cwd);
    put("Makefile", "prog: a.o b.o\n\tcat a.o b.o > prog\na.o: a.c\n\t./dep a\n\ttouch a.o\n"
                    "b.o: b.c\n\t./dep b\n\ttouch b.o\n-include a.d b.d\n");
    CHECK(make(""));
    CHECK_EQ(lines, 5);
    CHECK(make(""));
    CHECK(has("prog is up to date"));
    put_old("b.h", -1);
    CHECK(make(""));
    CHECK(!strstr(said, "touch a.o") && has("touch b.o") && has("cat a.o"));
    // Named twice, a file is read twice, with the variables as they are each time.
    text = "T = all\nD = x\n-include v.d\nD = y\n-include v.d v.d\nall:\n\techo $^ >> log\nx y:\n\techo $@ >> log\n";
    CHECK(same(lay_text, ""));
    CHECK(has("echo x y"));
    // A name `-include` gives counts as named, there or not: the pattern applies, and fails, as GNU's does.
    text = "-include gen.h\nall: a.o\n%.o: %.c gen.h\n\techo $^ >> log\n";
    CHECK(same(lay_text, ""));
    CHECK(has("no rule makes gen.h"));
    fresh("ours");
    put("Makefile", "all: a\n-include a.d\n");
    put("a.d", "a: $(X)\n");
    CHECK(!make(""));
    CHECK(has("a.d:1: X isn't set\n"));
    // Stopped while it reads an included file: nothing is left behind (the leak check says so).
    put("Makefile", "prog:\n\ttrue\n-include a.d\n");
    put("a.d", "prog:\n");
    start("");
    for (int i = 0; i < 2; i++)
        CHECK(step(false));
    step(true);
    CHECK(!job && failed);
    // As many as the C compiler's own: 77 files that name a hundred headers each, 370 KB.
    fresh("ours");
    static char big[16384];
    size_t m = (size_t)snprintf(big, sizeof(big), "all:\n\ttrue\n-include");
    for (int o = 0; o < 77; o++)
        m += (size_t)snprintf(big + m, sizeof(big) - m, " o%d.d", o);
    put("Makefile", big);
    for (int o = 0; o < 77; o++) {
        char name[16];
        size_t n = (size_t)snprintf(big, sizeof(big), "o%d.o:", o);
        for (int h = 0; h < 100; h++)
            n += (size_t)snprintf(big + n, sizeof(big) - n, " \\\n  self/source/opt/include/header%d.h", (h + 7 * o) % 700);
        n += (size_t)snprintf(big + n, sizeof(big) - n, "\n");
        for (int h = 0; h < 100; h++)
            n += (size_t)snprintf(big + n, sizeof(big) - n, "self/source/opt/include/header%d.h:\n", (h + 7 * o) % 700);
        snprintf(name, sizeof(name), "o%d.d", o);
        put(name, big);
    }
    CHECK(make(""));
    CHECK(!strcmp(said, "true\n"));
}

// --- what is refused ------------------------------------------------------------------------------

TEST(refused) {
    static const struct {
        const char *text, *why;
    } BAD[] = {
        {"a:\n\ttrue\nb: a\n\ttrue\na:\n\ttrue\n", "Makefile:5: a has a recipe already, at line 1"},
        {"X = 1\n\nifdef X\n", "Makefile:3: ifdef isn't known"},
        {"include a.d\n", "Makefile:1: include isn't known"},
        {"-include a%.d\n", "Makefile:1: a%.d: a % in"},
        {"-include *.d\n", "'*' can't be"},
        {"-include src\nall:\n\ttrue\n", "make: src: not a file"},
        {"-include bad1.d\nall:\n\ttouch x\n", "make: bad1.d:2: an included file may have only rules"},
        {"-include bad2.d\nall:\n\ttouch x\n", "make: bad2.d:1: an included file may have only rules"},
        {"-include none.d bad3.d\nall:\n\ttouch x\n", "make: bad3.d:1: -include isn't known"},
        {"X = 1\n-include bad4.d\nall:\n\ttouch x\n", "make: bad4.d:2: a \\ at the end, and no line after it (if cc was stopped"},
        {"-include gen.h\nall: a.o\n%.o: %.c gen.h\n\ttouch x\n", "no rule makes gen.h, which a.o needs"},
        {"-include ok.d\nall: b.c\n\ttouch x\n%.d: %.c\n\ttrue\n", "make: ok.d: a rule that makes an included file"},
        {"-include none.d\nall: b.c\n\ttouch x\nnone.d:\n\ttrue\n", "make: none.d: a rule that makes an included file"},
        {"-include ok.d\nX += 1\n", "make: Makefile:2: += isn't known"},         // the Makefile's own lines again
        {"-include ok.d\nall: a.o\n", "make: ok.d:2: a.o has no recipe"},
        {"all: a.c\n-include ok.d\n\ttouch x\n", "Makefile:3: a recipe's line"},
        {"X ?= 1\n", "Makefile:1: ?= isn't known"},
        {"X += 1\n", "+= isn't known"},
        {"X != ls\n", "!= isn't known"},
        {"X ::= 1\n", "only := itself"},
        {"X = $(wildcard *.c)\nall: $(X)\n", "Makefile:2: $(wildcard *.c): only"},
        {"all: $(Y)\n", "Makefile:1: Y isn't set"},
        {"all:\n\ttrue\n\techo $(Y)\n", "Makefile:3: Y isn't set"},
        {"A = $(B)\nB = $(A)\nall: $(A)\n", "A refers to itself"},
        {"all: a.c | b.c\n", "after a |"},
        {"all: a.c ; true\n", "a line of its own"},
        {"all:: a.c\n", ":: rules"},
        {"a.o: %.o: %.c\n", "two :"},
        {"a b &: a.c\n", "&: rules"},
        {"all: X = 1\n", "for one target"},
        {"all: *.c\n", "'*' can't be"},
        {"all: ~/x\n", "'~'"},
        {"%: %.c\n\ttrue\n", "a pattern has one %"},
        {"%.o %.d: %.c\n\ttrue\n", "one target"},
        {"%.o: %.c\n", "without a recipe"},
        {"all: %.c\n", "a % without one"},
        {".SUFFIXES:\n", "only .PHONY"},
        {".c.o:\n\ttrue\n", "only .PHONY"},
        {"SHELL = /bin/bash\n", "SHELL means something"},
        {"\ttrue\n", "without a rule before it"},
        {"X = 1\n\ttrue\n", "Makefile:2: a recipe's line"},
        {"a:\n\ttrue\nX = 1\n\ttrue\n", "Makefile:4: a recipe's line"},
        {"hello\n", "neither a rule"},
        {": a\n", "no target"},
        {"X = a \\", "no line after it"},
        {"all: $@\n", "only in a recipe"},
        {"all:\n\techo $*\n", "$* isn't known"},
        {"all:\n\techo $(@D)\n", "no functions"},
        {"all:\n\techo $(CC:c%=%)\n", "only endings"},
        {"all:\n\techo $\n", "a $ at the end"},
        {"all:\n\techo $(CC\n", "$( without its )"},
        {"all:\n\t+true\n", "+ before a line"},
        {"X = 1 \\# 2\n", "\\# isn't known"},
        {"all: a\nb: a\na: b\n\ttrue\n", "which needs it"},
        {"all: gone\n\ttrue\n", "no rule makes gone, which all needs"},
        {"all: x.o\nx.o: a.c\n", "x.o has no recipe"},
        {"all: x\nx: x.c\n", "x has no recipe"},
        {"all:\n\ttrue\n\tnosuch 1\n", "Makefile:3: nosuch: unknown command"},
        {"all:\n\task\n", "Makefile:2: all: asks a question; stopped"},
        {"all:\n\t-ask\n", "Makefile:2: all: asks a question; stopped"},
        {"all:\n\tmake\n", "a recipe can't run make"},
        {"all:\n\ttrue\001\n", "a control character"},
        {"all:\n\t# off \\\n\ttouch x\n", "Makefile:2: a comment doesn't go on"},
        {"all:\n\techo a\\\tb\n", "a tab after"},
        {"%.o: %.c\n\ttrue\n%.o: %.c\n\ttouch x\n", "Makefile:3: line 1 has a rule for the same pattern"},
        {"%.o: %.c\n\ttouch x\n%.c: %.y\n\ttrue\nall: d.o\n", "d.o: two pattern rules in a row, through d.c"},
        {"all: b.x\ndocs: b.none\n%.x: %.none\n\ttrue\n", "no rule makes b.none, which b.x needs"},
        {"Makefile: a.c\n\ttouch x\nall:\n", "makes the Makefile itself"},
        {"Make%: Mike%\n\ttouch x\nall:\n", "makes the Makefile itself"},
        {"# nothing\n", "no target in it"},
        // Never half a recipe: the whole of it is looked at first.
        {"all:\n\ttouch x\n\tls &\n", "Makefile:3: & isn't for a recipe"},
        {"all:\n\ttouch x\n\tls & ls\n", "& isn't for a recipe"},
        {"all:\n\ttouch x\n\tls && X=1 ls\n", "NAME=value before"},
        {"all:\n\ttouch x\n\tls # all \\\n\tls\n", "Makefile:3: a comment doesn't go on"},
        {"all:\n\ttouch x\n\tls || ls 3> x\n", "the only number that goes before >"},
        {"all:\n\ttouch x\n\tfalse || { ls; }\n", "Makefile:3: if, for, test, !, { and the like"},
        {"all:\n\ttouch x\n\tif true; ls\n", "Makefile:3: if, for"},
        {"all:\n\ttouch x\n\tls &&\n", "Makefile:3: && and || need a command"},
        {"all:\n\tcat < a.c\n", "< isn't"},
        {"all:\n\techo $$HOME $$?\n", "aren't in SOS's shell"},
        {"all:\n\techo $$HOME\n", "aren't in SOS's shell"},
        {"all:\n\techo \"$$HOME\"\n", "use '...'"},
        {"all:\n\techo `ls`\n", "aren't in SOS's shell"},
        {"all:\n\t(true)\n", "aren't in SOS's shell"},
        {"all:\n\tls [ab].c\n", "[ isn't"},
        {"all:\n\tls 1>&2\n", "& isn't for a recipe"},
        {"all:\n\tls ~\n", "a ~ at a word's start"},
        {"all:\n\tX=1 ls\n", "NAME=value before"},
        {"all:\n\techo 'x\n", "unmatched quote"},
        {"all:\n\techo 'x \\\n\ty'\n", "goes on inside"},
    };
    for (unsigned i = 0; i < sizeof(BAD) / sizeof(*BAD); i++) {
        fresh("ours");
        text = BAD[i].text;
        lay_text();
        bool ok = make("") || !has(BAD[i].why) || there("x");
        if (ok)
            fprintf(stderr, "%s", text);
        CHECK(!ok);
    }
    // What the shell takes as /bin/sh does isn't refused.
    fresh("ours");
    put("Makefile", "all:\n\techo a=1 'b;c' \"d&e\" f\\;g h2 >> log\n\t# a comment\n\techo x|cat>>log\n");
    CHECK(make(""));
    char log[256];
    slurp("log", log, sizeof(log));
    CHECK(!strcmp(log, "a=1 b;c d&e f;g h2\nx\n"));
}

// `2>` in a recipe, by the same lines as GNU make's shell runs them (run_line()).
TEST(a_recipe_keeps_its_messages) {
    fresh("ours");
    put("Makefile", "all:\n\tls none 2> log || true\n\tls none > two 2>&1 || true\n\tls none 2>>two|| true\n"
                    "\t@ls none 2>&1 | cat > three; true\n\tls none 2>/dev/null || echo no 2\\>x 2>&1 >> log\n");
    CHECK(make(""));
    CHECK(there("log") && there("two") && there("three"));
    char log[256];
    slurp("log", log, sizeof(log));
    CHECK(strstr(log, "none") && strstr(log, "\nno 2>x\n"));
}

// What the last run counted (mk_work()), up to its end.
mk_t *__real_mk_new(void);
void __real_mk_free(mk_t *mk);
mk_t *__wrap_mk_new(void);
void __wrap_mk_free(mk_t *mk);
static mk_t *run_mk;
static unsigned run_work;
mk_t *__wrap_mk_new(void) {
    return run_mk = __real_mk_new();
}
void __wrap_mk_free(mk_t *mk) {
    run_work = mk ? mk_work(mk) : 0;
    run_mk = NULL;
    __real_mk_free(mk);
}

// The run that start() began: its longest pass, in milliseconds of processor time, the most one counted, and how many
// there were.
static double longest_pass(int *steps, unsigned *work) {
    double most = 0;
    *work = 0;
    for (*steps = 0; job; ++*steps) {
        struct timespec a, b;
        const unsigned was = run_mk ? mk_work(run_mk) : 0;
        clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &a);
        step(false);
        clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &b);
        double ms = (double)(b.tv_sec - a.tv_sec) * 1e3 + (double)(b.tv_nsec - a.tv_nsec) / 1e6;
        most = ms > most ? ms : most;
        const unsigned did = (run_mk ? mk_work(run_mk) : run_work) - was;
        *work = did > *work ? did : *work;
    }
    return most;
}

// The next name, prefix and number, whose hash is 0 in a table of `buckets`.
static const char *colliding(const char *prefix, unsigned buckets, unsigned *k) {
    static char name[24];
    for (;; ++*k) {
        const int n = snprintf(name, sizeof(name), "%s%u", prefix, *k);
        uint32_t h = 2166136261u;
        for (int c = 0; c < n; c++)
            h = (h ^ (unsigned char)name[c]) * 16777619u;
        if (h % buckets == 0) {
            ++*k;
            return name;
        }
    }
}

static char big[MK_TEXT_MAX + 1];
static size_t big_n;

static void add_times(unsigned times, const char *what) {
    for (size_t n = strlen(what); times && big_n + n < sizeof(big); times--, big_n += n)
        memcpy(big + big_n, what, n + 1);
}

// Long texts read again and again, long lists walked again and again: it all counts, and a pass ends with what filled
// it: `lines` is what a pass may do beyond MK_WORK_STEP.
TEST(work_is_what_is_read) {
    enum { LINE = MK_WORK_LINE + MK_TEXT_MAX, SOME = 2 * MK_WORK_STEP };
    enum { ENDINGS, ALL_OF_IT, ROUND, CURLY, ONE_BUCKET, PRODUCT, PATTERNS, INCLUDED_BUCKET, SAME_INCLUDED, SEARCH, KINDS };
    static const struct { const char *what, *says; unsigned over, least; } t[KINDS] = {
        [ENDINGS] = {"a long ending taken off nothing", "too many variables", LINE, MK_WORK_LINE},
        [ALL_OF_IT] = {"$^ over one name", "too many variables", LINE, MK_WORK_LINE},
        [ROUND] = {"a ( without its )", "without its )", SOME, 0},
        [CURLY] = {"a { without its }", "without its }", SOME, 0},
        [ONE_BUCKET] = {"variables in one bucket", NULL, LINE, MK_WORK_STEP},
        [PRODUCT] = {"targets times files", "", MK_WORK_RULE + MK_TEXT_MAX, 0},
        [PATTERNS] = {"patterns and included files", NULL, SOME, MK_WORK_STEP},
        [INCLUDED_BUCKET] = {"included files in one bucket", NULL, LINE, MK_WORK_STEP},
        [SAME_INCLUDED] = {"one included file again and again", NULL, LINE, 0},
        [SEARCH] = {"many patterns for one name", "no rule makes", SOME, MK_WORK_STEP},
    };
    fresh("ours");
    put_old("a.c", 50);
    for (int i = 0; i < KINDS; i++) {
        unsigned k = 0;
        char line[40];
        big_n = 0;
        big[0] = '\0';
        switch (i) {
        case ENDINGS:
            add_times(1, "E =\nB = $(E:");
            add_times(50000, "x");
            add_times(1, "=y)\nall: ");
            add_times(2000, "$(B)");
            break;
        case ALL_OF_IT:
            add_times(1, "all: ");
            add_times(6000, "a ");
            add_times(1, "\n\t");
            add_times(10000, "$^");
            add_times(1, "\na:\n\ttrue\n.PHONY: a");
            break;
        case ROUND:
        case CURLY:
            add_times(1, "all: ");
            add_times(32000, i == ROUND ? "$(" : "${");
            break;
        case ONE_BUCKET:
            for (int n = 0; n < 2500; n++) {
                add_times(1, colliding("v", 128, &k));
                add_times(1, " = 1\n");
            }
            add_times(1, "all:\n");
            break;
        case PRODUCT:
            for (; k < 3000; k++) {
                snprintf(line, sizeof(line), "t%u ", k);
                add_times(1, line);
            }
            add_times(1, ": ");
            add_times(12000, "a ");
            break;
        case PATTERNS:
        case SEARCH:
            for (; k < 1500; k++) {
                snprintf(line, sizeof(line), i == SEARCH ? "%%.q: n v%u\n\t\n" : "%%x%u:\n\t\n", k);
                add_times(1, line);
            }
            add_times(1, i == SEARCH ? "all: a/b/c/d/e/f.q\n" : "all:\n\ttrue\n-include");
            for (k = 0; i == PATTERNS && k < 1500; k++) {
                snprintf(line, sizeof(line), " i%u", k);
                add_times(1, line);
            }
            break;
        case INCLUDED_BUCKET:
            add_times(1, "all:\n\ttrue\n");
            for (int n = 0; n < 1500; n++) {
                if (n % 50 == 0)
                    add_times(1, "\n-include");
                add_times(1, " ");
                add_times(1, colliding("i", 512, &k));
            }
            break;
        case SAME_INCLUDED:
            add_times(1, "%x:\n\ttrue\nall:\n\ttrue\n-include");
            add_times(15000, " i");
        }
        add_times(1, "\n");
        put("Makefile", big);
        start("");
        int steps;
        unsigned most;
        const double ms = longest_pass(&steps, &most);
        printf("%s: %d passes, the longest %.2f ms and %u KB\n", t[i].what, steps, ms, most / 1024);
        CHECK(ms < 200);                        // under ASan, on a PC that is busy
        CHECK(most <= MK_WORK_STEP + t[i].over);
        CHECK(most >= t[i].least);
        CHECK_EQ(failed, t[i].says != NULL);
        CHECK(!t[i].says || has(t[i].says));
    }
}

// What a run counts after `text`, with a list of 5000 files in place of its #, has been read: the goal's less another's.
static unsigned counted(const char *before, const char *after, const char *goal) {
    unsigned work[2];
    for (int i = 0; i < 2; i++) {
        big_n = 0;
        add_times(1, before);
        add_times(5000, " a.c");
        add_times(1, after);
        add_times(1, "none:\n");
        put("Makefile", big);
        CHECK(make(i ? "none" : goal));
        work[i] = run_work;
    }
    return work[0] - work[1];
}

TEST(a_long_list_counts_each_time_it_is_walked) {
    enum { ONCE = 4900 * MK_WORK_NODE };          // (the goals' names cost a little too)
    fresh("ours");
    put_old("a.c", 50);
    put("q", "");                                   // up to date: is each done, is one newer
    CHECK(counted("q:", "\n\ttrue\n", "q") >= 2 * ONCE);
    sys("rm '%s/q'", sh.cwd);                               // no recipe: is each done, is it for the built-in rules
    CHECK(counted("q:", "\n", "q") >= 2 * ONCE);
    // ... and a pattern whose file isn't there: does q's own rule name it
    CHECK(counted("qq:", "\nq%: no%\n\ttrue\n", "qq") >= 3 * ONCE);
}

// Many targets with many files, all with long names, are more work than a line may be expanded with, and fine.
TEST(a_large_rule_is_recorded) {
    fresh("ours");
    char name[242];
    memset(name, 'n', sizeof(name) - 1);
    name[sizeof(name) - 1] = '\0';
    big_n = 0;
    big[0] = '\0';
    for (int i = 0; i < 200; i++) {
        char end[8];
        snprintf(end, sizeof(end), i == 100 ? ": %03d" : " %03d", i);
        add_times(1, i ? end : "all");
        add_times(1, name);
    }
    add_times(1, "\nnone:\n");
    put("Makefile", big);
    start("none");
    int steps;
    unsigned most;
    longest_pass(&steps, &most);
    CHECK(!failed);
    CHECK(most > MK_WORK_LINE && most < MK_WORK_RULE);
}

// What one line is charged ends it, and a pass ends with the line that filled it.
TEST(a_pass_does_so_much) {
    for (int kind = 0; kind < 2; kind++) {
        mk_t *mk = mk_new();
        big_n = 0;
        add_times(1, kind ? "E =\nB = $(E:" : "B = ");
        add_times(20000, "x");
        add_times(1, kind ? "=y)\n" : "\n");
        for (int i = 0; i < 40; i++)
            add_times(1, "C := $(B)$(B:x=)$(B:x=)\n");
        CHECK(mk && mk_text(mk, big, big_n));
        bool done = false, ok = true;
        unsigned passes = 0;
        while (mk && ok && !done) {
            unsigned was = mk_work(mk);
            ok = mk_read(mk, &done);
            CHECK(mk_work(mk) - was <= MK_WORK_STEP + MK_WORK_LINE + MK_TEXT_MAX);
            passes++;
        }
        CHECK(!ok || passes > 5);
        mk_free(mk);
    }
}

// Root hears once that others can change what its make runs.
TEST(others_files_are_told) {
    fresh("ours");
    put("Makefile", "all:\n\ttrue\n-include a.d b.d\n");
    put("a.d", "all: x\nx:\n");
    put("b.d", "all: x\n");
    static const char *const files[] = {"Makefile", "a.d", "b.d"};
    for (int i = 0; i < 3; i++) {
        others_file = files[i];
        put("x", "");
        CHECK(make(""));
        char line[64];
        snprintf(line, sizeof(line), "make: warning: %s\n", files[i]);
        CHECK(has(line));
    }
    others_file = NULL;
    CHECK(make(""));
    CHECK(!strstr(said, "warning"));
}

TEST(limits) {
    fresh("ours");
    // Exponential: refused by the count of lookups, not after an age.
    put("Makefile", "A = $(B)$(B)$(B)$(B)$(B)$(B)$(B)$(B)\nB = $(C)$(C)$(C)$(C)$(C)$(C)$(C)$(C)\n"
                    "C = $(D)$(D)$(D)$(D)$(D)$(D)$(D)$(D)\nD = $(E)$(E)$(E)$(E)$(E)$(E)$(E)$(E)\n"
                    "E = $(F)$(F)$(F)$(F)$(F)$(F)$(F)$(F)\nF =\nall: $(A)\n");
    CHECK(!make(""));
    CHECK(has("Makefile:7:") && has("too many variables"));
    // A recipe's line of 256 bytes runs, one of 257 doesn't.
    char mk[600] = "all:\n\ttrue ", *p = mk + strlen(mk);
    memset(p, 'x', 251);
    strcpy(p + 251, "\n");
    put("Makefile", mk);
    CHECK(make(""));
    strcpy(p + 251, "y\n");
    put("Makefile", mk);
    CHECK(!make(""));
    CHECK(has("the line has 257 bytes, the shell takes 256"));
    CHECK_EQ(lines, 0);
    // The most a Makefile can ask for is done a little a pass: none takes the main loop's time.
    for (int kind = 0; kind < 4; kind++) {
        size_t n = (size_t)snprintf(big, sizeof(big), "A = $(B)$(B)$(B)$(B)$(B)$(B)$(B)$(B)\nB = $(C)$(C)$(C)$(C)$(C)$(C)"
                                    "$(C)$(C)\nC = $(D)$(D)$(D)$(D)$(D)$(D)$(D)$(D)\nD =\nall: a.c\n");
        while (n + 40 < sizeof(big))
            n += (size_t)snprintf(big + n, sizeof(big) - n, kind == 0 ? "X := $A\n" : kind == 1 ? "\t$A\n"
                                    : kind == 2 ? "v%zu = 1\n" : "all all all all: a.c\n", n);
        put("Makefile", big);
        put_old("a.c", 50);
        start("");
        int steps;
        unsigned work;
        const double most = longest_pass(&steps, &work);
        CHECK(!failed);
        CHECK(steps > 50);
        printf("kind %d: %d passes, the longest %.2f ms\n", kind, steps, most);
        CHECK(most < 50);                       // under ASan, on a PC that is busy
    }
}

// --- SOS's own ------------------------------------------------------------------------------------

TEST(words) {
    fresh("ours");
    put_old("a.c", 50);
    CHECK(!make(""));
    CHECK(has("no such file here"));
    put("Makefile", "all: prog\nprog: a.c\n\tcp a.c prog\n");
    CHECK(make("prog"));
    CHECK(!strcmp(said, "cp a.c prog\n"));
    CHECK(make("prog"));
    CHECK(!strcmp(said, "make: prog is up to date\n"));
    CHECK(make(""));
    CHECK(!strcmp(said, "make: nothing to do for all\n"));
    CHECK(make("-nB prog"));
    CHECK(!strcmp(said, "cp a.c prog\n"));
    CHECK_EQ(lines, 0);
    CHECK(!make("-f Makefile -f Makefile"));
    CHECK(has("usage: make"));
    CHECK(!make("-j 4"));
    CHECK(has("usage: make"));
    CHECK(!make("-f other"));
    CHECK(has("other: no such file"));
    char *argv[] = {strdup("make"), strdup("V=  led"), strdup("-n"), NULL};
    put("other", "all:\n\techo '$(V)'\n");
    put("GNUmakefile", "all:\n\techo '$(V)'\n");
    said[0] = '\0';
    make_command(&sh, 3, argv, &fs);            // blanks before a value aren't its own
    while (step(false))
        ;
    CHECK(has("echo 'led'\n"));
    for (int i = 0; i < 3; i++)
        free(argv[i]);
    sys("rm '%s/GNUmakefile'", sh.cwd);
    CHECK(!make("SHELL=x"));
    CHECK(has("make: SHELL means"));
    // A name as `make` is given it, and a Makefile by its other name.
    put("other", "x:\n\techo $@ >> log\n");
    CHECK(make("-f other ./x"));
    // A file from the future is said once.
    put_old("a.c", -5000);
    put_old("prog", -6000);
    CHECK(make("prog"));
    CHECK(has("is dated in the future"));
    CHECK(!strstr(strstr(said, "future") + 1, "future"));
}

static void dated(const char *name, long nsec) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", sh.cwd, name);
    struct timespec t[2] = {{1700000000, nsec}, {1700000000, nsec}};
    CHECK_EQ(utimensat(AT_FDCWD, path, t, 0), 0);
}

// A file saved in the second its target was made in: newer, older, and of the same moment.
TEST(within_a_second) {
    fresh("ours");
    put("a.c", "x\n");
    put("Makefile", "prog: a.c\n\tcp a.c prog\n");
    put("prog", "x\n");
    dated("a.c", 2000);
    dated("prog", 1000);
    CHECK(make(""));
    CHECK_EQ(lines, 1);
    dated("prog", 3000);
    CHECK(make(""));
    CHECK_EQ(lines, 0);
    dated("prog", 2000);
    CHECK(make(""));
    CHECK_EQ(lines, 0);
}

// A recipe leaves its file as it was, but for being dated again: made anew if that is since it began.
// A time without a fraction may have lost it.
TEST(dated_again) {
    static const struct { const char *at; long nsec; int lines; } t[] = {
        {"1700000000", 0, 2}, {"1700000000.000001", 1000, 1}, {"1700000000.5", 500000000, 2},
    };
    for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        fresh("ours");
        put("mid", "x\n");
        put("prog", "x\n");
        dated("mid", t[i].nsec);
        dated("prog", t[i].nsec);
        char rules[200];
        snprintf(rules, sizeof(rules), "prog: mid\n\tcp mid prog\nmid: name\n\ttouch -d @%s mid\n.PHONY: name\n", t[i].at);
        put("Makefile", rules);
        clock_at = (fs_time_t){.sec = 1700000000, .nsec = 500000000};
        CHECK(make("prog"));
        CHECK_EQ(lines, t[i].lines);
        clock_at = (fs_time_t){0};
    }
}

TEST(clock_not_set) {
    fresh("ours");
    put_old("a.c", 50);
    put("Makefile", "prog: a.c\n\tcp a.c prog\n");
    clock_set = false;
    CHECK(!make(""));
    CHECK(has("the clock isn't set") && has("-B"));
    CHECK_EQ(lines, 0);
    CHECK(make("-B"));
    CHECK_EQ(lines, 1);
    clock_set = true;
}

TEST(half_written) {
    fresh("ours");
    put_old("a.c", 50);
    put("Makefile", "prog: a.c\n\techo half > prog\n\tfalse\nkept: a.c\n\tfalse\n.PHONY: name\nname:\n"
                    "\techo > name\n\tfalse\n");
    CHECK(!make(""));
    CHECK(has("Makefile:3: prog: failed; stopped") && has("make: removed prog"));
    CHECK(!there("prog"));
    put_old("kept", 90);                        // its recipe didn't touch it
    CHECK(!make("kept"));
    CHECK(there("kept") && !strstr(said, "removed"));
    CHECK(!make("name"));                       // no file is meant
    CHECK(there("name"));
    // Untouched, though dated in the future or in this very second.
    put_old("kept", -5000);
    CHECK(!make("-B kept"));
    CHECK(there("kept") && !strstr(said, "removed"));
    put("Makefile", "all: kept\nkept: other\n\tfalse\nother:\n\ttouch other\n\techo by the way > kept\n");
    sys("rm '%s/kept'", sh.cwd);
    CHECK(!make(""));
    CHECK(there("kept") && !strstr(said, "removed"));   // the other recipe's
    put("kept", "x");
    CHECK(!make("-B kept"));
    put("Makefile", "prog: a.c\n\techo half > prog\n\tfalse\n");
    busy = true;                                // somebody has it open, and keeps it
    CHECK(!make(""));
    CHECK(there("prog") && has("prog may be half-written and is still there: the file is open"));
    busy = false;
}

TEST(ctrl_c) {
    fresh("ours");
    put_old("a.c", 50);
    put("Makefile", "prog: a.c\n\twait 100 echo half > prog\n");
    start("");
    for (int i = 0; i < 20; i++)
        CHECK(step(false));
    CHECK(there("prog"));
    const shell_t *who = NULL;
    CHECK(make_cwd_nth(0, &who) && who == &sh && make_cwd_nth(1, &who) && !make_cwd_nth(2, &who));
    stopping = busy = true;                     // the program ends after its shell has let go
    CHECK(!step(true));
    CHECK(failed && has("Makefile:2: prog: stopped (Ctrl-C)"));
    CHECK(!make_cwd_nth(0, &who));
    make_poll();
    CHECK(there("prog"));
    // A new make waits for that.
    put("Makefile", "prog: a.c\n\techo whole > prog\n");
    start("");
    for (int i = 0; i < 20; i++) {
        make_poll();
        CHECK(step(false));
    }
    CHECK_EQ(lines, 0);
    stopping = false;
    now_us += 60000;
    make_poll();                                // it has ended, but its file isn't closed
    CHECK(there("prog"));
    busy = false;
    now_us += 60000;
    make_poll();
    CHECK(!there("prog") && !strcmp(noted, "prog removed"));
    while (step(false))
        ;
    CHECK(!failed && there("prog"));
    // One that never lets go is given up, and the log says so.
    put("Makefile", "x: a.c\n\twait 100 echo half > x\n");
    start("");
    for (int i = 0; i < 20; i++)
        step(false);
    busy = true;
    step(true);
    now_us += 31000000;
    make_poll();
    CHECK(there("x") && !strcmp(noted, "x the file is open"));
    busy = false;
    // Before anything runs, and with no recipe running, there is nothing to remove.
    start("");
    noted[0] = '\0';
    CHECK(!step(true));
    CHECK(has("make: stopped (Ctrl-C)"));
    make_poll();
    CHECK(!noted[0]);
}

TEST(another_card) {
    fresh("ours");
    put_old("a.c", 50);
    put("Makefile", "prog: a.c\n\twait 100 echo half > prog\n\ttouch no\n");
    start("");
    for (int i = 0; i < 20; i++)
        step(false);
    the_card = 2;                               // stopped, and then the card is changed: not our file
    step(true);
    the_card = 3;
    noted[0] = '\0';
    make_poll();
    CHECK(there("prog"));
    CHECK(!strcmp(noted, "prog the card was changed"));
    start("-B");
    for (int i = 0; i < 20; i++)
        step(false);
    the_card = 4;
    while (step(false))
        ;
    CHECK(failed && has("the card was changed"));
    CHECK(!there("no") && there("prog"));
}

TEST(directories) {
    fresh("ours");
    sys("mkdir '%s/sub'", sh.cwd);
    char mk[600], was[sizeof(sh.cwd)];
    snprintf(mk, sizeof(mk), "all:\n\tcd %s/sub\n\techo here > here\n", sh.cwd);
    put("Makefile", mk);
    memcpy(was, sh.cwd, sizeof(was));
    CHECK(make(""));                            // each line starts where make did
    CHECK(there("here"));
    CHECK(!strcmp(was, sh.cwd));                // and the shell hasn't moved
}

TEST(waits_for_room) {
    fresh("ours");
    put("Makefile", "all:\n\ttrue\n");
    room = false;
    start("");
    for (int i = 0; i < 10; i++)
        CHECK(step(false));
    CHECK_EQ(lines, 0);
    room = true;
    while (step(false))
        ;
    CHECK_EQ(lines, 1);
}

int main(int argc, char **argv) {
    const char *dir = getenv("MAKE_DIR");       // `make <arguments>` there, no tests (sdk/tests/self.sh)
    if (dir) {
        char args[256] = "";
        for (int i = 1; i < argc; i++)
            snprintf(args + strlen(args), sizeof(args) - strlen(args), "%s ", argv[i]);
        snprintf(sh.cwd, sizeof(sh.cwd), "%s", dir);
        bool ok = make(args);
        fputs(said, stdout);
        return ok ? 0 : 1;
    }
    if (test_args(argc, argv))
        return 2;
    snprintf(top, sizeof(top), "/tmp/test_make.XXXXXX");
    if (!mkdtemp(top))
        return 2;
    RUN(projects);
    RUN(random_projects);
    RUN(random_patterns);
    RUN(random_included);
    RUN(headers);
    RUN(a_recipe_keeps_its_messages);
    RUN(refused);
    RUN(limits);
    RUN(work_is_what_is_read);
    RUN(a_pass_does_so_much);
    RUN(a_long_list_counts_each_time_it_is_walked);
    RUN(a_large_rule_is_recorded);
    RUN(others_files_are_told);
    RUN(words);
    RUN(within_a_second);
    RUN(dated_again);
    RUN(clock_not_set);
    RUN(half_written);
    RUN(ctrl_c);
    RUN(another_card);
    RUN(directories);
    RUN(waits_for_room);
    CHECK_EQ(heap_tag_used(HEAP_SHELL), 0);
    sys("rm -rf '%s'", top);
    test_failures += test_unknown_names();
    printf("%d checks, %d failures\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
