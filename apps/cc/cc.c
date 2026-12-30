// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `cc` on the board: the compiler's own main() behind one that adds what every program for SOS needs, so that
// `cc hello.c -o hello` is enough. What the compiler needs (sdk/tools/card.sh) is in apps/cc beside the bin/ this was
// started from, as its package puts it, or else in SOS_CC.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef SOS_CC
#define SOS_CC "/var/cc"
#endif

int compiler_main(int argc, char **argv);       // source/driver/tcc.c's

// A '@' stands for where the libraries are.
static const char *const FIRST[] = {
    "-B@/lib", "-L@/lib", "-ccompat", "-fvisibility=hidden", "-mcpu=cortex-m33", "-mfloat-abi=softfp",
    "-mfpu=fpv5-sp-d16", "-nostdlib", "-nostdinc", "-I@/include", "-I@/lib/include",
    "-fno-diagnostics-color",       // SOS shows a program's escapes as text
};
static const char *const LAST[] = {
    "@/lib/libc.a", "@/lib/libtcc1.a", "@/lib/fp/libtcc1-fp-vfpv4-sp-armv8m.a",
};
#define COUNT(a) (sizeof(a) / sizeof(a)[0])

static char base[300] = SOS_CC;

// By its name a program is given its whole path: "/home/alice/bin/cc" has "/home/alice/apps/cc".
static void find_base(const char *self) {
    static const char bin[] = "/bin/cc", app[] = "/apps/cc", probe[] = "/lib/sos.o";
    if (!strcmp(self, "bin/cc"))                // `native bin/cc`
        self = "./bin/cc";
    size_t n = strlen(self), b = sizeof bin - 1;
    char path[sizeof base + sizeof probe];
    if (n < b || strcmp(self + n - b, bin) || n - b + sizeof app > sizeof base)
        return;
    memcpy(path, self, n - b);
    strcpy(path + n - b, app);
    size_t len = strlen(path);
    strcpy(path + len, probe);
    FILE *f = fopen(path, "rb");
    if (!f)
        return;
    fclose(f);
    path[len] = '\0';
    strcpy(base, path);
}

static char *placed(const char *s) {
    const char *at = strchr(s, '@');
    size_t n = strlen(s), before = at ? (size_t)(at - s) : n;
    char *to = malloc(n + sizeof base);
    if (!to) {
        fputs("cc: out of memory\n", stderr);
        exit(1);
    }
    memcpy(to, s, before);
    to[before] = '\0';
    if (at) {
        strcat(to, base);
        strcat(to, at + 1);
    }
    return to;
}

// Does this command make a program? Not with one of the options that stop earlier, or without a file.
static int links(int argc, char **argv) {
    int files = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-') {
            files++;
            continue;
        }
        if (!strcmp(a, "-c") || !strcmp(a, "-S") || !strcmp(a, "-E") || !strcmp(a, "-r") || !strcmp(a, "-ar") ||
            !strcmp(a, "-M") || !strcmp(a, "-MM"))
            return 0;
        // Options whose value is the next word: it's no file.
        if (!strcmp(a, "-o") || !strcmp(a, "-I") || !strcmp(a, "-D") || !strcmp(a, "-U") || !strcmp(a, "-L") ||
            !strcmp(a, "-l") || !strcmp(a, "-include") || !strcmp(a, "-isystem") || !strcmp(a, "-x") ||
            !strcmp(a, "-MF") || !strcmp(a, "-MT") || !strcmp(a, "-MQ"))
            i++;
    }
    return files > 0;
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "-ar"))    // the archiver looks for its option in the first place
        return compiler_main(argc, argv);
    char **all = malloc(((size_t)argc + COUNT(FIRST) + COUNT(LAST) + 2) * sizeof *all);
    if (!all) {
        fputs("cc: out of memory\n", stderr);
        return 1;
    }
    find_base(argv[0]);
    int n = 0, whole = links(argc, argv);
    all[n++] = argv[0];
    if (argc > 1)                               // alone it prints its help
        for (unsigned i = 0; i < COUNT(FIRST); i++)
            all[n++] = placed(FIRST[i]);
    if (whole)
        all[n++] = placed("@/lib/sos.o");
    for (int i = 1; i < argc; i++)
        all[n++] = argv[i];
    if (whole)
        for (unsigned i = 0; i < COUNT(LAST); i++)
            all[n++] = placed(LAST[i]);
    all[n] = NULL;
    return compiler_main(n, all);
}
