#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# marked.sh <program or shared library>...: does the firmware's loader take each for one whose code is never to be copied to flash (`cc -private-code`)?
# Says "private" or "open" for each, in a line, and " lines" behind it for a program that may run command lines (`cc -runs-lines`).
set -euo pipefail
src=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../src" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cat > "$work/marked.c" <<'C'
#include <stdio.h>
#include <string.h>
#include "native/load.h"
#include "native/load_lib.h"

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        static uint8_t file[16 << 20];
        const char *why = NULL;
        uint32_t n = 0, at = 0;
        uint8_t more[LOAD_LIB_MORE > LOAD_MORE ? LOAD_LIB_MORE : LOAD_MORE] = { 0 };
        FILE *f = fopen(argv[i], "rb");
        size_t len = f ? fread(file, 1, sizeof file, f) : 0;
        if (f)
            fclose(f);
        if (len >= LOAD_HEAD && !(at = load_more_at(file, len, &n, &why)) && (at = load_lib_more_at(file, len, &why)))
            n = LOAD_LIB_MORE;
        if (!at || at > len || len - at < n) {
            fprintf(stderr, "%s: %s\n", argv[i], why ? why : "no program");
            return 1;
        }
        memcpy(more, file + at, n);
        printf("%s%s\n", load_private(more) ? "private" : "open", load_runs_lines(more) ? " lines" : "");
    }
    return 0;
}
C
gcc -std=gnu11 -Wall -Werror "-I$src" "$work/marked.c" "$src"/native/{load,load_elf,load_fix,link_fix,box_check}.c "$src/core/core1_regions.c" -o "$work/marked"
"$work/marked" "$@"
