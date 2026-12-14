// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The main loop's sleep: see loopwake.h and docs/design/wake-on-event.md §3.2.
#include "core/loopwake.h"

#include <string.h>

// Set from any context on either core, taken once a pass by core 0. A plain static: in .bss, so in
// main SRAM, where the global exclusive monitor makes the atomic OR safe across both cores. Alone
// in its 16-byte reservation granule (datasheet §2.1.6), so stores to its neighbours don't make
// the exclusives retry.
static struct {
    uint32_t bits;
    uint32_t pad[3];
} wake __attribute__((aligned(16)));
static uint64_t due_us = UINT64_MAX;    // core 0 only: the main loop's pass
static loopwake_stats_t st;

static inline void barrier_sev(void) {
#if defined(__arm__)
    // The bits are stored before the event: a __dmb() doesn't order the SEV (§3.2).
    __asm volatile("dsb" ::: "memory");
    __asm volatile("sev");
#endif
}

void loop_wake(uint32_t classes) {
    __atomic_fetch_or(&wake.bits, classes, __ATOMIC_RELEASE);
    barrier_sev();
}

void loop_due(uint64_t at_us) {
    if (at_us < due_us)
        due_us = at_us;
}

void loop_due_now(void) {
    due_us = 0;
}

uint64_t loop_due_at(void) {
    return due_us;
}

uint32_t loop_pass_begin(void) {
    // Taken before any poll runs: a wake from before this is found by the polls after it; one
    // during the pass leaves bits for loop_sleep() to see.
    uint32_t bits = __atomic_exchange_n(&wake.bits, 0, __ATOMIC_ACQUIRE);
    for (unsigned i = 0; i < WAKE_CLASSES; i++)
        if (bits & (1u << i))
            st.wakes[i]++;
    due_us = UINT64_MAX;
    return bits;
}

static void awake(void) {
    if (++st.awake_run > st.awake_run_max)
        st.awake_run_max = st.awake_run;
}

void loop_sleep(uint64_t (*clock)(void), void (*wait)(uint64_t until_us)) {
    st.passes++;
    if (due_us == 0) {                  // work is ready: no sleep
        st.by_due_now++;
        awake();
        return;
    }
    uint64_t until = clock() + LOOP_SLEEP_MAX_US;
    bool for_due = due_us < until;
    if (for_due)
        until = due_us;
    bool waited = false;
    for (;;) {
        // A wake between this check and the wait has already set the event register with its
        // __sev(), so the wait returns at once and the bits are checked again.
        if (__atomic_load_n(&wake.bits, __ATOMIC_RELAXED)) {
            st.by_wake++;
            break;
        }
        if (clock() >= until) {
            if (for_due)
                st.by_due++;
            else
                st.by_cap++;
            break;
        }
        st.waits++;
        waited = true;
        wait(until);
    }
    if (waited)
        st.awake_run = 0;
    else
        awake();
}

const loopwake_stats_t *loop_stats(void) {
    return &st;
}

void loop_stats_reset(void) {
    memset(&st, 0, sizeof(st));
}
