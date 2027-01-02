// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/shell/tabfile.c: a program's file for Tab, which anybody may have written. Input: the words typed, a line end, the file.
// Checked: every offer is printable, within its bounds, and there in the text; a line always ends.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "shell/tabfile.h"

#include "fuzz.h"

#define MUST(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)

static void printable(const char *s, size_t most) {
    MUST(strlen(s) <= most);
    for (; *s; s++)
        MUST(*s > ' ' && *s <= '~');
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    const uint8_t *nl = size ? memchr(data, '\n', size) : NULL;
    if (!nl)
        return 0;
    char *typed = strndup((const char *)data, (size_t)(nl - data)), *words[32], *rest = typed;
    int n = 0;
    for (char *w; n < 32 && (w = strsep(&rest, " "));)
        words[n++] = w;                 // empty ones too, as '' is on the line
    const size_t len = size - (size_t)(nl + 1 - data);
    char *text = malloc(len + 1);       // one more for a length of 0, never to be read
    memcpy(text, nl + 1, len);
    text[len] = '\x01';
    tabfile_line_t line;
    if (tabfile_find(text, len, words, n, &line)) {
        MUST(line.at > text && line.at <= line.end && line.end <= text + len && line.at[-1] == ':');
        MUST(!memchr(line.at, '\n', (size_t)(line.end - line.at)));
        tabfile_offer_t o;
        size_t offers = 0;
        while (tabfile_next(&line, 65535, &o)) {
            MUST(++offers <= len);
            printable(o.text, o.kind == TABFILE_WORD ? TABFILE_WORD_MAX : TABFILE_DIR_MAX);
            printable(o.ending, TABFILE_WORD_MAX);
            if (o.kind == TABFILE_WORD)
                MUST(o.text[0] && o.text[0] != '~' && !line.beyond && memmem(text, len, o.text, strlen(o.text)));
            else if (o.kind == TABFILE_NAMES)
                MUST(o.text[0] == '/' && o.text[strlen(o.text) - 1] == '/' && !strchr(o.ending, '/') && !line.beyond);
            else
                MUST(o.kind == TABFILE_FILES);
        }
    }
    free(text);
    free(typed);
    return 0;
}
