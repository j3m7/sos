// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The PSRAM pool on the board (docs/design/psram.md §4.6): its lock, and its setup at boot over
// the PSRAM the SDK set up and sized (hardware_psram). Built for the Plus 2 W only.

#include "core/psheap_board.h"

#include "core/psheap.h"
#include "hardware/psram.h"
#include "hardware/regs/addressmap.h"
#include "pico/mutex.h"

// Recursive, as heap.c's is: a call may come back in through a nested allocation's hook.
auto_init_recursive_mutex(psheap_mutex);

void psheap_lock_enter(void) {
    recursive_mutex_enter_blocking(&psheap_mutex);
}

void psheap_lock_exit(void) {
    recursive_mutex_exit(&psheap_mutex);
}

bool psheap_board_init(void) {
    // Chip select 1 through the cached window, 0x11000000; the uncached mirror (0x15000000) is
    // never the pool's (psheap_owns() tests these bounds).
    if (!psram_is_available() || psram_get_size() == 0)
        return false;
    return psheap_init((void *)(XIP_BASE + 0x01000000u), psram_get_size());
}
