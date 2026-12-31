// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include <stdio.h>

int other;
__attribute__((constructor)) static void of_the_other_file(void) {
    other = 7;
    puts("the other file");
}
__attribute__((destructor)) static void end_of_the_other_file(void) { puts("the other file's end"); }
