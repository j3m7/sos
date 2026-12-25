// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// words [file]: how many lines, words and bytes, and the ten most used words, of a file or the input.

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { char *text; unsigned long times; } word_t;
static word_t *words;
static size_t n_words, room;

static int by_text(const void *a, const void *b) { return strcmp(((const word_t *)a)->text, ((const word_t *)b)->text); }

static int by_times(const void *a, const void *b) {
    const word_t *x = a, *y = b;
    return x->times != y->times ? (x->times < y->times ? 1 : -1) : strcmp(x->text, y->text);
}

static int add(const char *text) {
    if (n_words == room) {
        size_t more = room ? room * 2 : 256;
        word_t *grown = realloc(words, more * sizeof *words);
        if (!grown)
            return -1;
        words = grown;
        room = more;
    }
    char *copy = strdup(text);
    if (!copy)
        return -1;
    words[n_words++] = (word_t){copy, 1};
    return 0;
}

int main(int argc, char **argv) {
    FILE *f = argc > 1 ? fopen(argv[1], "r") : stdin;
    if (!f) {
        fprintf(stderr, "words: %s: %s\n", argv[1], strerror(errno));
        return 1;
    }
    unsigned long lines = 0, total = 0, bytes = 0;
    char word[64];
    size_t len = 0;
    int c;
    do {
        c = fgetc(f);
        if (c != EOF)
            bytes++;
        lines += c == '\n';
        if (c != EOF && isalnum(c)) {
            if (len < sizeof word - 1)
                word[len++] = (char)tolower(c);
        } else if (len) {
            word[len] = '\0';
            len = 0;
            total++;
            if (add(word) < 0) {
                fprintf(stderr, "words: out of memory after %lu words\n", total);
                return 1;
            }
        }
    } while (c != EOF);
    if (ferror(f)) {
        perror("words");
        return 1;
    }
    size_t kept = 0;
    qsort(words, n_words, sizeof *words, by_text);
    for (size_t i = 0; i < n_words; i++) {
        if (kept && !strcmp(words[kept - 1].text, words[i].text)) {
            words[kept - 1].times++;
            free(words[i].text);
        } else {
            words[kept++] = words[i];
        }
    }
    qsort(words, kept, sizeof *words, by_times);
    printf("%lu lines, %lu words, %lu bytes, %u different words\n", lines, total, bytes, (unsigned)kept);
    for (size_t i = 0; i < kept && i < 10; i++)
        printf("%6lu %5.1f%%  %s\n", words[i].times, 100.0 * words[i].times / total, words[i].text);
    return fclose(f) == EOF;
}
