// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `cc` on the board: the compiler's own main() behind one that tells it where its files are (sdk/tools/build-self.sh): in the
// directory this was started from, or in apps/cc beside the bin/ it was started from, as its package puts it, or else in SOS_CC.
// Which of them a command needs, start file, libraries or headers, the compiler knows when it has read all its options
// (config.h, sdk/tools/build-cc.sh).
//
// Started as cc.static it makes programs with the C library in them, which need no /var/lib/libc.so.1. cc takes lib/libc.so, a linker
// script that names that file, where there is one (sdk/tools/build-self.sh); -static-pie passes over it, and so does -static, which
// is the same here: the compiler's own -static makes a program in one part.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef SOS_CC
#define SOS_CC "/var/cc"
#endif

int compiler_main(int argc, char **argv);       // tcc.c's

static char base[300] = "-B" SOS_CC;

// Are the compiler's files in this directory, the first n bytes of path and then more?
static int is_base(const char *path, size_t n, const char *more) {
    char probe[sizeof base + 16];
    if (n + strlen(more) >= sizeof base - 2)
        return 0;
    memcpy(probe, path, n);
    strcpy(probe + n, more);
    size_t len = strlen(probe);
    strcpy(probe + len, "/lib/crt1.o");
    FILE *f = fopen(probe, "rb");
    if (!f)
        return 0;
    fclose(f);
    probe[len] = '\0';
    strcpy(base + 2, probe);
    return 1;
}

// The length of the program's path without the ".static" at its end.
static size_t without_static(const char *self) {
    static const char end[] = "cc.static";
    size_t n = strlen(self), e = sizeof end - 1;
    return n >= e && !strcmp(self + n - e, end) && (n == e || self[n - e - 1] == '/') ? n - (e - 2) : n;
}

// By its name a program is given its whole path: "/home/alice/bin/cc" has "/home/alice/apps/cc".
static void find_base(const char *self) {
    static const char bin[] = "bin/cc", name[] = "/cc";
    size_t n = without_static(self), b = sizeof bin - 1, c = sizeof name - 1;
    if (n >= c && !memcmp(self + n - c, name, c) && is_base(self, n - c, ""))
        return;
    if (n >= b && !memcmp(self + n - b, bin, b) && (n == b || self[n - b - 1] == '/'))
        is_base(self, n - b, "apps/cc");        // "apps/cc" for `native bin/cc`
}

#ifdef __FDPIC__                        // made as its programs are, and so is the library beside it
// Would this link a program in one part? The last of these options counts; with the others nothing is linked with the library.
static int is_one_part(int argc, char **argv) {
    static const char *const others[] = { "-c", "-E", "-S", "-r", "-ar", "-nostdlib" };
    int one = 0;
    for (int i = 1; i < argc; i++) {
        for (size_t k = 0; k < sizeof others / sizeof *others; k++)
            if (!strcmp(argv[i], others[k]))
                return 0;
        if (!strcmp(argv[i], "-mno-fdpic"))
            one = 1;
        if (!strcmp(argv[i], "-mfdpic"))
            one = 0;
    }
    return one;
}
#endif

// Has the compiler's directory the file that makes programs share the library?
static int shares(void) {
    char name[sizeof base + 16];
    strcpy(name, base + 2);
    FILE *f = fopen(strcat(name, "/lib/libc.so"), "rb");
    if (f)
        fclose(f);
    return f != NULL;
}

static int has(int argc, char **argv, const char *option) {
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], option))
            return 1;
    return 0;
}

// Is it only an answer that is wanted, or an archive? The compiler takes these options with none but -v and -B before them.
static int is_alone(int argc, char **argv) {
    static const char *const first[] = { "-ar", "-h", "-hh", "-?", "-help", "--help", "-print-search-dirs" };
    int at = 1;
    while (at < argc && (!strncmp(argv[at], "-v", 2) || !strncmp(argv[at], "-B", 2)))
        at++;
    if (at == argc || (argc == 2 && argv[1][0] == '-' && argv[1][1]))
        return 1;
    for (size_t i = 0; i < sizeof first / sizeof *first; i++)
        if (!strcmp(argv[at], first[i]))
            return 1;
    return 0;
}

int main(int argc, char **argv) {
#ifdef __FDPIC__
    if (is_one_part(argc, argv)) {
        fputs("cc: the C library here is only for programs that can share their code: leave out -mno-fdpic\n", stderr);
        return 1;
    }
#endif
    char **all = malloc(((size_t)argc + 5) * sizeof *all);
    if (!all) {
        fputs("cc: out of memory\n", stderr);
        return 1;
    }
    find_base(argv[0]);
    int n = 0;
    all[n++] = argv[0];
    all[n++] = base;
    if (shares() && !is_alone(argc, argv)) {
        all[n++] = "-D__SOS_SHARED__";          // the headers mark what is the library's: an object file goes into either kind of program
        if (without_static(argv[0]) < strlen(argv[0]) && !has(argc, argv, "-shared"))
            all[n++] = "-static-pie";
    }
    all[n++] = "-mplain-atomics";               // a program's data is in PSRAM, where strex never stores; -mno-plain-atomics takes the others
    for (int i = 1; i < argc; i++)
#ifdef __FDPIC__
        all[n++] = strcmp(argv[i], "-static") ? argv[i] : "-static-pie";
#else
        all[n++] = argv[i];
#endif
    all[n] = NULL;
    return compiler_main(n, all);
}
