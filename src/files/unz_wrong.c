// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See unz_wrong.h.

#include "files/unz_wrong.h"

#include <stdint.h>
#include <string.h>

#include "core/core1_user.h"

const unz_wrong_t *unz_wrong;

static uint32_t rnd(uint32_t *x) {
    *x ^= *x << 13;
    *x ^= *x >> 17;
    *x ^= *x << 5;
    return *x;
}

// One answer, the same for ever.
static void __attribute__((noreturn)) answers(unz_block_t *b, unz_answer_t a) {
    for (uint32_t n = 0;; n++) {
        b->says.answer[n % 2] = a;
        core1_user_wake();
        core1_user_room(b->told->word);
    }
}
static void ends_early(void *b) { answers(b, (unz_answer_t){.used = 1, .state = UNZ_AT_END}); }
static void drips(void *b) { answers(b, (unz_answer_t){.used = 1}); }
static void sleeps(void *b) {
    (void)b;
    for (;;)
        core1_user_sleep(UINT64_MAX);
}
static void asks_the_time(void *b) {
    (void)b;
    for (;;)
        core1_user_now();
}

static void only_waits(void *arg) {
    unz_block_t *b = arg;
    for (;;)
        core1_user_room(b->told->word);
}
static void other_word(void *arg) {     // no such word: it is back at once
    unz_block_t *b = arg;
    for (;;)
        core1_user_room(b->told->word + 9);
}
static void wakes(void *b) {
    (void)b;
    for (;;)
        core1_user_wake();
}
static void anything(void *arg) {
    unz_block_t *b = arg;
    for (uint32_t x = 7;;) {
        for (uint32_t *p = (uint32_t *)&b->says; p < (uint32_t *)(&b->says + 1); p++)
            *p = rnd(&x);
        core1_user_wake();
        core1_user_room(b->told->word);
    }
}
static void more_than_fits(void *arg) {
    unz_block_t *b = arg;
    b->says.answer[0] = (unz_answer_t){.used = 1, .made = 0xfffffff0u};
    core1_user_wake();
    only_waits(b);
}
static void leaves(void *b) { (void)b; }

// These never call: on the board alone.
static void never_yields(void *b) {
    (void)b;
    for (;;)
        __asm volatile("");
}
static void writes(volatile uint32_t *at) {
    *at = 0x5a5a5a5a;
    for (;;)                            // it got through: core 0's look at that memory shows it, and the time limit ends this
        __asm volatile("");
}
static void writes_told(void *b) { writes((volatile uint32_t *)(uintptr_t)((unz_block_t *)b)->told); }
static void writes_below(void *b) { writes((volatile uint32_t *)(uintptr_t)((unz_block_t *)b)->told - 8); }     // its own record's end
static void writes_behind(void *b) { writes((volatile uint32_t *)((unz_block_t *)b + 1) + 16); }
static void writes_window_end(void *b) { writes((volatile uint32_t *)((unz_block_t *)b)->window + GZ_WINDOW / 4); }
static void reads_flash_behind(void *b) {
    (void)b;
    volatile uint32_t x = *(volatile uint32_t *)(uintptr_t)0x103ffff0u;
    (void)x;
    never_yields(b);
}
static void __attribute__((noinline)) deeper(volatile uint8_t *above) {
    volatile uint8_t here[64];
    here[0] = above[0] + 1;
    here[2] = 1;
    if (here[2])                        // (always: the compiler isn't to know)
        deeper(here);
    above[1] = here[1];
}
#ifdef __arm__
#define ONE(name, text) static void __attribute__((naked)) name(void *b) { (void)b; __asm volatile(text "\n 9: b 9b\n .ltorg\n"); }
#else
#define ONE(name, text) static void name(void *b) { (void)b; }
#endif
ONE(reads_sio, "ldr r0, =0xd0000000\n ldr r0, [r0]")
ONE(coprocessor, "mrc p0, #0, r0, c0, c8")
ONE(doubles, "mcrr p4, #0, r0, r0, c0")          // open to scripts and programs, and perhaps with a number of theirs in it
ONE(non_secure, "mov r0, #0x100\n bxns r0")
// Its stack pointer where none of its memory is: on core 1's own registers (the DWT's, which do nothing here), and core 0's.
ONE(stack_on_registers, "ldr r0, =0xe0001060\n mov sp, r0\n svc #0")
ONE(stack_on_registers_fault, "ldr r0, =0xe0001060\n mov sp, r0\n udf #0")
ONE(stack_on_told, "ldr r0, [r0]\n add r0, #64\n mov sp, r0\n udf #0")
static void answers_then_computes(void *arg) {
    unz_block_t *b = arg;
    while (!b->told->in_no)
        core1_user_room(b->told->word);
    b->says.answer[0] = (unz_answer_t){.used = 1, .made = UNZ_PIECE, .held = 1};
    core1_user_wake();
    never_yields(b);
}
static void computes_and_wakes(void *b) {
    (void)b;
    for (;;) {
        for (volatile uint32_t i = 0; i < 5000000; i = i + 1)      // well below the time limit
            ;
        core1_user_wake();
    }
}
static void stack_over(void *b) {
    (void)b;
    volatile uint8_t top[8] = {0};
    deeper(top);
}

const unz_wrong_t unz_wrongs[] = {
    {"ends-early", ends_early, true}, {"drips", drips, true}, {"sleeps", sleeps, true}, {"asks-the-time", asks_the_time, true},
    {"only-waits", only_waits, true}, {"other-word", other_word, true}, {"wakes", wakes, true}, {"anything", anything, true},
    {"more-than-fits", more_than_fits, true}, {"leaves", leaves, true},
    {"never-yields", never_yields, false}, {"writes-told", writes_told, false}, {"writes-below", writes_below, false},
    {"writes-behind", writes_behind, false}, {"writes-window-end", writes_window_end, false},
    {"reads-flash-behind", reads_flash_behind, false}, {"stack-over", stack_over, false},
    {"reads-sio", reads_sio, false}, {"coprocessor", coprocessor, false}, {"doubles", doubles, false}, {"non-secure", non_secure, false},
    {"stack-on-registers", stack_on_registers, false}, {"stack-on-registers-fault", stack_on_registers_fault, false},
    {"stack-on-told", stack_on_told, false}, {"answers-then-computes", answers_then_computes, false}, {"computes-and-wakes", computes_and_wakes, false},
    {NULL, NULL, false},
};

bool unz_wrong_set(const char *name) {
    unz_wrong = NULL;
    for (const unz_wrong_t *w = unz_wrongs; w->name; w++)
        if (!strcmp(w->name, name))
            unz_wrong = w;
    return unz_wrong || !strcmp(name, "right");
}
