// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Its arguments, as echo prints them. A large .bss for a small file.

int write(int file, const void *from, unsigned bytes);

static char buf[70000];

int main(int argc, char **argv) {
    unsigned n = 0;
    for (int i = 1; i < argc; i++) {
        for (const char *s = argv[i]; *s && n < sizeof buf - 2; s++)
            buf[n++] = *s;
        if (n < sizeof buf - 1)
            buf[n++] = i + 1 < argc ? ' ' : '\n';
    }
    return write(1, buf, n) != (int)n;
}
