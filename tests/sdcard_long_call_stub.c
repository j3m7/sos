// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/files/sdcard.c's sdcard_long_call() for host tests that link src/fs/fat/freecount.c
// without the card: there is no watchdog to feed. tests/test_freecount.c has its own, which does.

#include "files/sdcard.h"

void sdcard_long_call(bool on) {
    (void)on;
}
