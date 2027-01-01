// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// refused.c <case>, for tests/libc.sh: what the library tells SOS of memory that it couldn't give. Ends with 0 if it did give it.
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv) {
    const char *what = argc > 1 ? argv[1] : "";
    void *p = NULL;
    errno = 0;
    if (!strcmp(what, "large"))             // 300 KB
        p = malloc(300 * 1024);
    else if (!strcmp(what, "sbrk"))
        p = (p = sbrk(300 * 1024)) == (void *)-1 ? NULL : p;
    else if (!strcmp(what, "back"))         // no memory is asked for
        p = sbrk(-1) == (void *)-1 ? NULL : main;
    else if (!strcmp(what, "huge"))
        p = malloc(32u << 20);
    else if (!strcmp(what, "times"))
        p = calloc(1u << 20, 1u << 20);
    else if (!strcmp(what, "aligned"))
        p = aligned_alloc(1u << 24, 8);
    else if (!strcmp(what, "moved")) {      // it can't grow where it is, and goes to the free block of before
        char *first = malloc(110 * 1024), *last = malloc(90 * 1024);
        free(first);
        p = last ? realloc(last, 109 * 1024) : NULL;
        if (p != first)
            return 9;
        errno = ENOMEM;                     // the test wants a program that fails all the same
        return 1;
    }
    else if (!strcmp(what, "grows")) {      // where it is: that takes 90 KB more, a second block 240
        p = malloc(150 * 1024);
        p = p ? realloc(p, 240 * 1024) : NULL;
    }
    return p ? 0 : errno == ENOMEM ? 1 : 8;
}
