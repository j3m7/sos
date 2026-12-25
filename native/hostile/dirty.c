// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Must end with: "clean": its memory holds nothing of the last program

int write(int file, const void *from, unsigned bytes);
static unsigned all[400000];
int main(void) {
    unsigned n = 0;
    for (int i = 0; i < 400000; i++) {
        n += all[i] != 0;
        all[i] = 0x5ec7e700;
    }
    write(1, n ? "DIRTY\n" : "clean\n", 6);
    return n != 0;
}
