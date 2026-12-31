// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The shell's tokenizer: a typed line into words, in place (see words.h and
// docs/design/shell-quoting.md §2).

#include "shell/words.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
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

// Inside "...", is the backslash at p an escape: is a ", a \ or a $? behind it? Reads no more than `left` bytes
// from p on; SIZE_MAX for text that ends in a NUL.
static bool dq_escape_in(const char *p, size_t left) {
    return left > 1 && p[0] == '\\' &&
           (p[1] == '"' || p[1] == '\\' || (left > 2 && p[1] == '$' && p[2] == '?'));
}

static bool dq_escape(const char *p) {
    return dq_escape_in(p, SIZE_MAX);
}

// The bytes of the 2>, 2>> or 2>&1 at p, where a word would start; 0: none.
static size_t err_operator(const char *p) {
    if (p[0] != '2' || p[1] != '>')
        return 0;
    if (p[2] == '&')
        return p[3] == '1' && (!p[4] || word_break(p[4]) || p[4] == ';' || p[4] == '&') ? 4 : 0;
    return p[2] == '>' ? 3 : 2;
}

// The operator at `in` is word i: note it, and return the bytes it takes.
static size_t take_operator(const char *in, words_t *w, int i) {
    w->v[i] = NULL;
    const size_t err = err_operator(in);
    if (err) {
        w->kind[i] = err == 4 ? WORD_ERR_OUT : err == 3 ? WORD_ERR_APPEND : WORD_ERR;
        return err;
    }
    w->kind[i] = in[0] == '|' ? WORD_PIPE : in[1] == '>' ? WORD_APPEND : WORD_REDIRECT;
    return w->kind[i] == WORD_APPEND ? 2 : 1;
}

#define NUMBER_WHY "the only number that goes before > is 2 (2>, 2>>, 2>&1); quote it if it's text"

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
                return NUMBER_WHY;
            if (p[1] == '&')
                return ">& isn't supported; quote it if it's text";
            in_word = false;
            break;
        case ' ':
            in_word = false;
            break;
        default:
            if (!in_word && err_operator(p)) {
                p += err_operator(p) - 1;
                break;
            }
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

// One step over what starts at `*p`: an escaped byte or a quoted stretch, which hold no operators. 0 when it
// is neither, -1 for a quote that doesn't close (`*p` is then the line's end).
static int quoted(const char **p) {
    const char *q = *p;
    if (*q == '\\' && q[1]) {
        *p = q + 2;
        return 1;
    }
    if (*q != '\'' && *q != '"')
        return 0;
    const char quote = *q++;
    while (*q && *q != quote)
        q += quote == '"' && dq_escape(q) ? 2 : 1;
    *p = *q ? q + 1 : q;
    return *q ? 1 : -1;
}

words_op_t words_part(const char *line, size_t from, size_t *end, size_t *next) {
    const char *p = line + from;
    while (*p) {
        if (quoted(&p))
            continue;
        const bool two = p[0] == p[1] && (*p == '&' || *p == '|');
        if (two || *p == ';') {
            *end = (size_t)(p - line);
            *next = *end + (two ? 2 : 1);
            return *p == ';' ? WORDS_SEMI : *p == '&' ? WORDS_AND : WORDS_OR;
        }
        p++;
    }
    *end = *next = (size_t)(p - line);
    return WORDS_LAST;
}

void words_trim(char *line) {
    size_t n = strlen(line);
    while (n && line[n - 1] == ' ') {
        size_t slashes = 0;
        while (slashes + 1 < n && line[n - 2 - slashes] == '\\')
            slashes++;
        if (slashes % 2)
            break;
        line[--n] = '\0';
    }
}

size_t words_comment(const char *line) {
    const char *p = line;
    for (bool in_word = false; *p && (*p != '#' || in_word);) {
        if (quoted(&p)) {
            in_word = true;
        } else {
            in_word = !strchr(" ;|&>", *p);
            p++;
        }
    }
    return (size_t)(p - line);
}

// sh's own words where a command starts. A command of that name is none of ours.
static bool sh_word(const char *p) {
    static const char *const words[] = {"{", "}", "!", "[", "[[", "if", "then", "elif", "else", "fi", "for", "while",
                                        "until", "do", "done", "case", "esac", "select", "function", "test"};
    size_t n = 0;
    while (p[n] && !strchr(" ;|&><()", p[n]))
        n++;
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++)
        if (strlen(words[i]) == n && !strncmp(p, words[i], n))
            return true;
    return false;
}

bool words_many(const char *line) {
    size_t end, next;
    return words_part(line, 0, &end, &next) != WORDS_LAST && end < words_comment(line);
}

bool words_next_part(const char *line, size_t *at, char *part, size_t size) {
    const size_t all = strlen(line);
    if (*at >= all)
        return false;
    const size_t len = words_comment(line), from = *at + strspn(line + *at, " ");
    size_t end, next;
    words_part(line, *at, &end, &next);
    if (end > len)
        end = next = len;                   // the operator is in the comment
    snprintf(part, size, "%.*s", end > from ? (int)(end - from) : 0, line + from);
    words_trim(part);
    next += strspn(line + next, " ");
    *at = next >= len ? all : next;
    return true;
}

const char *words_list_check(const char *line) {
    enum { NOTHING, WORD, OPEN } last = NOTHING;    // of this part: OPEN after a | or a >
    bool later = false;                     // a part is before this one
    bool and_or = false;                    // an && or || is before this part, with no ; since
    bool digits = false, in_word = false;
    const char *p = line;
    for (;;) {
        const char c = *p;
        const bool two = c && c == p[1] && (c == '&' || c == '|');
        if (!c || c == ';' || two) {        // a part ends
            if (last == OPEN && (c || later))
                return "a | or > has nothing after it";
            if (last == NOTHING && (c || and_or))
                return c == ';' ? "; needs a command before it; quote it if it's text"
                                : "&& and || need a command on each side; quote them if they are text";
            if (!c)
                return NULL;
            and_or = two;
            later = true;
            last = NOTHING;
            in_word = false;
            p += two ? 2 : 1;
            continue;
        }
        if (c == ' ') {
            in_word = false;
            p++;
            continue;
        }
        if (c == '(' || c == ')')
            return "( and ) aren't supported; quote them if they are text";
        if (c == '<')
            return "< isn't supported: 'cat <file> | ...' instead, or quote it if it's text";
        if (c == '&') {
            if (in_word || p[1] || (p > line && p[-1] != ' '))
                return "& works only at the end of a line, after a space; quote it if it's text";
            if (last == OPEN)
                return "a | or > has nothing after it";
            if (last == NOTHING && later)
                return "& needs a command before it; quote it if it's text";
            return NULL;                    // `&` alone is said when it runs
        }
        if (c == '|' || c == '>') {
            if (c == '>' && in_word && digits)
                return NUMBER_WHY;
            if (c == '>' && p[1] == '&')
                return ">& isn't supported; quote it if it's text";
            if (c == '|' && last == NOTHING && later)
                return "| needs a command before it; quote it if it's text";
            last = OPEN;
            in_word = false;
            p += c == '>' && p[1] == '>' ? 2 : 1;
            continue;
        }
        const size_t err = in_word ? 0 : err_operator(p);
        if (err) {
            last = err == 4 ? WORD : OPEN;
            p += err;
            continue;
        }
        if (!in_word && last == NOTHING && sh_word(p))
            return "if, for, test, !, { and the like aren't supported: a line is commands only";
        digits = c >= '0' && c <= '9' && (digits || !in_word);
        in_word = true;
        last = WORD;
        if (c == '\\' && !p[1])
            return "line ends in \\";
        const int q = quoted(&p);
        if (q < 0)
            return "unmatched quote";
        if (!q)
            p++;
    }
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
        if (*in == '|' || *in == '>' || err_operator(in)) {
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

// The next $? from `c` on, before `end`, that is no text, or NULL. *quote: the quote open at `c` ('\0': none), kept
// for the next call.
static char *status_at(char *c, const char *end, char *quote) {
    for (; c < end && *c; c++) {
        if (*quote == '\'') {
            if (*c == '\'')
                *quote = '\0';
        } else if (*c == '\\' && c[1] && (!*quote || dq_escape(c))) {
            c++;
        } else if (*c == '$' && c[1] == '?') {
            return c;
        } else if (*c == '"') {
            *quote = *quote ? '\0' : '"';
        } else if (*c == '\'' && !*quote) {
            *quote = '\'';
        }
    }
    return NULL;
}

// Would the number for the $? at `c` of `line`, outside quotes, be read as the one before a >, or behind >&?
static bool part_of_operator(const char *line, const char *c) {
    if (c > line && c[-1] == '&')
        return true;
    while ((*c == '$' && c[1] == '?') || (*c >= '0' && *c <= '9'))
        c += *c == '$' ? 2 : 1;
    return *c == '>';
}

bool words_put_status(char *line, size_t len, size_t size, unsigned status) {
    char digits[12];
    const size_t n = (size_t)snprintf(digits, sizeof(digits), "%u", status);
    size_t now = strlen(line) + 1, most = now;      // it may be longer on the way than at the end
    const char *end = line + (len < now ? len : now - 1);
    char quote = '\0';
    for (char *c = line; (c = status_at(c, end, &quote)); c += 2) {
        now = now - 2 + n + (!quote && part_of_operator(line, c) ? 2 : 0);
        most = now > most ? now : most;
    }
    if (most > size)
        return false;
    quote = '\0';
    for (char *c = line; (c = status_at(c, end, &quote));) {
        const bool apart = !quote && part_of_operator(line, c);
        const size_t put = n + (apart ? 2 : 0);
        memmove(c + put, c + 2, strlen(c + 2) + 1);
        if (apart)
            *c = c[n + 1] = '\'';
        memcpy(c + apart, digits, n);
        c += put;
        end = end - 2 + put;
    }
    return true;
}

bool words_unsplit(char *line, size_t size, size_t *len, const char *word, unsigned char kind) {
    size_t n = *len;
    const bool bare = (kind & WORD_GLOB) && !(kind & WORD_GLOB_QUOTED);     // its wildcards were
    const bool tilde = word[0] == '~' && (!word[1] || word[1] == '/');
    const bool home = tilde && (kind & WORD_HOME);
    const char *rest = word + (home ? word[1] ? 2 : 1 : 0);     // its ~ or ~/ was bare, and stays so
    const bool quote = !*word || *word == '#' || (!n && sh_word(word)) || strpbrk(rest, " '\"\\|>&;<()\t") || (!bare && strpbrk(rest, "*?")) ||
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
            else if (dq_escape_in(line + i, len - i))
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
