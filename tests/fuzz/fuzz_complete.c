// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/shell/complete.c: what Tab offers for a line, over names from a card or a network that may hold
// anything. Input, as text: a digit (bit 0: root's words are offered; bit 1: the lister stops early;
// bit 2: the shell has no home), the line up to the cursor, then the names, one a line: each is a
// directory's entry ("x/": a directory), a value ("key del") and a script. The same names are in every
// directory.
//
// Checked, against the rules of complete.h written again here:
//   - every match starts with what is typed, can be shown as it is, and is one of the names or a word
//     of the tables, never a hidden one or one that needs rights the shell lacks;
//   - after `cat` and `cd`, each name that fits is offered once, a directory as one;
//   - what is typed with a match behind it, spelt as at->quote and at->escape say, is that name again
//     when the line is split;
//   - an answer to a question likewise.

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "shell/byname.h"
#include "shell/complete.h"
#include "shell/shell.h"
#include "shell/termtext.h"
#include "shell/words.h"

#include "fuzz.h"

#define MUST(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)

// --- the tables ----------------------------------------------------------------------------------

static char **names;
static size_t nnames;
static bool stops_early;
static bool homeless;

static void list_values(shell_t *sh, shell_value_fn fn, void *arg) {
    MUST(!sh);
    for (size_t i = 0; i < nnames; i++)
        fn(names[i], i % 2 ? "a \x1b[2Jnote" : NULL, arg);
}
static const shell_values_t values = SHELL_VALUES_INIT(list_values);

static const shell_word_t del_words[] = {{"del", SHELL_VALUES_OF(values), 0}, {0}};
static const shell_word_t log_words[] = {
    {"level", (const shell_word_t[]){{"err", NULL, 0}, {"warning", NULL, 0}, {0}}, 0},
    {"erase", NULL, SHELL_ROOT}, {"secret", NULL, SHELL_HIDDEN}, {"https://", NULL, SHELL_NOSPACE}, {0}};
static const shell_word_t lua_words[] = {{"-b", NULL, SHELL_PATH}, {"ps", NULL, 0}, {0}};
static const shell_cmd_t commands[] = {
    {"cat", NULL, NULL, NULL, SHELL_PATH}, {"cd", NULL, NULL, NULL, SHELL_PATH | SHELL_DIR},
    {"key", NULL, NULL, del_words, 0}, {"log", NULL, NULL, log_words, 0},
    {"lua", NULL, NULL, lua_words, SHELL_PATH}, {"setup", NULL, NULL, NULL, SHELL_CONSOLE},
    {"hidden", NULL, NULL, NULL, SHELL_HIDDEN | SHELL_PATH}, {"sudo", NULL, NULL, NULL, SHELL_PREFIX},
    {"time", NULL, NULL, NULL, SHELL_PREFIX}, {0}};
static const shell_cmd_t *const tables[] = {commands, NULL};
const shell_cmd_t pipe_stage_table[] = {
    {"grep", NULL, NULL, NULL, 0}, {"tee", NULL, NULL, NULL, SHELL_PATH}, {0}};

// Is `word` in the tables, and offered to a shell with these rights?
static bool table_word(const shell_word_t *w, const char *word, unsigned granted) {
    for (; w && w->name; w++)
        if ((!strcmp(w->name, word) && !(w->flags & SHELL_HIDDEN) &&
             !(w->flags & (SHELL_ROOT | SHELL_CONSOLE) & ~granted)) ||
            (w->words && w->words->name && table_word(w->words, word, granted)))
            return true;
    return false;
}

static bool command_word(const char *word, unsigned granted) {
    for (const shell_cmd_t *c = pipe_stage_table; c->name; c++)
        if (!strcmp(c->name, word))
            return true;
    for (const shell_cmd_t *c = commands; c->name; c++)
        if ((!strcmp(c->name, word) && !(c->flags & SHELL_HIDDEN) &&
             !(c->flags & (SHELL_ROOT | SHELL_CONSOLE) & ~granted)) ||
            (strcmp(c->name, "key") && table_word(c->words, word, granted)))
            return true;
    return !strcmp(word, "del");
}

// --- the names -----------------------------------------------------------------------------------

static bool is_dir_name(const char *name) {
    size_t n = strlen(name);
    return n > 1 && name[n - 1] == '/';
}

// The name without the '/' that marks a directory, exactly as long as it is.
static char *bare(const char *name) {
    return strndup(name, strlen(name) - is_dir_name(name));
}

static complete_dir_t list_dir(shell_t *sh, const char *dir, complete_entry_fn fn, void *arg) {
    MUST(!sh && strlen(dir) <= SHELL_LINE_MAX);
    for (size_t i = 0; i < nnames; i++) {
        char *name = bare(names[i]);
        fn(name, is_dir_name(names[i]), arg);
        free(name);
    }
    return stops_early ? COMPLETE_DIR_PART : COMPLETE_DIR_ALL;
}

static size_t list_apps(shell_t *sh, const char *prefix, size_t limit, byname_name_fn fn, void *arg, bool *more) {
    MUST(!sh);
    size_t n = 0;
    for (size_t i = 0; i < nnames && n < limit; i++)
        if (strlen(names[i]) <= BYNAME_NAME_MAX && !strncmp(names[i], prefix, strlen(prefix))) {
            fn(names[i], i % 2 ? BYNAME_LUA : BYNAME_SH, arg);
            n++;
        }
    *more = n == limit;
    return n;
}

// The names as they came, a line each: also the file of the program `app`, for Tab (shell/tabfile.h).
static const char *app_file;

static bool app(shell_t *sh, const char *word, bool root, shell_tab_fn use, void *arg) {
    MUST(!sh);
    if (!strcmp(word, "app"))
        use(app_file, strlen(app_file), root ? 0 : 1000, arg);
    else if (!strcmp(word, "/home/a/app"))
        use(NULL, 0, 1000, arg);
    else
        return false;
    return true;
}

// Can `word` come from the app's file: a word of it, or a name with its ending taken off?
static bool from_app(const char *word) {
    if (strstr(app_file, word))
        return true;
    for (size_t i = 0; i < nnames; i++)
        if (!strncmp(names[i], word, strlen(word)))
            return true;
    return false;
}

static bool home(shell_t *sh, char *out, size_t cap) {
    MUST(!sh);
    if (homeless || cap < sizeof("/home/a"))
        return false;
    strcpy(out, "/home/a");
    return true;
}

// Can `s` be shown as it is (complete.h)? `spaces`: single ones inside it are fine.
static bool shows(const char *s, bool spaces) {
    if (!*s || *s == ' ' || s[strlen(s) - 1] == ' ' || strstr(s, "  ") || (!spaces && strchr(s, ' ')))
        return false;
    while (*s) {
        const unsigned char c = (unsigned char)*s;
        const int n = c < 0x80 ? 1 : c >= 0xc2 && c <= 0xdf ? 2 : c >= 0xe0 && c <= 0xef ? 3
                      : c >= 0xf0 && c <= 0xf4 ? 4 : 0;
        if (!n)
            return false;
        uint32_t cp = n == 1 ? c : c & (0x7fu >> n);
        for (int i = 1; i < n; i++) {
            if (((unsigned char)s[i] & 0xc0) != 0x80)
                return false;
            cp = cp << 6 | ((unsigned char)s[i] & 0x3f);
        }
        static const uint32_t least[] = {0, 0, 0x80, 0x800, 0x10000};
        if (cp < 0x20 || (cp >= 0x7f && cp < 0xa0) || cp < least[n] || cp > 0x10ffff ||
            (cp >= 0xd800 && cp < 0xe000) || (cp >= 0xa0 && termtext_hidden(cp)))
            return false;
        static const uint32_t blanks[] = {0xa0, 0x1680, 0x202f, 0x205f, 0x3000};
        for (size_t i = 0; i < sizeof(blanks) / sizeof(blanks[0]); i++)
            if (cp == blanks[i])
                return false;
        if (cp >= 0x2000 && cp <= 0x200a)
            return false;
        s += n;
    }
    return true;
}

// --- the matches ---------------------------------------------------------------------------------

typedef struct {
    char *word;
    char end;
} match_t;

typedef struct {
    match_t *v;
    size_t n;
} matches_t;

static void take(const char *word, char end, const char *note, void *arg) {
    matches_t *m = arg;
    (void)note;
    m->v = realloc(m->v, (m->n + 1) * sizeof(*m->v));
    m->v[m->n++] = (match_t){strdup(word), end};
}

static void drop(matches_t *m) {
    for (size_t i = 0; i < m->n; i++)
        free(m->v[i].word);
    free(m->v);
}

static size_t times(const matches_t *m, const char *word, char end) {
    size_t n = 0;
    for (size_t i = 0; i < m->n; i++)
        n += m->v[i].end == end && !strcmp(m->v[i].word, word);
    return n;
}

static bool is_name(const char *word) {
    for (size_t i = 0; i < nnames; i++) {
        const size_t n = strlen(names[i]) - is_dir_name(names[i]);
        if ((strlen(word) == n && !strncmp(word, names[i], n)) || !strcmp(word, names[i]))
            return true;
    }
    return false;
}

// The line with the rest of `word` behind it is the same line with that word whole.
static void check_spelt(const char *line, size_t len, const complete_at_t *at, const char *word) {
    const char *rest = word + at->typed;
    char *whole = malloc(len + 4 * strlen(rest) + 3), *p = whole;    // (at most three bytes before each)
    memcpy(p, line, len);
    p += len;
    size_t slashes = 0;                     // a last lone one inside "..." is itself until a \ or " follows
    while (slashes < len - at->start && line[len - slashes - 1] == '\\')
        slashes++;
    if (at->quote == '"' && slashes % 2)
        *p++ = '\\';
    for (const char *s = rest; *s; s++) {
        if (at->quote == '\'' && *s == '\'') {
            memcpy(p, "'\\'", 3);
            p += 3;
        } else if (at->quote == '"' && *s == '?' && p > whole && p[-1] == '$') {
            memcpy(p, "\"\"", 2);           // kept apart from its $: together they are the last status
            p += 2;
        } else if (at->quote == '"' ? *s == '"' || *s == '\\' : !at->quote && !(at->escape && s == rest)) {
            *p++ = '\\';
        }
        *p++ = *s;
    }
    if (at->quote)
        *p++ = at->quote;
    *p = '\0';
    if (at->escape && !*rest) {             // nothing left for the backslash
        free(whole);
        return;
    }
    // The part the cursor is in, which is all from the last operator on.
    size_t from = 0, end, next;
    while (words_part(whole, from, &end, &next) != WORDS_LAST)
        from = next;
    MUST(at->start >= from);
    words_t w;
    const char *why = words_split(whole + from, &w);
    if (why) {                              // what was typed can't run, whatever follows
        MUST(!strcmp(why, "too many words") || why == words_unsupported(whole + from));
    } else {
        const char *last = w.n ? w.v[w.n - 1] : NULL;
        const size_t n = strlen(word);
        MUST(last && strlen(last) >= n && !strcmp(last + strlen(last) - n, word));
        MUST(strlen(last) == n || last[strlen(last) - n - 1] == '/');
    }
    free(whole);
}

// Is the word at `start` one of `sudo <line>`, whose words root's may be?
static bool after_sudo(const char *line, size_t start) {
    char *before = strndup(line, start);
    size_t from = 0, end, next;
    while (words_part(before, from, &end, &next) != WORDS_LAST)
        from = next;
    words_t w;
    const bool sudo = !words_split(before + from, &w) && w.n && w.v[0] && !strcmp(w.v[0], "sudo");
    free(before);
    return sudo;
}

static void check_line(const char *line, size_t len, unsigned granted) {
    const complete_src_t src = {tables, granted, list_dir, NULL, list_apps, app, home};
    complete_at_t at;
    matches_t m = {0};
    bool partial;
    const size_t n = complete_words(&src, line, len, &at, take, &m, &partial);
    MUST(n == m.n && at.start <= len && at.typed <= len - at.start);
    MUST(at.quote == '\0' || at.quote == '\'' || at.quote == '"');
    if (len > SHELL_LINE_MAX)
        MUST(!n);
    const unsigned rights = granted | (m.n && after_sudo(line, at.start) ? SHELL_ROOT : 0);
    for (size_t i = 0; i < m.n; i++) {
        const char *word = m.v[i].word;
        MUST(m.v[i].end == ' ' || m.v[i].end == '/' || m.v[i].end == '\0');
        MUST(shows(word, true) && strlen(word) <= SHELL_LINE_MAX && strlen(word) >= at.typed);
        MUST(is_name(word) || command_word(word, rights) || from_app(word) || (!strcmp(word, "~") && m.v[i].end == '/'));
        MUST(strcmp(word, "secret") || is_name(word) || from_app(word));
        if (i < 20 && strcmp(word, "~"))
            check_spelt(line, len, &at, word);
    }
    // One command and an unquoted start of a name: every name is there that should be.
    const bool cd = len >= 3 && !memcmp(line, "cd ", 3);
    const size_t skip = cd ? 3 : 4;
    if ((cd || (len >= 4 && !memcmp(line, "cat ", 4))) && len <= SHELL_LINE_MAX) {
        bool plain = true;
        for (size_t i = skip; i < len; i++)
            plain &= (line[i] >= 'a' && line[i] <= 'z') || line[i] == '/' || (line[i] & 0x80);
        for (size_t i = 0; i < nnames && plain; i++) {
            size_t typed = 0;
            while (typed < len - skip && line[len - typed - 1] != '/')
                typed++;
            char *name = bare(names[i]);
            const bool dir = is_dir_name(names[i]);
            size_t same = 0;
            for (size_t k = 0; k < nnames; k++)
                same += !strcmp(names[k], names[i]);
            const bool fits = !strncmp(name, line + len - typed, typed) && strlen(name) >= typed &&
                              shows(name, true) && strlen(name) <= SHELL_LINE_MAX && (dir || !cd);
            MUST(times(&m, name, dir ? '/' : ' ') == (fits ? same : 0));
            free(name);
        }
    }
    drop(&m);
}

// --- a question's answer -------------------------------------------------------------------------

static bool list_answers(shell_t *sh, shell_value_fn fn, void *arg) {
    list_values(sh, fn, arg);
    return stops_early;
}

static void check_answer(const char *line, size_t len, bool words, const char *chars) {
    matches_t m = {0};
    size_t start;
    bool partial;
    const size_t n = complete_answer(NULL, list_answers, line, len, words, chars, &start, take, &m, &partial);
    MUST(n == m.n && start <= len && (words || !start) && partial == stops_early);
    size_t want = 0;
    for (size_t i = 0; i < nnames; i++)
        want += strlen(names[i]) >= len - start && !memcmp(names[i], line + start, len - start) &&
                shows(names[i], !words) && strlen(names[i]) <= SHELL_LINE_MAX;
    MUST(n == want);
    for (size_t i = 0; i < m.n; i++)
        MUST(is_name(m.v[i].word) && m.v[i].end == (words && !chars ? ' ' : '\0'));
    drop(&m);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    const unsigned how = fuzz_byte(&data, &size) - (unsigned)'0';
    char *text = malloc(size + 1);
    memcpy(text, data, size);
    text[size] = '\0';
    stops_early = how & 2;
    homeless = how & 4;
    char *rest = text, *typed = strsep(&rest, "\n");
    nnames = 0;
    names = NULL;
    app_file = rest ? rest : "";
    char *listed = strdup(app_file);
    rest = listed;
    while (rest && nnames < 400) {
        const char *name = strsep(&rest, "\n");
        if (!*name || !strcmp(name, "/"))
            continue;
        names = realloc(names, (nnames + 1) * sizeof(*names));
        names[nnames++] = strdup(name);
    }
    const size_t len = strlen(typed);
    char *line = malloc(len ? len : 1);     // no NUL behind it: the line editor's text has none
    memcpy(line, typed, len);
    check_line(line, len, how & 1 ? SHELL_ROOT | SHELL_CONSOLE : 0);
    if (len <= SHELL_LINE_MAX) {
        check_answer(line, len, false, NULL);
        check_answer(line, len, true, NULL);
        check_answer(line, len, true, "abcdefghijklmnopqrstuvwxyz_");
    }
    for (size_t i = 0; i < nnames; i++)
        free(names[i]);
    free(names);
    free(listed);
    free(line);
    free(text);
    return 0;
}
