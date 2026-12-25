// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Must end with: status 0: every write refused

int write(int file, const void *from, unsigned bytes);
int main(void) {
    static char c[8];
    static const unsigned at[] = {0, 0x10000000, 0x20000000, 0x40000000, 0xe000ed00, 0xfffffffc};
    int bad = 0;
    for (int i = 0; i < 6; i++)
        bad |= write(1, (void *)at[i], 8) != -14;
    bad |= write(1, c, 0x7fffffff) != -14 || write(1, c, 0xffffffff) != -14;
    bad |= write(7, c, 8) != -9;
    return bad;
}
