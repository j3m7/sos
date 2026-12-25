// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Must end with: "Ctrl-C or core1 stop", at once: sleeps for ever, in short ones and long ones.

#include "sos.h"

int main(int argc, char **argv) {
    (void)argv;
    write(1, "sleeping\n", 9);
    for (;;)
        sleep_us(argc > 1 ? ~0ull : 50);
}
