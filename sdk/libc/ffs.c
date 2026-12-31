// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// <strings.h>: the place of the lowest bit that is set, counted from 1; 0 if there is none. The compiler computes them of
// a constant, and calls these otherwise.

#include <strings.h>

int ffs(int value) { return value ? __builtin_ctz((unsigned)value) + 1 : 0; }
int ffsl(long value) { return value ? __builtin_ctzl((unsigned long)value) + 1 : 0; }
int ffsll(long long value) { return value ? __builtin_ctzll((unsigned long long)value) + 1 : 0; }
