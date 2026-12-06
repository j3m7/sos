// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See fileform.h.

#include "shell/fileform.h"

#include <string.h>

static char cat_word[] = FILEFORM_CAT;

static bool digits(const char *s) {
    if (!*s)
        return false;
    for (; *s; s++)
        if (*s < '0' || *s > '9')
            return false;
    return true;
}

// grep's option words (pipe.c's grep_open(): words of v, i and n letters) before its text.
static int grep_options(char **argv, int argc) {
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        size_t n = 1;
        while (argv[i][n] == 'v' || argv[i][n] == 'i' || argv[i][n] == 'n')
            n++;
        if (argv[i][n])
            break;
    }
    return i;
}

// Reverse w's words [from, to), kinds with them.
static void reverse(words_t *w, int from, int to) {
    for (to--; from < to; from++, to--) {
        char *v = w->v[from];
        unsigned char k = w->kind[from];
        w->v[from] = w->v[to];
        w->kind[from] = w->kind[to];
        w->v[to] = v;
        w->kind[to] = k;
    }
}

// Move w's words [from, to) up by `by`, from their end (the slots above are free).
static void move_up(words_t *w, int from, int to, int by) {
    for (int i = to - 1; i >= from; i--) {
        w->v[i + by] = w->v[i];
        w->kind[i + by] = w->kind[i];
    }
}

bool fileform_rewrite(words_t *w, int *argc) {
    int n = *argc;
    if (n < 2)
        return false;
    const char *cmd = w->v[0];
    int own;                                // the filter's words: its name, options, count, text
    if (!strcmp(cmd, "head"))
        own = digits(w->v[1]) ? (n >= 3 ? 2 : n) : 1;
    else if (!strcmp(cmd, "wc"))
        own = 1;
    else if (!strcmp(cmd, "grep"))
        own = grep_options(w->v, n) + 1;    // the text after the options
    else
        return false;
    int files = n - own;
    if (files < 1 || w->n + 3 > w->cap)
        return false;
    // <filter words> <files> <rest>  ->  cat-files <filter> <files> | <filter words> <rest>,
    // where the rest is empty or starts with an operator.
    char *filter = w->v[0];
    move_up(w, n, w->n, 3);                 // the rest
    reverse(w, 0, own);                     // filter words, files -> files, filter words:
    reverse(w, own, n);                     // three reversals rotate the two blocks
    reverse(w, 0, n);
    move_up(w, files, n, 3);                // the filter's words, after the pipe
    move_up(w, 0, files, 2);                // the files, after cat-files <filter>
    w->v[0] = cat_word;
    w->kind[0] = WORD_PLAIN;
    w->v[1] = filter;
    w->kind[1] = WORD_PLAIN;
    w->v[2 + files] = NULL;                 // an operator's word is NULL
    w->kind[2 + files] = WORD_PIPE;
    w->n += 3;
    w->v[w->n] = NULL;
    *argc = 2 + files;
    return true;
}
