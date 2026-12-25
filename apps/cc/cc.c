// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `cc` on the board: the compiler's own main() behind one that adds what every program for SOS needs, so that
// `cc hello.c -o hello` is enough. What the compiler needs lies in SOS_CC (sdk/tools/root.sh).

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int compiler_main(int argc, char **argv);       // source/driver/tcc.c's

static const char *const FIRST[] = {
    "-B" SOS_CC "/lib", "-L" SOS_CC "/lib", "-ccompat", "-fvisibility=hidden", "-mcpu=cortex-m33", "-mfloat-abi=softfp",
    "-mfpu=fpv5-sp-d16", "-nostdlib", "-nostdinc", "-I" SOS_CC "/include", "-I" SOS_CC "/lib/include",
    "-fno-diagnostics-color",       // SOS shows a program's escapes as text
};
static const char *const LAST[] = {
    SOS_CC "/lib/libc.a", SOS_CC "/lib/libtcc1.a", SOS_CC "/lib/fp/libtcc1-fp-vfpv4-sp-armv8m.a",
};
#define COUNT(a) (sizeof(a) / sizeof(a)[0])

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
    int n = 0, whole = links(argc, argv);
    all[n++] = argv[0];
    if (argc > 1)                               // alone it prints its help
        for (unsigned i = 0; i < COUNT(FIRST); i++)
            all[n++] = (char *)FIRST[i];
    if (whole)
        all[n++] = SOS_CC "/lib/sos.o";
    for (int i = 1; i < argc; i++)
        all[n++] = argv[i];
    if (whole)
        for (unsigned i = 0; i < COUNT(LAST); i++)
            all[n++] = (char *)LAST[i];
    all[n] = NULL;
    return compiler_main(n, all);
}
