// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See makefile.h.

#include "make/makefile.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "core/heaptag.h"

#define CHUNK 4096u
#define BUCKETS 128u
#define FILE_BUCKETS 512u
#define WORK_VAR 1024u                  // a variable, in bytes of mk_work(): `A=$(B)$(B)`, `B=$(C)$(C)`... grows without end
#define READ_LINES 32                   // lines read in one pass

typedef struct chunk {
    struct chunk *next;
    size_t used, size;
} chunk_t;

typedef struct var {
    struct var *next;
    uint32_t hash;
    const char *name, *value;
    size_t name_n, value_n;
    bool now;                           // `:=`: the value is expanded already
    bool fixed;                         // the command line's
    bool busy;                          // being expanded
} var_t;

struct mk {
    chunk_t *chunks;
    size_t kept;
    var_t *vars[BUCKETS];
    mk_file_t *hash[FILE_BUCKETS];
    mk_file_t *first;
    mk_pattern_t *patterns, *patterns_last;
    char *out;                          // what is being expanded
    size_t out_len, out_cap;
    unsigned work, line_work;           // mk_work(), and where this line's began
    unsigned line_most;                 // ... and how much it may be
    unsigned mark;
    char *in, *stop;                    // the text still to be read
    unsigned next_line;
    mk_name_t *included, *included_last;    // the files of all `-include`s
    const mk_name_t *wanted;            // ... from here on not read yet
    const char *from;                   // the one being read
    struct {                            // where the Makefile goes on after it
        char *in, *stop;
        unsigned next_line;
    } outer;
    const mk_file_t *of;                // `$@`'s file, or NULL outside a recipe
    unsigned line;                      // where we are
    char why[MK_WHY_MAX];
    // The rule being read: recorded at the next line that isn't its recipe's.
    mk_name_t *targets, *deps;
    mk_name_t *spare;                   // of rules that are recorded
    mk_line_t *recipe, *recipe_last;
    unsigned rule_line;
    bool rule, recipe_seen;
};

static bool fail(mk_t *mk, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static bool fail(mk_t *mk, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(mk->why, sizeof(mk->why), fmt, ap);
    va_end(ap);
    return false;
}

const char *mk_why(const mk_t *mk) {
    return mk->why;
}

unsigned mk_why_line(const mk_t *mk) {
    return mk->line;
}

static uint32_t hash_of(const char *s, size_t n) {
    uint32_t h = 2166136261u;
    for (; n; s++, n--)
        h = (h ^ (unsigned char)*s) * 16777619u;
    return h;
}

// --- memory -------------------------------------------------------------------------------------

static void *keep(mk_t *mk, size_t n) {
    n = (n + 7u) & ~(size_t)7;
    if (!mk->chunks || mk->chunks->size - mk->chunks->used < n) {
        size_t size = n > CHUNK ? n : CHUNK;
        chunk_t *c = mk->kept + size > MK_ARENA_MAX
                         ? NULL : heap_alloc_reserved_in(HEAP_SHELL, HEAP_BULK, sizeof(*c) + size);
        if (!c) {
            fail(mk, "out of memory");
            return NULL;
        }
        *c = (chunk_t){.next = mk->chunks, .size = size};
        mk->chunks = c;
        mk->kept += size;
    }
    void *p = (char *)(mk->chunks + 1) + mk->chunks->used;
    mk->chunks->used += n;
    return memset(p, 0, n);
}

static const char *keep_text(mk_t *mk, const char *s, size_t n) {
    char *p = keep(mk, n + 1);
    if (p)
        memcpy(p, s, n);
    return p;
}

mk_t *mk_new(void) {
    mk_t *mk = heap_zalloc(HEAP_SHELL, sizeof(*mk));
    if (!mk)
        return NULL;
    var_t *cc = keep(mk, sizeof(*cc));
    if (!cc) {
        mk_free(mk);
        return NULL;
    }
    *cc = (var_t){.hash = hash_of("CC", 2), .name = "CC", .name_n = 2, .value = "cc", .value_n = 2, .now = true};
    mk->vars[cc->hash % BUCKETS] = cc;
    return mk;
}

void mk_free(mk_t *mk) {
    if (!mk)
        return;
    while (mk->chunks) {
        chunk_t *c = mk->chunks;
        mk->chunks = c->next;
        heap_release(HEAP_SHELL, c);
    }
    heap_release(HEAP_SHELL, mk->out);
    heap_release(HEAP_SHELL, mk);
}

// --- variables ---------------------------------------------------------------------------------

static bool name_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
           c == '-' || c == '.';
}

static bool blank(char c) {
    return c == ' ' || c == '\t';
}

// Loops over text or a list that a Makefile makes longer count here, before they run where they can.
static bool work(mk_t *mk, size_t n) {
    mk->work += (unsigned)n;
    return mk->work - mk->line_work <= mk->line_most || fail(mk, "too many variables and names for one line");
}

static void work_from_here(mk_t *mk, unsigned most) {
    mk->line_work = mk->work;
    mk->line_most = most;
}

unsigned mk_work(const mk_t *mk) {
    return mk->work;
}

void mk_worked(mk_t *mk, size_t n) {
    mk->work += (unsigned)n;
}

static bool put(mk_t *mk, const char *s, size_t n) {
    if (mk->out_len + n > MK_EXPAND_MAX)
        return fail(mk, "expands to more than %u KB", MK_EXPAND_MAX / 1024);
    if (mk->out_len + n + 1 > mk->out_cap) {
        size_t cap = mk->out_cap ? mk->out_cap : 512;
        while (cap < mk->out_len + n + 1)
            cap *= 2;
        char *p = heap_alloc_reserved_in(HEAP_SHELL, HEAP_BULK, cap);
        if (!p)
            return fail(mk, "out of memory");
        if (mk->out_len)
            memcpy(p, mk->out, mk->out_len);
        heap_release(HEAP_SHELL, mk->out);
        mk->out = p;
        mk->out_cap = cap;
    }
    if (n)
        memcpy(mk->out + mk->out_len, s, n);
    mk->out_len += n;
    mk->out[mk->out_len] = '\0';
    return work(mk, n);
}

static var_t *var_find(mk_t *mk, const char *name, size_t n, uint32_t hash) {
    mk->work += (unsigned)n;
    for (var_t *v = mk->vars[hash % BUCKETS]; v; v = v->next) {
        mk->work += MK_WORK_NODE;
        if (v->hash != hash || v->name_n != n)
            continue;
        mk->work += (unsigned)n;
        if (!memcmp(v->name, name, n))
            return v;
    }
    return NULL;
}

static bool expand(mk_t *mk, const char *s, size_t n, unsigned depth);

// `$@`, `$<`, `$^`: the names with a space between, each once.
static bool automatic(mk_t *mk, char c) {
    if (!mk->of)
        return fail(mk, "$%c means something only in a recipe", c);
    if (c == '@')
        return put(mk, mk->of->name, strlen(mk->of->name));
    const mk_dep_t *first = mk->of->deps;
    mk->mark++;
    for (const mk_dep_t *d = first; d; d = d->next) {
        if (c == '<')
            return put(mk, d->file->name, strlen(d->file->name));
        if (!work(mk, MK_WORK_NODE))
            return false;
        if (d->file->mark == mk->mark)
            continue;
        d->file->mark = mk->mark;
        if ((d != first && !put(mk, " ", 1)) || !put(mk, d->file->name, strlen(d->file->name)))
            return false;
    }
    return true;
}

// `$(name:from=to)`: the value is at `start` of the output; each word's ending `from` becomes `to`.
static bool new_endings(mk_t *mk, size_t start, const char *from, size_t from_n, const char *to,
                        size_t to_n) {
    size_t n = mk->out_len - start;
    if (!work(mk, 2 * n))
        return false;
    char *was = heap_alloc_reserved_in(HEAP_SHELL, HEAP_BULK, n + 1);
    if (!was)
        return fail(mk, "out of memory");
    memcpy(was, mk->out + start, n);
    was[n] = '\0';
    mk->out_len = start;
    bool ok = true;
    for (char *p = was; ok;) {
        while (blank(*p))
            p++;
        if (!*p)
            break;
        size_t w = strcspn(p, " \t");
        bool ends = w >= from_n && !memcmp(p + w - from_n, from, from_n);
        ok = (mk->out_len == start || put(mk, " ", 1)) && put(mk, p, ends ? w - from_n : w) &&
             (!ends || put(mk, to, to_n));
        p += w;
    }
    heap_release(HEAP_SHELL, was);
    if (ok)
        mk->out[mk->out_len] = '\0';
    return ok;
}

// What is between the brackets of `$(...)`.
static bool reference(mk_t *mk, const char *s, size_t n, unsigned depth) {
    if (n == 1 && strchr("@<^", *s))
        return automatic(mk, *s);
    if (!work(mk, WORK_VAR + n))
        return false;
    size_t name = 0;
    while (name < n && name_char(s[name]))
        name++;
    int shown = n > 40 ? 40 : (int)n;
    if (!name || (name < n && s[name] != ':'))
        return fail(mk, "$(%.*s): only $(NAME) and $(NAME:.a=.b) are known here, no functions", shown, s);
    const char *from = NULL, *to = NULL;
    if (name < n) {
        from = s + name + 1;
        to = memchr(from, '=', (size_t)(s + n - from));
        if (!to || memchr(from, '%', (size_t)(s + n - from)) || memchr(from, '$', (size_t)(s + n - from)) ||
            memchr(from, ' ', (size_t)(s + n - from)) || memchr(to + 1, '=', (size_t)(s + n - to - 1)))
            return fail(mk, "$(%.*s): after the : only endings, as in $(NAME:.a=.b)", shown, s);
    }
    var_t *v = var_find(mk, s, name, hash_of(s, name));
    if (!v)
        return fail(mk, "%.*s isn't set", name > 40 ? 40 : (int)name, s);
    if (v->busy)
        return fail(mk, "%.40s refers to itself", v->name);
    if (depth >= MK_DEPTH_MAX)
        return fail(mk, "%.40s: too many variables in variables", v->name);
    size_t start = mk->out_len;
    v->busy = true;
    bool ok = v->now ? put(mk, v->value, v->value_n) : expand(mk, v->value, v->value_n, depth + 1);
    v->busy = false;
    return ok && (!from || new_endings(mk, start, from, (size_t)(to - from), to + 1, (size_t)(s + n - to - 1)));
}

// Adds `s`, expanded, to the output.
static bool expand(mk_t *mk, const char *s, size_t n, unsigned depth) {
    const char *end = s + n;
    if (!work(mk, n))
        return false;
    while (s < end) {
        const char *d = memchr(s, '$', (size_t)(end - s));
        if (!put(mk, s, (size_t)((d ? d : end) - s)))
            return false;
        if (!d)
            break;
        if (d + 1 == end)
            return fail(mk, "a $ at the end: write $$ for a $");
        char c = d[1];
        if (c == '$') {
            if (!put(mk, "$", 1))
                return false;
            s = d + 2;
        } else if (c == '(' || c == '{') {
            const char *close = memchr(d, c == '(' ? ')' : '}', (size_t)(end - d));
            if (!close)
                return fail(mk, "$%c without its %c", c, c == '(' ? ')' : '}');
            if (!reference(mk, d + 2, (size_t)(close - d - 2), depth))
                return false;
            s = close + 1;
        } else if (strchr("@<^", c) || (name_char(c) && c != '-' && c != '.')) {
            if (!reference(mk, d + 1, 1, depth))
                return false;
            s = d + 2;
        } else {
            return fail(mk, "$%c isn't known here (write $$ for a $)", c < 0x20 || c == 0x7f ? '?' : c);
        }
    }
    return true;
}

static char *expanded(mk_t *mk, const char *s, size_t n) {
    mk->out_len = 0;
    work_from_here(mk, MK_WORK_LINE);
    return put(mk, "", 0) && expand(mk, s, n, 0) ? mk->out : NULL;
}

char *mk_expand_line(mk_t *mk, const mk_file_t *f, const mk_line_t *l) {
    mk->line = l->line;
    mk->of = f;
    char *s = expanded(mk, l->text, strlen(l->text));
    mk->of = NULL;
    return s;
}

// Names GNU make itself reads or sets.
static bool special_name(const char *name, size_t n) {
    static const char *const NAMES[] = {
        "SHELL", "MAKE", "MAKEFLAGS", "MFLAGS", "MAKEFILES", "MAKEFILE_LIST", "MAKECMDGOALS", "MAKELEVEL",
        "MAKEOVERRIDES", "MAKE_VERSION", "MAKE_HOST", "MAKE_COMMAND", "MAKE_RESTARTS", "MAKE_TERMOUT",
        "MAKE_TERMERR", "VPATH", "GPATH", "CURDIR", "SUFFIXES", "GNUMAKEFLAGS",
    };
    for (unsigned i = 0; i < sizeof(NAMES) / sizeof(*NAMES); i++)
        if (strlen(NAMES[i]) == n && !memcmp(NAMES[i], name, n))
            return true;
    return n && *name == '.';
}

static bool assign(mk_t *mk, const char *name, size_t n, const char *value, bool now, bool fixed) {
    for (size_t i = 0; i < n; i++)
        if (!name_char(name[i]))
            return fail(mk, "%.*s: a variable's name is letters, digits, '_', '-' and '.'",
                        n > 40 ? 40 : (int)n, name);
    if (!n)
        return fail(mk, "no name before the =");
    if (special_name(name, n))
        return fail(mk, "%.*s means something to GNU make that this make doesn't do", n > 40 ? 40 : (int)n,
                    name);
    if (now && !(value = expanded(mk, value, strlen(value))))
        return false;
    const uint32_t hash = hash_of(name, n);
    var_t *v = var_find(mk, name, n, hash);
    if (v && v->fixed && !fixed)
        return true;
    const size_t value_n = strlen(value);
    const char *kept = keep_text(mk, value, value_n);
    if (!kept)
        return false;
    if (!v) {
        v = keep(mk, sizeof(*v));
        if (!v || !(v->name = keep_text(mk, name, n)))
            return false;
        v->hash = hash;
        v->name_n = n;
        v->next = mk->vars[hash % BUCKETS];
        mk->vars[hash % BUCKETS] = v;
    }
    v->value = kept;
    v->value_n = value_n;
    v->now = now;
    v->fixed = fixed;
    return true;
}

bool mk_set(mk_t *mk, const char *assignment) {
    mk->line = 0;
    const char *eq = strchr(assignment, '=');
    if (!eq)
        return fail(mk, "no =");
    size_t n = (size_t)(eq - assignment);
    bool now = n && assignment[n - 1] == ':';
    const char *value = eq + 1;
    while (blank(*value))
        value++;
    return assign(mk, assignment, n - (now ? 1 : 0), value, now, true);
}

// --- files -------------------------------------------------------------------------------------

static const char *plain_name(const char *name) {
    while (name[0] == '.' && name[1] == '/') {
        const char *p = name + 1;
        while (*p == '/')
            p++;
        if (!*p)
            break;
        name = p;
    }
    return name;
}

static mk_file_t *file_find(mk_t *mk, const char *name, size_t n, uint32_t hash) {
    mk->work += (unsigned)n;
    for (mk_file_t *f = mk->hash[hash % FILE_BUCKETS]; f; f = f->hash_next) {
        mk->work += MK_WORK_NODE;
        if (f->hash != hash)
            continue;
        mk->work += (unsigned)n;
        if (!strcmp(f->name, name))
            return f;
    }
    return NULL;
}

mk_file_t *mk_find(mk_t *mk, const char *name) {
    name = plain_name(name);
    const size_t n = strlen(name);
    return file_find(mk, name, n, hash_of(name, n));
}

mk_file_t *mk_file(mk_t *mk, const char *name) {
    name = plain_name(name);
    const size_t n = strlen(name);
    const uint32_t hash = hash_of(name, n);
    mk_file_t *f = file_find(mk, name, n, hash);
    if (f)
        return f;
    f = keep(mk, sizeof(*f));
    if (!f || !(f->name = keep_text(mk, name, n)))
        return NULL;
    f->hash = hash;
    f->hash_next = mk->hash[hash % FILE_BUCKETS];
    mk->hash[hash % FILE_BUCKETS] = f;
    return f;
}

mk_file_t *mk_first(const mk_t *mk) {
    return mk->first;
}

const mk_pattern_t *mk_patterns(const mk_t *mk) {
    return mk->patterns;
}

// The name's part a pattern without a '/' is held against: after its last '/'.
static const char *matched_part(const mk_pattern_t *p, const char *name) {
    const char *slash = strchr(p->target, '/') ? NULL : strrchr(name, '/');
    return slash ? slash + 1 : name;
}

// What the % stands for in `part`, in *stem: false if `p` doesn't fit.
static bool stem_of(const mk_pattern_t *p, const char *part, size_t *stem) {
    const char *pc = strchr(p->target, '%');
    size_t before = (size_t)(pc - p->target), after = strlen(pc + 1), n = strlen(part);
    if (n < before + after || memcmp(part, p->target, before) || memcmp(part + n - after, pc + 1, after))
        return false;
    *stem = n - before - after;
    return true;
}

size_t mk_stem(mk_t *mk, const mk_pattern_t *p, const char *name) {
    const char *part = matched_part(p, name);
    size_t n;
    mk->work += (unsigned)(2 * MK_WORK_NODE + (size_t)(part - name) + strlen(part));
    // Nothing for the % is a fit only with a directory before it, as GNU make has it.
    return stem_of(p, part, &n) ? n + (size_t)(part - name) : 0;
}

bool mk_dep_name(const mk_pattern_t *p, const mk_name_t *dep, const char *name, char *out, size_t size) {
    const char *pc = strchr(dep->text, '%');
    int n;
    if (!pc) {
        n = snprintf(out, size, "%s", dep->text);
    } else {
        const char *part = matched_part(p, name);
        const char *stem = part + (strchr(p->target, '%') - p->target);
        size_t stem_n = 0;
        if (!stem_of(p, part, &stem_n))
            return false;
        n = snprintf(out, size, "%.*s%.*s%.*s%s", (int)(part - name), name, (int)(pc - dep->text), dep->text,
                     (int)stem_n, stem, pc + 1);
    }
    return n >= 0 && (size_t)n < size;
}

static bool add_dep(mk_t *mk, mk_dep_t ***end, const char *name) {
    mk_dep_t *d = keep(mk, sizeof(*d));
    if (!d || !(d->file = mk_file(mk, name)) || !work(mk, MK_WORK_NODE))
        return false;
    **end = d;
    *end = &d->next;
    return true;
}

bool mk_apply(mk_t *mk, const mk_pattern_t *p, mk_file_t *f) {
    char name[MK_NAME_MAX + 1];
    mk_dep_t *deps = NULL, **end = &deps;
    work_from_here(mk, MK_WORK_RULE);
    for (const mk_name_t *d = p->deps; d; d = d->next) {
        mk->line = p->line;
        if (!mk_dep_name(p, d, f->name, name, sizeof(name)))
            return fail(mk, "a name over %d bytes", MK_NAME_MAX);
        if (!add_dep(mk, &end, name))
            return false;
    }
    *end = f->deps;
    f->deps = deps;
    f->recipe = p->recipe;
    f->has_recipe = true;
    f->line = p->line;
    f->from = NULL;
    return true;
}

// --- the lines ---------------------------------------------------------------------------------

// The words of `text`, each a file's name.
static bool names(mk_t *mk, char *text, mk_name_t **list) {
    *list = NULL;
    for (char *p = text;;) {
        while (blank(*p))
            p++;
        if (!*p)
            return true;
        size_t n = strcspn(p, " \t");
        char end = p[n];
        p[n] = '\0';
        size_t bad = strcspn(p, ":;=|&*?[]\\()<>\"'`#$!{},");
        if (p[bad])
            return fail(mk, "'%c' can't be in a rule's names (%.40s)", p[bad], p);
        if (*p == '~')
            return fail(mk, "'~' isn't a directory here (%.40s)", p);
        const char *pc = strchr(p, '%');
        if (pc && (strchr(pc + 1, '%') || !strcmp(p, "%")))
            return fail(mk, "%.40s: a pattern has one %% and more than that", p);
        if (n > MK_NAME_MAX)
            return fail(mk, "a name over %d bytes", MK_NAME_MAX);
        const char *name = plain_name(p);
        mk_name_t *w = mk->spare;
        if (w)
            mk->spare = w->next;
        else if (!(w = keep(mk, sizeof(*w))))
            return false;
        // `.d` files name the same headers again and again: one text for all.
        const mk_file_t *f = mk_find(mk, name);
        *w = (mk_name_t){.text = f ? f->name : keep_text(mk, name, strlen(name))};
        if (!w->text || !work(mk, MK_WORK_NODE + n))
            return false;
        *list = w;
        list = &w->next;
        p[n] = end;
        p += n;
    }
}

static void names_done(mk_t *mk, mk_name_t *list) {
    while (list) {
        mk_name_t *w = list;
        list = w->next;
        w->next = mk->spare;
        mk->spare = w;
    }
}

static bool record_pattern(mk_t *mk) {
    if (mk->targets->next)
        return fail(mk, "a pattern rule has one target here");
    if (!mk->recipe_seen)
        return fail(mk, "a pattern rule without a recipe");
    for (const mk_pattern_t *q = mk->patterns; q; q = q->next) {
        const mk_name_t *a = q->deps, *b = mk->deps;
        if (!work(mk, MK_WORK_NODE))
            return false;
        while (a && b && !strcmp(a->text, b->text)) {
            if (!work(mk, MK_WORK_NODE + strlen(a->text)))
                return false;
            a = a->next, b = b->next;
        }
        if (!a && !b && !strcmp(q->target, mk->targets->text))
            return fail(mk, "line %u has a rule for the same pattern", q->line);
    }
    mk_pattern_t *p = keep(mk, sizeof(*p));
    if (!p)
        return false;
    *p = (mk_pattern_t){.target = mk->targets->text, .deps = mk->deps, .recipe = mk->recipe,
                        .line = mk->rule_line};
    if (mk->patterns_last)
        mk->patterns_last->next = p;
    else
        mk->patterns = p;
    mk->patterns_last = p;
    return true;
}

static bool record_target(mk_t *mk, const char *name) {
    mk_file_t *f = mk_file(mk, name);
    if (!f)
        return false;
    if (mk->recipe_seen && f->has_recipe)
        return fail(mk, "%.40s has a recipe already, at line %u", f->name, f->line);
    mk_dep_t *deps = NULL, **end = &deps, *last = NULL;
    for (const mk_name_t *d = mk->deps; d; d = d->next) {
        mk_dep_t **at = end;
        if (!add_dep(mk, &end, d->text))
            return false;
        last = *at;
        last->file->mentioned = true;
    }
    if (mk->recipe_seen || !f->deps) {          // the recipe's own rule comes first: $< is its first
        *end = f->deps;
        f->deps = deps;
        if (!f->deps_last)
            f->deps_last = last;
    } else if (deps) {
        f->deps_last->next = deps;
        f->deps_last = last;
    }
    if (mk->recipe_seen) {
        f->recipe = mk->recipe;
        f->has_recipe = true;
    }
    if (mk->recipe_seen || !f->target) {
        f->line = mk->rule_line;
        f->from = mk->from;
    }
    f->target = f->mentioned = true;
    if (!mk->first)
        mk->first = f;
    return true;
}

// The rule that has been read, into files and patterns.
static bool record(mk_t *mk) {
    if (!mk->rule || !mk->targets)              // (a rule has a target: read_rule())
        return true;
    mk->rule = false;
    work_from_here(mk, MK_WORK_RULE);
    unsigned at = mk->line;
    mk->line = mk->rule_line;                   // what is wrong is the rule
    bool pattern = false, plain = false;
    for (const mk_name_t *t = mk->targets; t; t = t->next)
        *(strchr(t->text, '%') ? &pattern : &plain) = true;
    for (const mk_name_t *d = mk->deps; d && !pattern; d = d->next)
        if (strchr(d->text, '%'))
            return fail(mk, "%.40s: a %% without one in the target", d->text);
    if (pattern && plain)
        return fail(mk, "patterns and names in one rule");
    if (pattern) {
        if (!record_pattern(mk))
            return false;
    } else if (!strcmp(mk->targets->text, ".PHONY")) {
        if (mk->targets->next || mk->recipe_seen)
            return fail(mk, ".PHONY stands alone, without a recipe");
        for (const mk_name_t *d = mk->deps; d; d = d->next) {
            mk_file_t *f = mk_file(mk, d->text);
            if (!f || !work(mk, MK_WORK_NODE))
                return false;
            f->phony = f->target = f->mentioned = true;
        }
    } else {
        for (const mk_name_t *t = mk->targets; t; t = t->next) {
            if (t->text[0] == '.' && !strchr(t->text, '/'))
                return fail(mk, "%.40s: of the targets with a '.' first only .PHONY is known here", t->text);
            if (!record_target(mk, t->text))
                return false;
        }
    }
    if (!pattern) {                             // (a pattern keeps its names)
        names_done(mk, mk->targets);
        names_done(mk, mk->deps);
    }
    mk->targets = mk->deps = NULL;
    mk->line = at;
    return true;
}

// The end of `$(...)` or `${...}` at `p`, or `p` itself; NULL, and said, for one without an end.
static char *past_reference(mk_t *mk, char *p) {
    if (p[0] == '$' && (p[1] == '(' || p[1] == '{')) {
        char *e = strchr(p, p[1] == '(' ? ')' : '}');
        if (!e)
            fail(mk, "$%c without its %c", p[1], p[1] == '(' ? ')' : '}');
        return e;
    }
    return p[0] == '$' && p[1] ? p + 1 : p;
}

static bool directive(const char *word, size_t n) {
    static const char *const WORDS[] = {
        "include", "-include", "sinclude", "define", "endef", "undefine", "export", "unexport", "override",
        "private", "ifeq", "ifneq", "ifdef", "ifndef", "else", "endif", "vpath", "load", "-load",
    };
    for (unsigned i = 0; i < sizeof(WORDS) / sizeof(*WORDS); i++)
        if (strlen(WORDS[i]) == n && !memcmp(WORDS[i], word, n))
            return true;
    return false;
}

static bool read_rule(mk_t *mk, char *line, char *colon) {
    if (colon[1] == ':')
        return fail(mk, ":: rules aren't known here");
    if (colon > line && colon[-1] == '&')
        return fail(mk, "&: rules aren't known here");
    *colon = '\0';
    for (char *p = colon + 1; *p; p++) {
        if (!(p = past_reference(mk, p)))
            return false;
        if (*p == '=')
            return fail(mk, "a variable for one target isn't known here");
        if (*p == ';')
            return fail(mk, "a recipe starts on a line of its own, after a tab");
        if (*p == '|')
            return fail(mk, "files after a | aren't known here");
        if (*p == ':')
            return fail(mk, "a rule with two : isn't known here");
    }
    mk->recipe = mk->recipe_last = NULL;
    mk->recipe_seen = false;
    mk->rule_line = mk->line;
    char *s = expanded(mk, line, strlen(line));
    if (!s || !names(mk, s, &mk->targets))
        return false;
    if (!mk->targets)
        return fail(mk, "no target before the :");
    s = expanded(mk, colon + 1, strlen(colon + 1));
    if (!s || !names(mk, s, &mk->deps))
        return false;
    mk->rule = true;
    return true;
}

// What to do about a line only half a file has.
static const char *cut_short(const mk_t *mk) {
    return mk->from ? " (if cc was stopped while it wrote this file, remove it)" : "";
}

static bool read_include(mk_t *mk, char *text) {
    char *s = expanded(mk, text, strlen(text));
    mk_name_t *list;
    if (!s || !names(mk, s, &list))
        return false;
    for (const mk_name_t *w = list; w; w = w->next) {
        if (strchr(w->text, '%'))
            return fail(mk, "%.40s: a %% in a file's name", w->text);
        mk_file_t *f = mk_file(mk, w->text);
        if (!f || !work(mk, MK_WORK_NODE))
            return false;
        f->mentioned = true;                    // there or not
    }
    if (!list)
        return true;
    if (mk->included_last)
        mk->included_last->next = list;
    else
        mk->included = list;
    mk->wanted = list;
    while (list->next)
        list = list->next;
    mk->included_last = list;
    return true;
}

// A line that isn't a recipe's, its continuations joined and its comment gone.
static bool read_statement(mk_t *mk, char *line) {
    while (blank(*line))
        line++;
    if (!*line)
        return true;
    if (!record(mk))
        return false;
    size_t word = strcspn(line, " \t(");
    if (word == 8 && !memcmp(line, "-include", 8) && !mk->from)
        return read_include(mk, line + word);
    if (directive(line, word))
        return fail(mk, "%.*s isn't known here", (int)word, line);
    for (char *p = line; *p; p++) {
        char *q = past_reference(mk, p);
        if (!q)
            return false;
        if (q != p) {
            p = q;
            continue;
        }
        if (*p == ':' && p[1] != '=') {
            const char *c = p + 1;
            while (*c == ':')
                c++;
            if (c > p + 1 && *c == '=')
                return fail(mk, "of the := kinds only := itself is known here");
            return read_rule(mk, line, p);
        }
        if (*p != '=' && *p != ':')
            continue;
        bool now = *p == ':';
        if (mk->from)
            return fail(mk, "an included file may have only rules without a recipe");
        if (!now && p > line && strchr("?+!", p[-1]))
            return fail(mk, "%c= isn't known here, only = and :=", p[-1]);
        char *value = p + (now ? 2 : 1), *end = p;
        while (blank(*value))
            value++;
        while (end > line && blank(end[-1]))
            end--;
        return assign(mk, line, (size_t)(end - line), value, now, false);
    }
    return fail(mk, "neither a rule (no :) nor a variable (no =)%s", cut_short(mk));
}

static bool read_recipe(mk_t *mk, const char *text) {
    mk->recipe_seen = true;
    mk_line_t *l = keep(mk, sizeof(*l));
    if (!l || !(l->text = keep_text(mk, text, strlen(text))))
        return false;
    l->line = mk->line;
    if (mk->recipe_last)
        mk->recipe_last->next = l;
    else
        mk->recipe = l;
    mk->recipe_last = l;
    return true;
}

// Does the line that ends at `end` go on in the next? An odd number of `\` before its end.
static unsigned slashes(const char *start, const char *end) {
    unsigned n = 0;
    while (end > start && end[-1] == '\\')
        end--, n++;
    return n;
}

const char *mk_wants(const mk_t *mk) {
    return mk->wanted && !mk->from ? mk->wanted->text : NULL;
}

const char *mk_from(const mk_t *mk) {
    return mk->from;
}

const mk_name_t *mk_included(const mk_t *mk) {
    return mk->included;
}

bool mk_include(mk_t *mk, char *text, size_t len) {
    if (!text) {
        mk->wanted = mk->wanted->next;
        return true;
    }
    mk->from = mk->wanted->text;
    mk->outer.in = mk->in;
    mk->outer.stop = mk->stop;
    mk->outer.next_line = mk->next_line;
    return mk_text(mk, text, len);
}

// The end of the text: false after an error, *done if it was the Makefile's.
static bool text_ends(mk_t *mk, bool *done) {
    if (!record(mk))
        return false;
    *done = !mk->from;
    mk->line = 0;
    if (mk->from) {
        mk->in = mk->outer.in;
        mk->stop = mk->outer.stop;
        mk->next_line = mk->outer.next_line;
        mk->from = NULL;
        mk->wanted = mk->wanted->next;
    }
    return true;
}

bool mk_text(mk_t *mk, char *text, size_t len) {
    mk->line = mk->next_line = 1;
    mk->in = text;
    mk->stop = text + len;
    return len <= MK_TEXT_MAX || fail(mk, "over %u KB", MK_TEXT_MAX / 1024);
}

// One logical line, moved together at `to`, which never passes what is still to be read.
static bool read_line(mk_t *mk) {
    char *in = mk->in, *const stop = mk->stop;
    unsigned next = mk->next_line;
    mk->line = next;
    char *line = in, *to = in;
    bool recipe = *in == '\t', more = true;
    while (more) {
        char *nl = in < stop ? memchr(in, '\n', (size_t)(stop - in)) : NULL;
        char *end = nl ? nl : stop;
        next++;
        char *cut = end > in && end[-1] == '\r' ? end - 1 : end;
        for (const char *p = in; p < cut; p++)
            if (((unsigned char)*p < 0x20 && *p != '\t') || *p == 0x7f)
                return fail(mk, "a control character in the line");
        unsigned n = slashes(in, cut);
        more = n % 2 && nl && nl + 1 < stop;
        if (n % 2 && !more)
            return fail(mk, "a \\ at the end, and no line after it%s", cut_short(mk));
        if (n && !more && !recipe)
            return fail(mk, "two \\ at a line's end aren't known here");
        if (!recipe && more && n > 1)
            return fail(mk, "two \\ at a line's end aren't known here");
        size_t w = (size_t)(cut - in) - (more ? 1 : 0);
        memmove(to, in, w);
        to += w;
        in = nl ? nl + 1 : stop;
        if (!more)
            break;
        if (recipe) {                       // left for the shell's rules (mk_shell_line())
            *to++ = '\\';
            *to++ = '\n';
            if (in < stop && *in == '\t')
                in++;
        } else {                            // it and the blanks around it are one space
            while (to > line && blank(to[-1]))
                to--;
            *to++ = ' ';
            while (in < stop && blank(*in))
                in++;
        }
    }
    // `to` is before `in`, or at the text's end, where the caller has a byte more.
    *to = '\0';
    mk->in = in;
    mk->next_line = next;
    mk->work += (unsigned)(to - line);
    if (recipe && mk->rule) {
        if (mk->from)
            return fail(mk, "an included file may have only rules without a recipe");
        return read_recipe(mk, line + 1);
    }
    char *hash = strchr(line, '#');
    if (hash && hash > line && hash[-1] == '\\')
        return fail(mk, "\\# isn't known here");
    if (hash)
        *hash = '\0';
    if (recipe && line[strspn(line, " \t")])
        return fail(mk, "a recipe's line (it starts with a tab) without a rule before it");
    return read_statement(mk, line);
}

bool mk_read(mk_t *mk, bool *done) {
    *done = false;
    unsigned from = mk->work;
    for (int i = 0; i < READ_LINES && mk->work - from < MK_WORK_STEP; i++) {
        if (mk->in == mk->stop)
            return text_ends(mk, done);
        if (!read_line(mk))
            return false;
        if (mk_wants(mk))
            break;
    }
    return true;
}

// --- the shell's line ----------------------------------------------------------------------------

const char *mk_shell_line(char *text) {
    char *to = text, quote = 0;
    bool start = true;                          // at a word's start
    bool first = true;                          // in the first word
    for (char *p = text; *p; p++) {
        if (*p == '\\' && p[1] == '\n') {
            if (quote == '\'')
                return "a line that goes on inside '...'";
            p++;
            continue;
        }
        char c = *p;
        if (quote && c == '\t')
            return "a tab inside quotes";
        if (quote == '\'') {
            if (c == '\'')
                quote = 0;
        } else if (quote == '"') {
            if ((c == '$' && p[1] != '?') || c == '`')
                return "$ (but $?) and ` in \"...\" mean nothing to SOS's shell; use '...'";
            if (c == '"')
                quote = 0;
            if (c == '\\' && (p[1] == '"' || p[1] == '\\' || (p[1] == '$' && p[2] == '?')))
                *to++ = *p++;
        } else {
            const bool two = (c == '&' || c == '|') && p[1] == c;   // && and ||
            if (start && !strncmp(p, "2>&1", 4)) {      // its & is none of its own
                memmove(to, p, 3);
                to += 3;
                p += 3;
                c = '1';
            }
            if (c == '&' && !two)
                return "& isn't for a recipe: its lines run one after another";
            if (c == '<')
                return "< isn't in SOS's shell";
            if (strchr("$`()", c) && !(c == '$' && p[1] == '?'))
                return "$ (but $?), ` and ( ) aren't in SOS's shell";
            if (c == '[')
                return "[ isn't a pattern in SOS's shell, only * and ? are";
            if (start && c == '#') {                    // a comment: the shell cuts it off
                if (strstr(p, "\\\n"))                 // /bin/sh runs the next line
                    return "a comment doesn't go on in the next line: take the \\ at its end away";
                break;
            }
            if (start && c == '~')
                return "a ~ at a word's start isn't taken in a rule: quote it";
            if (first && !start && c == '=')
                return "NAME=value before a command isn't in SOS's shell";
            if (c == ' ' || c == '\t') {
                first = first && start;
                start = true;
            } else {
                start = two || c == ';' || c == '|' || c == '>';
                first = two || c == ';' || c == '|' || (first && c != '>');
            }
            if (two)
                *to++ = *p++;
            if (c == '\'' || c == '"')
                quote = c;
            if (c == '\\') {
                if (!p[1])
                    return "a \\ at the end";
                if (p[1] == '\t')
                    return "a tab after a \\";
                *to++ = *p++;
            }
        }
        *to++ = *p == '\t' ? ' ' : *p;
    }
    *to = '\0';
    return quote ? "unmatched quote" : NULL;
}
