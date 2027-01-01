// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `cc` on the board: the compiler's own main() behind one that tells it where its files are (sdk/tools/build-self.sh): in the
// directory this was started from, or in apps/cc beside the bin/ it was started from, as its package puts it, or else in SOS_CC.
// Which of them a command needs, start file, libraries or headers, the compiler knows when it has read all its options
// (config.h, sdk/tools/build-cc.sh).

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

// By its name a program is given its whole path: "/home/alice/bin/cc" has "/home/alice/apps/cc".
static void find_base(const char *self) {
    static const char bin[] = "bin/cc", name[] = "/cc";
    size_t n = strlen(self), b = sizeof bin - 1, c = sizeof name - 1;
    if (n >= c && !strcmp(self + n - c, name) && is_base(self, n - c, ""))
        return;
    if (n >= b && !strcmp(self + n - b, bin) && (n == b || self[n - b - 1] == '/'))
        is_base(self, n - b, "apps/cc");        // "apps/cc" for `native bin/cc`
}

#ifdef __FDPIC__                        // made as its programs are, and so is the library beside it
// Would this link a program in one part? The last of these options counts; with the others nothing is linked with the library.
// (-static with -mfdpic is the compiler's to refuse.)
static int is_one_part(int argc, char **argv) {
    static const char *const others[] = { "-c", "-E", "-S", "-r", "-ar", "-nostdlib" };
    int one = 0;
    for (int i = 1; i < argc; i++) {
        for (size_t k = 0; k < sizeof others / sizeof *others; k++)
            if (!strcmp(argv[i], others[k]))
                return 0;
        if (!strcmp(argv[i], "-mno-fdpic") || !strcmp(argv[i], "-static"))
            one = 1;
        if (!strcmp(argv[i], "-mfdpic"))
            one = 0;
    }
    return one;
}
#endif

int main(int argc, char **argv) {
#ifdef __FDPIC__
    if (is_one_part(argc, argv)) {
        fputs("cc: the C library here is only for programs that can share their code: leave out -mno-fdpic and -static\n", stderr);
        return 1;
    }
#endif
    char **all = malloc(((size_t)argc + 2) * sizeof *all);
    if (!all) {
        fputs("cc: out of memory\n", stderr);
        return 1;
    }
    find_base(argv[0]);
    all[0] = argv[0];
    all[1] = base;
    for (int i = 1; i <= argc; i++)             // the NULL too
        all[i + 1] = argv[i];
    return compiler_main(argc + 1, all);
}
