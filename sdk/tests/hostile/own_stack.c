// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Must end with: "on it" twice and "held". Two stacks of its own inside the one it was given, as coroutines have them.

#include "own_stack.h"

int main(void) {
    unsigned one[128], two[128];
    if (on_it((unsigned)(one + 128)) != 6 || on_it((unsigned)(two + 128)) != 6)
        return 1;
    write(1, "held\n", 5);
    return 0;
}
