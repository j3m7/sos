// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Must end with: Ctrl-C or kill, at once

int write(int file, const void *from, unsigned bytes);
int main(void) { for (;;) write(1, "flood\n", 6); }
