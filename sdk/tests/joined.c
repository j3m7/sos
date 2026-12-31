// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// joined: conditions kept in a variable and tested later, on paths that set it anew and paths that don't. The compiler
// joins the last comparison with the branch that tests the variable, which is right only when no other path comes to that
// branch. tests/flags.sh compiles this as one file and as two (PART=1, PART=2), where it can't see through the calls.
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

struct want { unsigned in_section; const char *name; const void *rule; long long size; };
int note(struct want *w);                               // 0
int same(const char *a, const char *b);                 // 0: the same
int rejects(const void *rule, const char *value);       // 0: the rule takes the value
int keep(struct want *w, const char *line);             // 100
int replace(struct want *w);                            // 200

#if PART != 2
int found(struct want *w, const char *name, const char *value, const char *line) {
    bool matched = false;
    note(w);
    if (w->in_section && same(w->name, name) == 0)
        matched = true;
    if (matched && w->rule != NULL)
        matched = (rejects(w->rule, value) == 0);
    if (!matched)
        return keep(w, line);
    return replace(w);
}

int by_load(struct want *w, const char *name, const char *line) {       // the comparison is of what is in memory
    int matched = same(w->name, name) == 0;
    if (matched && w->rule)
        matched = w->in_section != 3;
    if (matched)
        return replace(w);
    return keep(w, line);
}

int by_size(struct want *w, const char *name, const char *line) {       // of 64 bits, less than
    int matched = same(w->name, name) == 0;
    if (w->in_section)
        matched = w->size < 0x100000001LL;
    return matched ? replace(w) : keep(w, line);
}

int by_turns(struct want *w, const char *name, const char *line) {      // in a loop, and either way round
    int matched = 0, turns = 0;
    do {
        if (turns != 1)
            matched = same(w->name, name) != 0;
        if (matched || w->in_section > 5)
            turns += keep(w, line);
        else
            turns += replace(w);
        w->in_section++;
    } while (matched && turns < 300);
    return turns;
}

int by_cases(struct want *w, const char *name, const char *line) {      // set in some cases only
    bool matched = w->rule != NULL;
    switch (w->in_section) {
    case 0: matched = same(w->name, name) == 0; break;
    case 1: matched = rejects(w->rule, name) != 0; break;
    case 2: note(w); break;
    case 3: matched = !matched; break;
    }
    if (matched)
        return replace(w);
    return keep(w, line);
}

int main(void) {
    static const char *const names[] = { "url", "bare" };
    for (unsigned section = 0; section < 5; section++)
        for (int rule = 0; rule < 2; rule++)
            for (int name = 0; name < 2; name++) {
                struct want w = { section, "url", rule ? names : NULL, 0x100000000LL + section };
                printf("%u %d %d: %d", section, rule, name, found(&w, names[name], "x", "a line"));
                printf(" %d", by_load(&w, names[name], "a line"));
                printf(" %d", by_size(&w, names[name], "a line"));
                printf(" %d", by_cases(&w, names[name], "a line"));
                printf(" %d\n", by_turns(&w, names[name], "a line"));
            }
    return 0;
}
#endif

#if PART != 1
#define APART __attribute__((noinline))
APART int note(struct want *w) { (void)w; return 0; }
APART int same(const char *a, const char *b) {
    while (*a && *a == *b)
        a++, b++;
    return *a - *b;
}
APART int rejects(const void *rule, const char *value) { (void)rule; (void)value; return 1; }
APART int keep(struct want *w, const char *line) { (void)w; (void)line; return 100; }
APART int replace(struct want *w) { (void)w; return 200; }
#endif
