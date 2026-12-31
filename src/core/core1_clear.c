// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See core1_clear.h. PSRAM is seen twice: at 0x11... through the cache, at 0x15... past it. What the cache does is in the
// RP2350 datasheet, §4.4.1: it is one cache for both cores, inside the memory interface; a line holds 8 bytes.
//
// No old line is written back over the zeros. Lines that the last user wrote may still be "dirty", and the cache writes such a
// line out whenever it needs the room. So they are dropped first: "Invalidate: Marks a cache line as no longer containing data
// [...] Does not write back any data to external memory" (§4.4.1.1). The barrier has that done before the first zero is written.
//
// No old line is read afterwards. A line is allocated only by a cached read or write (§4.4.1.2), and there should be none between
// the drop and the end of the zeros: the memory is nobody else's yet. A read there would leave a line of old data, so the lines
// are dropped once more when the zeros are written. The task's first access misses and reads the chip.
//
// The range is whole lines, so nothing beside it is dropped: that could be somebody's only copy.

#include "core/core1_clear.h"

#include <stdint.h>
#include <string.h>

#include "hardware/regs/addressmap.h"
#include "hardware/sync.h"
#include "hardware/xip_cache.h"

#include "core/core1_mem.h"

#define PSRAM_AT    (XIP_BASE + 0x01000000u)        // chip select 1
#define PSRAM_SPAN  0x01000000u
#define PAST_CACHE  (XIP_NOCACHE_NOALLOC_BASE - XIP_BASE)

_Static_assert(CORE1_MEM_ALIGN % 8 == 0, "whole lines of the cache");

#ifdef SOS_BOX_TEST
core1_clear_test_t core1_clear_test;
#endif

void core1_clear(void *at, size_t n) {
    uintptr_t a = (uintptr_t)at;
#ifdef SOS_BOX_TEST
    if (core1_clear_test != CLEAR_AS_IT_IS)
        memset(at, 0xa5, n);
#endif
    if (a < PSRAM_AT || a - PSRAM_AT >= PSRAM_SPAN || (a | n) % CORE1_MEM_ALIGN) {
        memset(at, 0, n);
        return;
    }
#ifdef SOS_BOX_TEST
    if (core1_clear_test != CLEAR_WITHOUT_THE_DROP)
#endif
        xip_cache_invalidate_range(a - XIP_BASE, n);
    __dsb();
    memset((void *)(a + PAST_CACHE), 0, n);
    __dsb();
#ifdef SOS_BOX_TEST
    if (core1_clear_test != CLEAR_WITHOUT_THE_DROP)
#endif
        xip_cache_invalidate_range(a - XIP_BASE, n);
}
