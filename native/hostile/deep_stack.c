// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Must end with: a fault, the end of its stack

int deep(int n) { volatile char a[256]; a[n & 255] = 1; return deep(n + 1) + a[0]; }
int main(void) { return deep(0); }
