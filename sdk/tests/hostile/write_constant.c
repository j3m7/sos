// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Must end with: a fault, writing one of its constants

static const int fixed[4] = {1, 2, 3, 4};
int main(int argc, char **argv) {
    (void)argv;
    ((volatile int *)fixed)[argc & 3] = 0;
    return 0;
}
