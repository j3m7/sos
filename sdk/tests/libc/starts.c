// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Functions that run before main() and after it (libc.sh, with starts2.c): in which order, what the first are given, that the library
// works there already, and how a program ends. The word on the command line says how.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern int other;
static char *kept;
static int in_main;

__attribute__((constructor)) static void first(void) { printf("first, other %d\n", other); }
__attribute__((constructor)) static void second(int argc, char **argv, char **envp) {
    printf("second: %d %s %d %s\n", argc, argv[1], envp != NULL, getenv("USER"));
    kept = malloc(10);
    strcpy(kept, "kept");
    if (!strcmp(argv[1], "early"))
        exit(5);
}
__attribute__((destructor)) static void last(void) { printf("last, main %d\n", in_main); }
__attribute__((destructor)) static void before_it(void) { puts("before it"); }

static void handler(void) { puts("atexit"); }
static void nothing(void) {}

int main(int argc, char **argv) {
    (void)argc;
    in_main = 1;
    printf("main, %s\n", kept);
    if (!strcmp(argv[1], "many")) {             // C asks for 32 at least
        int n = 0;
        while (n < 32 && !atexit(nothing))
            n++;
        printf("%d handlers\n", n);
        return 0;
    }
    atexit(handler);
    if (!strcmp(argv[1], "now")) {
        fflush(stdout);
        _exit(4);
    }
    if (!strcmp(argv[1], "exit"))
        exit(6);
    return 3;
}
