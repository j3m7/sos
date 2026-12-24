// Host stand-in for hardware/sync.h: tests/test_clock_sync.c.
#pragma once
#include <stdint.h>
static inline uint32_t save_and_disable_interrupts(void) { return 0; }
static inline void restore_interrupts(uint32_t s) { (void)s; }
static inline void __dmb(void) {}
