// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "core/stackmon.h"

#include <stdint.h>

#ifdef SOS_TEST_COMMANDS
#include "hardware/sync.h"
#endif

#define PATTERN 0x5a5aa5a5u

extern uint32_t __StackBottom[], __StackTop[];   // the region's ends (linker script)

void __attribute__((noinline)) stackmon_paint(void) {
    uint32_t here;
    // Leave a margin below the current frame for this function and anything an interrupt pushes.
    uint32_t *limit = (uint32_t *)(((uintptr_t)&here - 256) & ~3u);
    for (uint32_t *p = __StackBottom; p < limit; p++)
        *p = PATTERN;
}

#ifdef SOS_TEST_COMMANDS
size_t __attribute__((noinline)) stackmon_repaint(void) {
    size_t before = stackmon_peak();
    uint32_t here;
    // The same margin as at boot, below this frame. With interrupts off nothing else uses the
    // stack below it while it is painted; an interrupt taken afterwards counts in the new peak,
    // as it should.
    uint32_t *limit = (uint32_t *)(((uintptr_t)&here - 256) & ~3u);
    uint32_t saved = save_and_disable_interrupts();
    for (uint32_t *p = __StackBottom; p < limit; p++)
        *p = PATTERN;
    restore_interrupts(saved);
    return before;
}

static bool armed;                          // `mem stack sync`: the next mail sync's request

void stackmon_arm(void) {
    armed = true;
}

bool stackmon_take_arm(void) {
    bool was = armed;
    armed = false;
    return was;
}
#endif

size_t stackmon_peak(void) {
    const uint32_t *p = __StackBottom;
    while (p < __StackTop && *p == PATTERN)
        p++;
    return (size_t)((uintptr_t)__StackTop - (uintptr_t)p);
}

size_t stackmon_size(void) {
    return (size_t)((uintptr_t)__StackTop - (uintptr_t)__StackBottom);
}

size_t stackmon_room(void) {
    uintptr_t sp, lim;
    __asm volatile("mov %0, sp" : "=r"(sp));
    __asm volatile("mrs %0, msplim" : "=r"(lim));
    if (sp < (uintptr_t)__StackBottom || sp > (uintptr_t)__StackTop)
        return SIZE_MAX;                    // not core 0's stack
    if (!lim)
        lim = (uintptr_t)__StackBottom;     // no guard set: the region's end
    return sp > lim ? (size_t)(sp - lim) : 0;
}
