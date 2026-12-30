// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See fileform.h.

#include "shell/fileform.h"

#include <string.h>

#include "shell/options.h"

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

#if SOS_HAVE_FILES // the rewrite's: with no card there are no files to read
static char cat_word[] = FILEFORM_CAT;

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
#endif

// The filter's own words (its name, options, count, text) of the command's n, or 0 for a command
// that isn't head, grep or wc. head's and wc's options move in front of their files, `kind` (or NULL)
// with them.
static int own_words(char **v, unsigned char *kind, int n) {
    if (n < 2)
        return 0;
    if (!strcmp(v[0], "head")) {
        int at = options_sort(n, v, kind, HEAD_OPTIONS);
        return at == 1 && digits(v[1]) ? (n >= 3 ? 2 : n) : at;     // `head 5 <file>`
    }
    if (!strcmp(v[0], "wc"))
        return options_sort(n, v, kind, WC_OPTIONS);
    if (!strcmp(v[0], "grep"))
        return grep_options(v, n) + 1;      // the text after the options
    return 0;
}

int fileform_grep_text(int argc, char **argv) {
    return grep_options(argv, argc);
}

int fileform_files(int argc, char **argv) {
    int own = own_words(argv, NULL, argc);
    return own && argc > own ? argc - own : 0;
}

#if SOS_HAVE_FILES
bool fileform_rewrite(words_t *w, int *argc) {
    int n = *argc;
    int own = own_words(w->v, w->kind, n);
    int files = own && n > own ? n - own : 0;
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
#else
bool fileform_rewrite(words_t *w, int *argc) {
    (void)w;
    (void)argc;
    return false;                           // no card: no files to read, nothing to rewrite
}
#endif
