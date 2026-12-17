// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// lwext4 on the board, whichever image has it (the ext4 build, SOS_FS_EXT4, or phase 1's test
// command, SOS_EXT4_TEST): the allocator's backend on the SOS heap (fs/ext4_mem.h) and the fatal
// path for lwext4's asserts.

#include <stdbool.h>
#include <stddef.h>

#include <ext4_debug.h>

#include "core/fault.h"
#include "core/heaptag.h"
#include "fs/ext4_board.h"
#include "fs/ext4_mem.h"

// --- lwext4's asserts ---------------------------------------------------------------------------

// A failed assert is a bug or damage lwext4 didn't expect: the fatal path, which records it and
// resets (ext4.md §5.2, 1). The card's state is whatever reached it; the journal replays at the
// next mount.
void ext4_assert_failed(const char *file, int line) {
    sos_panic("lwext4: assert failed at %s:%d", file, line);
}

// --- the allocator's backend --------------------------------------------------------------------

static bool big_in_sram;

void ext4_board_big_in_sram(bool sram) {
    big_in_sram = sram;
}

void *ext4_mem_raw_alloc(size_t n, bool big) {
    // Big blocks are the cache's and the journal's block buffers: no keys (ext4.md §5.4).
    return heap_alloc_in(HEAP_EXT4, big && !big_in_sram ? HEAP_BULK : HEAP_FAST, n);
}

void ext4_mem_raw_free(void *p) {
    heap_release(HEAP_EXT4, p);
}
