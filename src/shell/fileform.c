// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See fileform.h.

#include "shell/fileform.h"

#include <string.h>

static char cat_word[] = "cat";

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

bool fileform_rewrite(words_t *w, int *argc) {
    int n = *argc;
    if (n < 2)
        return false;
    const char *cmd = w->v[0];
    bool file;
    if (!strcmp(cmd, "head"))
        file = n == 3 || (n == 2 && !digits(w->v[1]));
    else if (!strcmp(cmd, "wc"))
        file = n == 2;
    else if (!strcmp(cmd, "grep"))
        file = n - grep_options(w->v, n) == 2;
    else
        return false;
    if (!file || w->n + 2 > SHELL_WORDS_MAX)
        return false;
    // <filter words> <file> <rest>  ->  cat <file> | <filter words> <rest>, where the rest is
    // empty or starts with an operator.
    char *path = w->v[n - 1];
    int rest = w->n - n;
    memmove(&w->v[n + 2], &w->v[n], (size_t)rest * sizeof(w->v[0]));
    memmove(&w->kind[n + 2], &w->kind[n], (size_t)rest);
    memmove(&w->v[3], &w->v[0], (size_t)(n - 1) * sizeof(w->v[0]));
    memmove(&w->kind[3], &w->kind[0], (size_t)(n - 1));
    w->v[0] = cat_word;
    w->kind[0] = WORD_PLAIN;
    w->v[1] = path;
    w->kind[1] = WORD_PLAIN;
    w->v[2] = NULL;                         // an operator's word is NULL
    w->kind[2] = WORD_PIPE;
    w->n += 2;
    w->v[w->n] = NULL;
    *argc = 2;
    return true;
}
