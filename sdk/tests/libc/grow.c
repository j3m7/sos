// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// grow.c, for tests/libc.sh: the heap's way to the end of the memory, which SOS clears as the library asks. In small steps, in one,
// and as far as it goes: all of it is zero when it comes, it can be written, and where there is no more sbrk() says so and nothing
// has changed.
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MUST(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

int main(int argc, char **argv) {
    const int step = argc > 1 ? atoi(argv[1]) : 1000;
    size_t all = 0;
    char *from = sbrk(0);
    MUST(from != (void *)-1);
    for (;;) {
        char *p = sbrk(step);
        if (p == (void *)-1) {
            MUST(errno == ENOMEM && sbrk(0) == from + all);
            break;
        }
        MUST(p == from + all);
        for (int i = 0; i < step; i++)
            MUST(!p[i]);
        memset(p, 0x5a, (size_t)step);
        all += (size_t)step;
    }
    while (sbrk(1) != (void *)-1)               // to the last byte
        from[all++] = 0x5a;
    MUST(sbrk(0x7fffffff) == (void *)-1 && sbrk(-1) == (void *)-1 && sbrk(0) == from + all);
    for (size_t i = 0; i < all; i++)
        MUST(from[i] == 0x5a);
    MUST(!malloc(1));
    printf("%s\n", all > 900000 ? "all of it" : "little");
    return 0;
}
