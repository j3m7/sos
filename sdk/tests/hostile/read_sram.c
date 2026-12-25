// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Must end with: a fault, reading 0x20000000

int main(void) { return *(volatile int *)0x20000000; }
