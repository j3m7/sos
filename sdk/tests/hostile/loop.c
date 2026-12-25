// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Must end with: Ctrl-C or core1 stop, after 1 s

int main(void) { for (;;) __asm__ volatile(""); }
