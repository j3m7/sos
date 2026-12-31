// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/shell/globexp.c: a line's patterns over a directory tree. Input, as text: a digit (which request
// for memory fails; 0: none), the command line, then one entry of the tree a line, its path from the
// root: "a/b" a file, "a/b/" a directory, "a/+" 300 files in a, "a/!" a read of a that fails after the
// entries so far. Directories on the way are made.
//
// Checked against a plain expansion written here, without limits:
//   - a line that runs has every word the pattern stands for, in order, or the word as typed
//     when there is none; never a part of them: `rm` would delete what it got;
//   - a pattern left as typed though it matches is no file command's;
//   - a directory that can't be read refuses a file command's line;
//   - a refused line gives its memory back, and its reason is true: no line is refused for nothing.

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/heaptag.h"
#include "shell/glob.h"
#include "shell/globexp.h"
#include "shell/shell.h"
#include "shell/words.h"

#include "fuzz.h"
#include "heap_fail.h"

#define MUST(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)

// --- the tree ------------------------------------------------------------------------------------

#define NAME_MAX_BYTES 255
#define NODES_MAX 1500

typedef struct {
    int parent;
    bool dir;
    int bad_after;                          // its read fails after so many entries; -1: never
    int entries;
    char *name;
} node_t;

static node_t nodes[NODES_MAX];             // 0: the root, and the working directory
static int nnodes;

static int child(int parent, const char *name, size_t n) {
    for (int i = 1; i < nnodes; i++)
        if (nodes[i].parent == parent && strlen(nodes[i].name) == n && !memcmp(nodes[i].name, name, n))
            return i;
    return -1;
}

// The entry `name` of `parent`, made if it isn't there. -1: there is no such thing on a card.
static int make(int parent, const char *name, size_t n, bool dir) {
    if (!n || n > NAME_MAX_BYTES || (n == 1 && name[0] == '.') || (n == 2 && !memcmp(name, "..", 2)))
        return -1;
    int i = child(parent, name, n);
    if (i >= 0)
        return nodes[i].dir == dir ? i : -1;
    if (nnodes == NODES_MAX)
        return -1;
    nodes[nnodes] = (node_t){.parent = parent, .dir = dir, .bad_after = -1, .name = strndup(name, n)};
    nodes[parent].entries++;
    return nnodes++;
}

static void add_path(const char *p) {
    int at = 0;
    for (const char *slash; (slash = strchr(p, '/')); p = slash + 1)
        if (slash != p && (at = make(at, p, (size_t)(slash - p), true)) < 0)
            return;
    if (!strcmp(p, "!")) {
        nodes[at].bad_after = nodes[at].entries;
    } else if (!strcmp(p, "+")) {
        for (int i = 0; i < 300; i++) {
            char name[8];
            int n = snprintf(name, sizeof(name), "n%d", i);
            make(at, name, (size_t)n, false);
        }
    } else {
        make(at, p, strlen(p), false);
    }
}

// The directory `path` names, as an open finds it; -1: none.
static int find(const char *path) {
    int at = 0;
    while (*path) {
        size_t n = strcspn(path, "/");
        if (n == 2 && !memcmp(path, "..", 2)) {
            at = nodes[at].parent;
        } else if (n && !(n == 1 && *path == '.')) {
            at = child(at, path, n);
            if (at < 0 || !nodes[at].dir)
                return -1;
        }
        path += n + (path[n] == '/');
    }
    return at;
}

// --- the reader ----------------------------------------------------------------------------------

typedef struct {
    glob_fs_t fs;
    int dir, at, given;                     // dir -1: none open
    char *name;                             // the entry given last, gone at the next call
    // Over the whole line: what its limits count.
    bool failed;
    size_t opens, entries, bytes;           // bytes: of the paths a match could make
    size_t dir_len;
} reader_t;

static glob_open_t rd_open(glob_fs_t *fs, const char *path) {
    reader_t *r = (reader_t *)(void *)fs;
    MUST(r->dir < 0);
    r->opens++;
    r->dir = find(path);
    r->at = r->given = 0;
    r->dir_len = strlen(path);
    return r->dir < 0 ? GLOB_OPEN_NONE : GLOB_OPEN_OK;
}

static const char *rd_next(glob_fs_t *fs, bool *dir) {
    reader_t *r = (reader_t *)(void *)fs;
    MUST(r->dir >= 0);
    free(r->name);
    r->name = NULL;
    if (nodes[r->dir].bad_after == r->given) {
        fs->why = "can't read: disk error";
        r->failed = true;
        return NULL;
    }
    while (++r->at < nnodes) {
        if (nodes[r->at].parent != r->dir)
            continue;
        r->given++;
        r->entries++;
        r->name = strdup(nodes[r->at].name);
        r->bytes += r->dir_len + strlen(r->name) + 5;     // with a '/', the last '/' or "./", the NUL
        *dir = nodes[r->at].dir;
        return r->name;
    }
    return NULL;
}

static void rd_close(glob_fs_t *fs) {
    reader_t *r = (reader_t *)(void *)fs;
    MUST(r->dir >= 0);
    r->dir = -1;
}

// --- the plain expansion -------------------------------------------------------------------------

typedef struct {
    char **v;
    size_t n, cap;
} list_t;

static void add(list_t *l, char *s) {
    if (l->n == l->cap)
        l->v = realloc(l->v, (l->cap = 2 * l->cap + 16) * sizeof(*l->v));
    l->v[l->n++] = s;
}

static void drop(list_t *l) {
    for (size_t i = 0; i < l->n; i++)
        free(l->v[i]);
    free(l->v);
    *l = (list_t){0};
}

static char *text3(const char *a, const char *b, const char *c) {
    size_t n = strlen(a) + strlen(b) + strlen(c) + 1;
    char *s = malloc(n);
    snprintf(s, n, "%s%s%s", a, b, c);
    return s;
}

static char *under(const char *dir, const char *name) {
    size_t n = strlen(dir);
    return text3(dir, n && *name && dir[n - 1] != '/' ? "/" : "", name);
}

static int by_name(const void *a, const void *b) {
    return glob_compare(*(char *const *)a, *(char *const *)b);
}

#define PATHS_MAX 20000                     // of one pattern: far over any limit of the shell's

// What `pattern` stands for. False: more than PATHS_MAX. *bad: a directory it reads can't be read.
static bool expand(const char *pattern, list_t *out, bool *bad) {
    char *copy = strdup(pattern), *p = copy;
    const bool absolute = *p == '/', only_dirs = pattern[strlen(pattern) - 1] == '/';
    bool wild = false, all = true;
    list_t now = {0};
    add(&now, strdup(absolute ? "/" : ""));
    p += strspn(p, "/");
    while (*p && now.n && all) {
        size_t n = strcspn(p, "/");
        char *next = p + n + strspn(p + n, "/");
        const bool last = !*next;
        p[n] = '\0';
        wild = wild || strpbrk(p, "*?");
        list_t found = {0};
        for (size_t g = 0; g < now.n && all; g++) {
            if (!wild || !strcmp(p, ".") || !strcmp(p, "..")) {
                add(&found, under(now.v[g], p));
                continue;
            }
            int dir = find(now.v[g]);
            *bad |= dir >= 0 && nodes[dir].bad_after >= 0;
            for (int i = 1; dir >= 0 && i < nnodes && all; i++) {
                if (nodes[i].parent != dir || !glob_match(p, nodes[i].name) ||
                    (!nodes[i].dir && (!last || only_dirs)))
                    continue;
                char *path = under(now.v[g], nodes[i].name);
                add(&found, last && only_dirs ? text3(path, "/", "") : strdup(path));
                free(path);
                all = found.n < PATHS_MAX;
            }
        }
        drop(&now);
        now = found;
        p = next;
    }
    free(copy);
    if (!all) {
        drop(&now);
        return false;
    }
    if (now.n)
        qsort(now.v, now.n, sizeof(*now.v), by_name);
    for (size_t i = 0; i < now.n && !absolute; i++) {     // no option, no count
        char *s = now.v[i];
        if (*s == '-' || (*s && s[strspn(s, "0123456789")] == '\0')) {
            now.v[i] = text3("./", s, "");
            free(s);
        }
    }
    *out = now;
    return true;
}

// --- the line ------------------------------------------------------------------------------------

static unsigned what(void *ctx, const char *name, bool after_pipe) {
    (void)ctx;
    static const struct {
        const char *name;
        unsigned flags;
    } known[] = {
        {"rm", SHELL_PATH | SHELL_GLOB},
        {"tar", SHELL_PATH | SHELL_GLOB},
        {"grep", SHELL_PATH | SHELL_GLOB},
        {"cp", SHELL_PATH | SHELL_GLOB | SHELL_GLOB_DEST},
        {"lua", SHELL_PATH},
        {"echo", 0},
        {"watch", SHELL_KEEPS},
    };
    if (after_pipe && (!strcmp(name, "tee") || !strcmp(name, "head")))
        return GLOBEXP_KNOWN | GLOBEXP_STAGE;
    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++)
        if (!strcmp(name, known[i].name))
            return GLOBEXP_KNOWN | known[i].flags;
    return 0;
}

// The words the expander got.
typedef struct {
    char *v[GLOB_WORDS_MAX];
    unsigned char kind[GLOB_WORDS_MAX];
    unsigned char role[GLOB_WORDS_MAX];
    int n;
} given_t;

static bool is_pattern(const given_t *g, int i) {
    return g->v[i] && g->role[i] != GLOB_ROLE_NONE && (g->kind[i] & WORD_GLOB);
}

// It ran: the words are those given, each pattern's in its place.
static void check_words(const given_t *g, const words_t *w, bool changed) {
    int at = 0;
    for (int i = 0; i < g->n; i++) {
        MUST(at < w->n);
        if (!is_pattern(g, i)) {
            MUST(w->kind[at] == g->kind[i] && w->v[at] == g->v[i]);
            at++;
            continue;
        }
        const bool file = g->role[i] >= GLOB_ROLE_MANY;     // a file command's: all of it or nothing
        list_t want = {0};
        bool bad = false;
        const bool all = expand(g->v[i], &want, &bad);
        MUST(!file || (all && !bad && !(g->kind[i] & WORD_GLOB_QUOTED)));
        MUST(!file || want.n <= 1 || g->role[i] == GLOB_ROLE_MANY);
        if (w->v[at] == g->v[i]) {                          // as typed
            MUST(w->kind[at] == g->kind[i] && (!file || !want.n));
            at++;
        } else {
            MUST(all && !bad && want.n && want.n <= (size_t)(w->n - at));
            for (size_t k = 0; k < want.n; k++, at++)
                MUST(w->kind[at] == WORD_PLAIN && w->v[at] && !strcmp(w->v[at], want.v[k]));
        }
        drop(&want);
    }
    MUST(at == w->n && !w->v[at]);
    MUST(w->n <= GLOB_WORDS_MAX && (!changed || w->cap >= w->n + 3));
}

// It was refused: for something that is so.
static void check_why(const given_t *g, const char *why, const reader_t *r, size_t line_len) {
    if (!strncmp(why, "not enough free memory", 22)) {
        MUST(heap_failed());
    } else if (!strncmp(why, "can't read", 10)) {
        MUST(r->failed);
    } else if (!strncmp(why, "too many names", 14)) {
        MUST(r->entries + 16 * r->opens > GLOB_SCAN_MAX);
    } else if (!strncmp(why, "too many matches", 16)) {     // two copies of each path at most are held
        MUST(2 * r->entries + (size_t)g->n > GLOB_WORDS_MAX ||
             2 * r->bytes + (2 * r->entries + 4) * line_len > GLOB_BYTES_MAX);    // the parts joined as typed
    } else {
        const bool mixes = !strncmp(why, "mixes", 5);
        MUST(mixes || !strncmp(why, "ambiguous", 9));
        bool so = false;
        for (int i = 0; i < g->n && !so; i++) {
            if (!is_pattern(g, i) || g->role[i] < GLOB_ROLE_MANY)
                continue;
            list_t want = {0};
            bool bad = false;
            so = mixes ? g->kind[i] & WORD_GLOB_QUOTED
                       : g->role[i] > GLOB_ROLE_MANY && (!expand(g->v[i], &want, &bad) || want.n > 1);
            drop(&want);
        }
        MUST(so);
    }
}

// Expand the patterns of `w` whose roles are in g->role. False: refused.
static bool run_words(words_t *w, given_t *g, size_t line_len, void **block) {
    g->n = w->n;
    unsigned most = GLOB_ROLE_NONE;
    for (int i = 0; i < w->n; i++) {
        g->v[i] = w->v[i];
        g->kind[i] = w->kind[i];
        if (is_pattern(g, i) && g->role[i] > most)
            most = g->role[i];
    }
    MUST(globexp_need(w, g->role) == most);
    *block = NULL;
    if (most == GLOB_ROLE_NONE)
        return true;
    reader_t r = {.fs = {rd_open, rd_next, rd_close, NULL}, .dir = -1};
    const size_t held = heap_tag_used(HEAP_EDIT);
    const char *why = globexp_run(w, g->role, &r.fs, block);
    MUST(r.dir < 0);                        // each directory opened was closed
    free(r.name);
    if (why) {
        MUST(!*block && heap_tag_used(HEAP_EDIT) == held);
        check_why(g, why, &r, line_len);
        return false;
    }
    MUST(*block || heap_tag_used(HEAP_EDIT) == held);
    check_words(g, w, *block);
    return true;
}

// As the shell does it: a command's own name first, if it is a pattern, then the rest by the name found.
static void run_line(char *line) {
    const size_t len = strlen(line);
    words_t w;
    if (words_split(line, &w))
        return;
    given_t g;
    void *names = NULL, *rest = NULL;
    if (globexp_names(&w, what, NULL, g.role))
        run_words(&w, &g, len, &names);         // refused, for want of memory: the name stays as typed
    globexp_roles(&w, what, NULL, g.role);
    run_words(&w, &g, len, &rest);
    heap_release(HEAP_EDIT, rest);
    heap_release(HEAP_EDIT, names);
    MUST(!heap_tag_used(HEAP_EDIT));
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    const uint8_t digit = fuzz_byte(&data, &size);
    char *text = malloc(size + 1);
    memcpy(text, data, size);
    text[size] = '\0';
    nodes[0] = (node_t){.dir = true, .bad_after = -1, .name = strdup("")};
    nnodes = 1;
    char *rest = text, *line = strsep(&rest, "\n");
    while (rest)
        add_path(strsep(&rest, "\n"));
    heap_fail_nth(digit >= '0' && digit <= '9' ? digit - '0' : 0);
    if (strlen(line) <= SHELL_LINE_MAX)
        run_line(line);
    for (int i = 0; i < nnodes; i++)
        free(nodes[i].name);
    free(text);
    return 0;
}
