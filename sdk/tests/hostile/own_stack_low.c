// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Must end with: a fault, the stack's limit. A stack of its own among its variables, below the one it was given.

#include "own_stack.h"

static unsigned room[128];

int main(void) {
    return on_it((unsigned)(room + 128)) == 6 ? 1 : 2;
}
