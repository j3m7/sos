// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

int write(int file, const void *from, unsigned bytes);

int main(void) {
    write(1, "hello\n", 6);
    return 0;
}
