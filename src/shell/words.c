// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The shell's tokenizer: a typed line into words, in place (see words.h and
// docs/design/shell-quoting.md §2).

#include "shell/words.h"

#include <stddef.h>
#include <string.h>

// Does c end a word outside quotes: a space or an operator?
static bool word_break(char c) {
    return c == ' ' || c == '|' || c == '>';
}

// Does the word at p start with the home (WORD_HOME): a bare ~ that is the whole word, or that a
// bare / follows? As in POSIX sh, a quote or a backslash right after it makes it an ordinary ~.
static bool home_start(const char *p) {
    return p[0] == '~' && (p[1] == '/' || !p[1] || word_break(p[1]));
}

// Inside "...", is the backslash at p an escape: the next byte " or \ ?
static bool dq_escape(const char *p) {
    return p[0] == '\\' && (p[1] == '"' || p[1] == '\\');
}

// The operator at `in` (|, > or >>) is word i: note it, and return the bytes it takes.
static size_t take_operator(const char *in, words_t *w, int i) {
    w->kind[i] = in[0] == '|' ? WORD_PIPE : in[1] == '>' ? WORD_APPEND : WORD_REDIRECT;
    w->v[i] = NULL;
    return w->kind[i] == WORD_APPEND ? 2 : 1;
}

const char *words_unsupported(const char *line) {
    char quote = '\0';
    bool in_word = false, digits = false;   // digits: the word so far is a bare number
    for (const char *p = line; *p; p++) {
        char c = *p;
        if (quote) {
            if (c == quote)
                quote = '\0';
            else if (quote == '"' && dq_escape(p))
                p++;
            continue;
        }
        switch (c) {
        case ';':
            return "; isn't supported: one command a line, or quote it if it's text";
        case '<':
            return "< isn't supported: 'cat <file> | ...' instead, or quote it if it's text";
        case '&':
            if (p[1] == '&')
                return "&& isn't supported: one command a line, or quote it if it's text";
            if (in_word || p[1] || (p > line && p[-1] != ' '))
                return "& works only at the end of a line, after a space; quote it if it's text";
            break;
        case '|':
            if (p[1] == '|')
                return "|| isn't supported: one command a line, or quote it if it's text";
            in_word = false;
            break;
        case '>':
            if (in_word && digits)
                return "a number before > isn't supported (2>, 2>&1); quote it if it's text";
            if (p[1] == '&')
                return ">& isn't supported; quote it if it's text";
            in_word = false;
            break;
        case ' ':
            in_word = false;
            break;
        default:
            digits = c >= '0' && c <= '9' && (digits || !in_word);
            in_word = true;
            if (c == '\'' || c == '"')
                quote = c;
            else if (c == '\\' && p[1])
                p++;
        }
    }
    return NULL;
}

const char *words_split(char *line, words_t *w) {
    const char *no = words_unsupported(line);
    return no ? no : words_split_any(line, w);
}

const char *words_split_any(char *line, words_t *w) {
    w->v = w->own_v;
    w->kind = w->own_kind;
    w->cap = SHELL_WORDS_MAX;
    w->n = 0;
    w->v[0] = NULL;
    const char *in = line;      // reads ahead of `out`, which writes the de-quoted words
    char *out = line;
    for (;;) {
        while (*in == ' ')
            in++;
        if (!*in)
            break;
        if (w->n == SHELL_WORDS_MAX)
            return "too many words";
        int i = w->n++;
        if (*in == '|' || *in == '>') {
            in += take_operator(in, w, i);
            continue;
        }
        w->kind[i] = WORD_PLAIN | (home_start(in) ? WORD_HOME : 0);
        w->v[i] = out;
        // One word: up to an unquoted space, operator or the end.
        while (*in && !word_break(*in)) {
            char c = *in++;
            if (c == '\\') {
                if (!*in)
                    return "line ends in \\";
                if (*in == '*' || *in == '?')
                    w->kind[i] |= WORD_GLOB_QUOTED;
                *out++ = *in++;
            } else if (c == '\'') {
                while (*in && *in != '\'') {
                    if (*in == '*' || *in == '?')
                        w->kind[i] |= WORD_GLOB_QUOTED;
                    *out++ = *in++;
                }
                if (!*in)
                    return "unmatched quote";
                in++;
            } else if (c == '"') {
                while (*in && *in != '"') {
                    if (dq_escape(in))
                        in++;
                    else if (*in == '*' || *in == '?')
                        w->kind[i] |= WORD_GLOB_QUOTED;
                    *out++ = *in++;
                }
                if (!*in)
                    return "unmatched quote";
                in++;
            } else {
                if (c == '*' || c == '?')
                    w->kind[i] |= WORD_GLOB;
                *out++ = c;
            }
        }
        // Its terminator goes at `out`, which never passes `in`. When nothing has been removed
        // from the line yet they are equal, and the byte there (a space or an operator: "a|b")
        // hasn't been dealt with: take it first.
        if (out == in && *in == ' ') {
            in++;
        } else if (out == in && *in) {
            if (w->n == SHELL_WORDS_MAX)
                return "too many words";
            in += take_operator(in, w, w->n++);
        }
        *out++ = '\0';
    }
    w->v[w->n] = NULL;
    return NULL;
}

bool words_unsplit(char *line, size_t size, size_t *len, const char *word, unsigned char kind) {
    size_t n = *len;
    const bool bare = (kind & WORD_GLOB) && !(kind & WORD_GLOB_QUOTED);     // its wildcards were
    const bool tilde = word[0] == '~' && (!word[1] || word[1] == '/');
    const bool home = tilde && (kind & WORD_HOME);
    const char *rest = word + (home ? word[1] ? 2 : 1 : 0);     // its ~ or ~/ was bare, and stays so
    const bool quote = !*word || strpbrk(rest, " '\"\\|>&;<\t") || (!bare && strpbrk(rest, "*?")) ||
                       (tilde && !home);
    // The most it takes: a space, two quotes, the NUL, three bytes more for each ', and two for each
    // wildcard that stays outside the quotes.
    size_t need = strlen(word) + (n > 0) + (quote ? 2 : 0) + 1;
    for (const char *c = rest; *c; c++)
        need += *c == '\'' ? 3 : quote && bare && (*c == '*' || *c == '?') ? 2 : 0;
    if (n >= size || need > size - n)
        return false;
    if (n)
        line[n++] = ' ';
    while (word < rest)
        line[n++] = *word++;
    bool open = quote && !*word;            // in '...' now: an empty word is '' alone
    if (open)
        line[n++] = '\'';
    for (; *word; word++) {
        const bool out = !quote || (bare && (*word == '*' || *word == '?'));
        if (open == out) {
            line[n++] = '\'';
            open = !out;
        }
        if (*word == '\'') {                // ' -> '\''
            memcpy(line + n, "'\\''", 4);
            n += 4;
        } else {
            line[n++] = *word;
        }
    }
    if (open)
        line[n++] = '\'';
    line[n] = '\0';
    *len = n;
    return true;
}

char *words_join(int argc, char **argv) {
    if (argc < 2)
        return NULL;
    char *out = argv[1] + strlen(argv[1]);
    for (int i = 2; i < argc; i++) {
        size_t len = strlen(argv[i]);
        *out++ = ' ';
        memmove(out, argv[i], len);     // left, or not at all: argv[i] lies after `out`
        out += len;
    }
    *out = '\0';
    return *argv[1] ? argv[1] : NULL;
}

void words_at(const char *line, size_t len, char *text, word_at_t *at) {
    unsigned char before = WORD_AFTER_NOTHING;  // the last token before the word
    bool in_word = false;
    char quote = '\0';
    size_t n = 0;
    at->start = len;
    at->escape = false;
    at->home = false;
    for (size_t i = 0; i < len; i++) {
        char c = line[i];
        if (at->escape) {
            text[n++] = c;
            at->escape = false;
        } else if (quote == '\'') {
            if (c == '\'')
                quote = '\0';
            else
                text[n++] = c;
        } else if (quote == '"') {
            if (c == '"')
                quote = '\0';
            else if (i + 1 < len && dq_escape(line + i))
                text[n++] = line[++i];
            else
                text[n++] = c;      // a backslash at the cursor too: literal for now
        } else if (word_break(c)) {
            if (in_word)
                before = WORD_AFTER_WORD;
            if (c != ' ')
                before = c == '|' ? WORD_AFTER_PIPE : WORD_AFTER_REDIRECT;
            in_word = false;
        } else {
            if (!in_word) {
                in_word = true;
                at->start = i;
                at->home = c == '~' && (i + 1 == len || line[i + 1] == '/');
                n = 0;
            }
            if (c == '\\')
                at->escape = true;
            else if (c == '\'' || c == '"')
                quote = c;
            else
                text[n++] = c;
        }
    }
    if (!in_word) {
        at->start = len;
        at->home = false;
        n = 0;
    }
    text[n] = '\0';
    at->len = n;
    at->quote = quote;
    at->after = before;
}
