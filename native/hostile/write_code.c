// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Must end with: a fault, writing its own code

int main(void) { *(volatile int *)((unsigned)main & ~3u) = 0; return 0; }
