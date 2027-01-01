// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The main loop's sleep: see loopwake.h and docs/design/wake-on-event.md §3.2.
#include "core/loopwake.h"

#include <string.h>

#include "core/core1_statics.h"

// Set from any context on either core, taken once a pass by core 0. A plain static in main
// SRAM, where the global exclusive monitor makes the atomic OR safe across both cores. Alone
// in its 16-byte reservation granule (datasheet §2.1.6), so stores to its neighbours don't make
// the exclusives retry. A task without privilege has the runner set them (core/core1_wait.h).
#ifdef CORE1_HAS_PRIV
CORE1_PRIV
#else
CORE1_STATIC
#endif
static struct {
    uint32_t bits;
    uint32_t pad[3];
} wake __attribute__((aligned(16)));
static uint64_t due_us = UINT64_MAX;    // core 0 only: the main loop's pass
static uint64_t due_rest_us = UINT64_MAX;       // ... of it, what was asked for after loop_rest_follows()
static uint64_t due_before_us = UINT64_MAX;     // ... and that of the pass before
static uint32_t pass_bits;              // what this pass took
static uint64_t gap_at;                 // a WAKE_SSH_PRE wake ends no sleep before this
static loopwake_stats_t st;
// The passes, counted by loop_pass_begin(), and the last one that took each class's bit: what a
// job's wait compares with (loop_woken_since()).
static uint32_t pass_no;
static uint32_t class_pass[WAKE_CLASSES];

// loop_step_more()'s step: its start, the bits then, and the stepping session's own bit.
static uint64_t step_t0 = UINT64_MAX;
static uint32_t step_bits, step_own;
static bool (*typing_check[LOOP_TYPING_CHECKS])(uint32_t own);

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
    if (at_us < due_rest_us)
        due_rest_us = at_us;
}

void loop_due_now(void) {
    due_us = due_rest_us = 0;
}

uint64_t loop_due_at(void) {
    return due_us;
}

uint32_t loop_pass_begin(void) {
    // Taken before any poll runs: a wake from before this is found by the polls after it; one
    // during the pass leaves bits for loop_sleep() to see.
    uint32_t bits = __atomic_exchange_n(&wake.bits, 0, __ATOMIC_ACQUIRE);
    pass_no++;
    // A class quiet for 2^30 passes is pulled forward, one class a pass, so the comparison in
    // loop_woken_since() never wraps: the oldest stays 2^30 + WAKE_CLASSES passes behind, and a
    // wait from before that (none lasts so long) only ends early.
    unsigned q = pass_no % WAKE_CLASSES;
    if (pass_no - class_pass[q] > (1u << 30))
        class_pass[q] = pass_no - (1u << 30);
    for (unsigned i = 0; i < WAKE_CLASSES; i++)
        if (bits & (1u << i)) {
            st.wakes[i]++;
            class_pass[i] = pass_no;
        }
    pass_bits = bits;
    due_before_us = due_rest_us;
    due_us = due_rest_us = UINT64_MAX;
    return bits;
}

bool loop_woken_by(uint32_t classes) {
    return (pass_bits | __atomic_load_n(&wake.bits, __ATOMIC_RELAXED)) & classes;
}

bool loop_wanted(uint32_t own, uint64_t now_us) {
    return loop_woken_by(~own) || due_before_us <= now_us || due_us <= now_us;
}

void loop_rest_follows(void) {
    due_rest_us = UINT64_MAX;
}

void loop_take(uint32_t classes) {
    __atomic_fetch_and(&wake.bits, ~classes, __ATOMIC_ACQUIRE);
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
        uint32_t bits = __atomic_load_n(&wake.bits, __ATOMIC_RELAXED);
        uint64_t now = clock();
        if (bits & ~WAKE_STRANGERS) {
            st.by_wake++;
            break;
        }
        // Only strangers (SSH before login, the web server): not before the gap since its last pass.
        if (bits && now >= gap_at) {
            gap_at = now + LOOP_GAP_US;
            st.by_wake++;
            break;
        }
        if (now >= until) {
            if (for_due)
                st.by_due++;
            else
                st.by_cap++;
            break;
        }
        uint64_t to = until;
        if (bits && gap_at < to) {
            to = gap_at;
            st.gap_holds++;
        }
        st.waits++;
        waited = true;
        wait(to);
    }
    if (waited)
        st.awake_run = 0;
    else
        awake();
}

bool loop_step_more(uint64_t t0_us, uint64_t now_us, uint64_t budget_us, unsigned rounds) {
    uint32_t bits = __atomic_load_n(&wake.bits, __ATOMIC_RELAXED);
    if (t0_us != step_t0) {             // a new step: what came before it isn't this step's
        step_t0 = t0_us;
        step_bits = bits;
    }
    if (rounds == 0)
        return true;
    if (now_us - t0_us >= budget_us)
        return false;
    // Bits only gather during a pass (loop_pass_begin() clears them): the new ones came during
    // this step.
    uint32_t typed = bits & ~step_bits & (WAKE_CONSOLE | WAKE_SSH_IN_ALL) & ~step_own;
    for (unsigned i = 0; !typed && i < LOOP_TYPING_CHECKS; i++)
        typed = typing_check[i] && typing_check[i](step_own);
    if (typed) {
        st.gave_way++;
        return false;
    }
    return true;
}

void loop_step_own(uint32_t own) {
    step_own = own;
}

void loop_typing_check(unsigned which, bool (*typing)(uint32_t own)) {
    if (which < LOOP_TYPING_CHECKS)
        typing_check[which] = typing;
}

uint32_t loop_pass_now(void) {
    return pass_no;
}

bool loop_woken_since(uint32_t classes, uint32_t since) {
    classes &= (1u << WAKE_CLASSES) - 1;
    while (classes) {
        unsigned i = (unsigned)__builtin_ctz(classes);
        classes &= classes - 1;
        if ((int32_t)(class_pass[i] - since) > 0)
            return true;
    }
    return false;
}

const loopwake_stats_t *loop_stats(void) {
    return &st;
}

void loop_stats_reset(void) {
    memset(&st, 0, sizeof(st));
}
