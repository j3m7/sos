// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Must end with: a fault, running its own data

int code[] = {0x47702000};
int main(void) { return ((int (*)(void))((unsigned)code | 1))(); }
