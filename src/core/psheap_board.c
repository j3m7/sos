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

#define UNCACHED_OFFSET 0x04000000u        // 0x11... cached, 0x15... the same bytes uncached

// Recursive, as heap.c's is: a call may come back in through a nested allocation's hook.
auto_init_recursive_mutex(psheap_mutex);

void psheap_lock_enter(void) {
    recursive_mutex_enter_blocking(&psheap_mutex);
}

void psheap_lock_exit(void) {
    recursive_mutex_exit(&psheap_mutex);
}

bool psheap_lock_held(void) {
    return psheap_mutex.enter_count;
}

// The PSRAM answers: a word written at each end reads back, through the uncached mirror (64 MB
// above) so the reads come from the chip, not the cache. Before TLSF writes its first header.
static bool answers(uintptr_t lo, uintptr_t hi) {
    volatile uint32_t *first = (volatile uint32_t *)(lo + UNCACHED_OFFSET);
    volatile uint32_t *last = (volatile uint32_t *)(hi - 4 + UNCACHED_OFFSET);
    *first = 0x5a5aa5a5u;
    *last = 0xc3c33c3cu;
    if (*first != 0x5a5aa5a5u || *last != 0xc3c33c3cu)
        return false;
    *first = ~0x5a5aa5a5u;
    *last = ~0xc3c33c3cu;
    return *first == ~0x5a5aa5a5u && *last == ~0xc3c33c3cu;
}

bool psheap_board_init(void) {
    // The SDK detected the size at boot (PICO_AUTO_DETECT_PSRAM_SIZE, CMakeLists.txt): 0, and
    // not available, when the chip didn't answer its ID read.
    if (!psram_is_available() || psram_get_size() == 0)
        return false;
    // Chip select 1 through the cached window, 0x11000000, after anything the linker put there
    // (the .psram section: empty today). The uncached mirror is never the pool's (psheap_owns()
    // tests these bounds).
    extern char __psram_start__, __psram_end__;
    uintptr_t base = XIP_BASE + 0x01000000u, end = base + psram_get_size();
    uintptr_t lo = (uintptr_t)&__psram_end__;
    if ((uintptr_t)&__psram_start__ != base || lo < base || lo >= end || !answers(lo, end))
        return false;
    return psheap_init((void *)lo, end - lo);
}
