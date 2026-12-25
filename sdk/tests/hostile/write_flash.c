// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Must end with: a fault, writing 0x10000000

int main(void) { *(volatile int *)0x10000000 = 0; return 0; }
