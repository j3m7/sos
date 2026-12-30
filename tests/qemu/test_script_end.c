// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The same for a script: its runner (src/core/core1_user.c), the switch and the fault handler as the board has them.
// The tick is SysTick here, with core1_tick.c's handler, and core 0 a second timer, which rings: each comes at any
// instruction, of the script's, the runner's and the other's.

#include <string.h>

#include "core/core1.h"
#include "core/core1_box.h"
#include "core/core1_box_chip.h"
#include "core/core1_tick.h"
#include "core/core1_user.h"
#include "core/fault.h"
#include "core/mpu.h"
#include "hardware/irq.h"
#include "hardware/structs/m33.h"
#include "hardware/sync.h"
#include "machine.h"

#define TIMER1     0x50001000u          // CMSDK timer 1
#define TIMER1_IRQ 4u
#define NUM(p) ((uint32_t)(uintptr_t)(p))
#define A32 __attribute__((aligned(32)))

static A32 uint32_t stack[512], stack_priv[256];
static A32 uint8_t arena[256];
static A32 struct {
    volatile uint32_t result, ticks, tick_sum, entered;
    volatile float tick_float;
} data;                                 // the script's statics
static volatile uint32_t line_no, answer_no, taken_no, clock_us;
static int failed, checks;
static const char *doing = "";
static uint32_t doing_n, doing_m;

static void check_at(bool ok, const char *what, int line) {
    checks++;
    if (!ok && failed++ < 20)
        say("FAILED: %s, %lu %lu (line %d): %s\n", doing, (unsigned long)doing_n, (unsigned long)doing_m, line, what);
}
#define CHECK(c) check_at((c), #c, __LINE__)

core1_task_t core1_task;
core1_pulse_t core1_pulse;
void loop_wake(uint32_t classes) { (void)classes; }
bool core1_mpu_boxed(void) { return true; }
bool box_sau_ok(uint32_t *sau) { (void)sau; return true; }
uint64_t time_us_64(void) { return ++clock_us; }
// core1_user_plan.c's, tested on the host, are linked too.

// The double coprocessor isn't in this machine: the switch without it.
void __real_box_switch_init(bool doubles);
void __wrap_box_switch_init(bool doubles);
void __wrap_box_switch_init(bool doubles) { (void)doubles; __real_box_switch_init(false); }

// --- the tick -----------------------------------------------------------------------------------------

static uint32_t tick_every = 1000;
static bool tick_stopped = true;
uint32_t tick_c(uint32_t exc_return);
uint32_t __attribute__((used)) tick_c(uint32_t exc_return) {
    if (core1_user_ticks())
        return core1_user_tick(exc_return);
    CHECK(!"a tick for no script");
    return exc_return;
}
void __attribute__((naked)) agent(void) {
    __asm volatile("push {r4, lr}\n mov r0, lr\n bl tick_c\n pop {r4, lr}\n bx r0\n");
}
void core1_tick_nothing(void) {}
void core1_tick_start(void (*fn)(void)) {
    (void)fn;
    tick_stopped = false;
    REG(0xe000e014) = tick_every;
    REG(0xe000e018) = 0;
    REG(0xe000e010) = 7;
    REG(0xe000ed04) = 1u << 26;         // the first at once
    __dsb();
    __isb();
}
void core1_tick_stop(void) {
    REG(0xe000e010) = 0;
    REG(0xe000ed04) = 1u << 25;
    __dsb();
    __isb();
    tick_stopped = true;
}
void core1_sleep(uint64_t until_us) { (void)until_us; __wfe(); }

// --- core 0 -------------------------------------------------------------------------------------------

static bool core0_marks = true;         // the script is to be left; else the bell alone, which ends nothing
static bool core0_answers;              // ... after it has answered the script and taken of its output
static void core0(void) {
    REG(TIMER1) = 0;
    REG(TIMER1 + 12) = 1;
    __dsb();
    if (core0_answers)
        answer_no = 7, taken_no = 1;
    if (core0_marks)
        core1_user_leave();
    else
        box_ring();
}
static void core0_in(uint32_t instructions) {
    REG(TIMER1 + 8) = 0;
    REG(TIMER1 + 4) = instructions;
    REG(TIMER1) = 9;
}
static void core0_off(void) {
    REG(TIMER1) = 0;
    REG(TIMER1 + 12) = 1;
    __dsb();
    REG(0xe000e280) = 1u << TIMER1_IRQ;
}

// --- scripts ------------------------------------------------------------------------------------------

static void tick_fn(void) {             // the script's own code, floating point and all
    data.ticks = data.ticks + 1;
    data.tick_sum = data.tick_sum + data.ticks;
    data.tick_float = data.tick_float * 1.5f + 1.0f;
}
static uint32_t reckons(void) {
    volatile float f = 1.0f;
    uint32_t n = 0x1234;
    for (uint32_t i = 0; i < 60; i++) {
        n = n * 33 + i;
        f = f + 0.5f;
        if (i % 16 == 3)
            core1_user_now();
    }
    return n + (uint32_t)f;
}
static void s_good(void *arg) { data.result = reckons() + NUM(arg); }
static void s_busy(void *arg) {
    (void)arg;
    data.entered = 1;
    for (;;)
        data.result = reckons();
}
static void s_faults(void *arg) { (void)arg; reckons(); data.result = *(volatile uint32_t *)NUM(stack_priv); }
static void __attribute__((naked)) s_deep(void *arg) { (void)arg; __asm volatile("1: push {r0-r7}\n b 1b\n"); }
static void s_bad_call(void *arg) { (void)arg; __asm volatile("mov r12, #77\n svc #0" : : : "r12", "r0", "r1"); }
static void s_tick_back(void *arg) { (void)arg; __asm volatile("mov r12, %0\n svc #0" : : "r"(CORE1_USER_CALL_TICK_DONE) : "r12", "r0", "r1"); }
static void s_sleeps(void *arg) { (void)arg; data.entered = 1; for (;;) core1_user_sleep(UINT64_MAX); }
static void s_prompt(void *arg) { (void)arg; data.entered = 1; for (;;) core1_user_line(); }
static void s_asks(void *arg) { (void)arg; data.entered = 1; for (;;) core1_user_ask(7); }
static void s_room(void *arg) { (void)arg; data.entered = 1; for (;;) core1_user_room(0); }
static void s_answered(void *arg) {
    (void)arg;
    core1_user_wake();
    core1_user_ask(7);
    uint32_t got = answer_no;
    core1_user_room(0);
    data.result = got * 10 + taken_no;
}
static uint32_t line_of(const core1_mem_t *m, bool *leave) { (void)m; *leave = false; return line_no; }
static const volatile uint32_t *answer_of(const core1_mem_t *m) { (void)m; return &answer_no; }
static const volatile uint32_t *taken_of(const core1_mem_t *m) { (void)m; return &taken_no; }

// On the privileged part of core 1's stack, as core1.c's loop calls it.
static const core1_kind_t *run_k;
static const core1_mem_t mem = {.arena = arena, .arena_len = sizeof arena};
core1_user_end_t there(void);
core1_user_end_t __attribute__((used)) there(void) {
    return core1_user_run(run_k, (void *)5, (core1_span_t){NUM(stack), NUM(stack) + sizeof stack},
                          (core1_span_t){NUM(stack_priv), NUM(stack_priv) + sizeof stack_priv}, &mem);
}
static core1_user_end_t __attribute__((naked, noinline)) on_its_stack(uint32_t *top) {
    (void)top;
    __asm volatile("push {r4, lr}\n mov r4, sp\n mov sp, r0\n bl there\n mov sp, r4\n pop {r4, pc}\n");
}

#define LIMIT 0x100u
// core1_user_forget() comes before it, as core 0's start has it, and before core 0's timer is set.
static core1_user_end_t run(void (*entry)(void *), bool ticks) {
    const core1_kind_t k = {.name = "s", .entry = entry, .boxed = true, .user = true, .tick = ticks ? tick_fn : NULL,
                            .line = line_of, .answered = answer_of, .taken = taken_of};
    run_k = &k;
    uint32_t before, after, lim, control;
    memset((void *)&data, 0, sizeof data);
    memset(arena, 0xa5, sizeof arena);
    __asm volatile("mrs %0, msp" : "=r"(before));
    __asm volatile("msr msplim, %0" : : "r"(LIMIT));     // what core 1 has from its launch
    core1_user_end_t e = on_its_stack(stack_priv + 256);
    __asm volatile("mrs %0, msp" : "=r"(after));
    __asm volatile("mrs %0, msplim" : "=r"(lim));
    __asm volatile("mrs %0, control" : "=r"(control));
    CHECK(before == after && lim == LIMIT && !(control & 3));
    CHECK(!core1_user_ticks() && tick_stopped && !core1_user_in_line());
    CHECK(!m33_hw->cfsr && !m33_hw->hfsr && !(m33_hw->shcsr & M33_SHCSR_SVCALLPENDED_BITS));
    return e;
}
static uint32_t right;

static void good_runs(void) {
    core0_off();
    core1_user_forget();
    CHECK(run(s_good, true) == CORE1_USER_FINE);
    CHECK(data.result == right);
    CHECK(data.ticks > 0 && data.tick_sum == data.ticks * (data.ticks + 1) / 2);
    for (unsigned i = 0; i < sizeof arena; i++)
        if (arena[i])
            CHECK(!"the arena isn't cleared");
}

static const struct {
    const char *name;
    void (*fn)(void *);
    core1_user_end_t end;
} ENDS[] = {
    {"a fault", s_faults, CORE1_USER_FAULTED},        {"a full stack", s_deep, CORE1_USER_FAULTED},
    {"an unknown call", s_bad_call, CORE1_USER_BAD_CALL}, {"a tick's return", s_tick_back, CORE1_USER_BAD_CALL},
};

// Rung for at every 23rd instruction from the runner's start, `first` the first, and then at each of `after` once the
// script has begun.
static void cuts(const char *name, void (*fn)(void *), uint32_t first, uint32_t after) {
    uint32_t early = 0, inside = 0;
    doing = name;
    doing_m = 0;
    for (doing_n = first; inside < after && doing_n < 20000; doing_n += inside ? 1 : 23) {
        tick_every = 700 + doing_n % 61;        // nowhere in step with the ring
        core1_user_forget();
        core0_in(doing_n);
        CHECK(run(fn, true) == CORE1_USER_CUT);
        early += !data.entered;
        inside += data.entered;
        good_runs();
    }
    CHECK(early && inside == after);
    say("  %s: cut %lu times before it began, %lu in it\n", name, (unsigned long)early, (unsigned long)inside);
}

// Rung for, and not marked: at any instruction it goes on as it was, its ticks too.
static void looks(void) {
    doing = "a ring that isn't for it";
    doing_m = 0;
    core0_marks = false;
    for (doing_n = 1; doing_n < 9000; doing_n += 7) {
        tick_every = 700 + doing_n % 61;
        core1_user_forget();
        core0_in(doing_n);
        CHECK(run(s_good, true) == CORE1_USER_FINE);
        CHECK(data.result == right);
        CHECK(data.ticks > 0 && data.tick_sum == data.ticks * (data.ticks + 1) / 2);
        core0_off();
    }
    core0_marks = true;
}

// Core 0 answers at any instruction (0), or takes of the output (1): before the script asks, on the way into the wait and
// in it. The other of the two is there from the start.
static void answers(void) {
    doing = "an answer";
    core0_marks = false;
    core0_answers = true;
    for (uint32_t i = 2; i < 12000; i++) {
        doing_n = i / 2;
        doing_m = i % 2;
        tick_every = 700 + doing_n % 61;
        answer_no = doing_m ? 7 : 0;
        taken_no = !doing_m;
        core1_user_forget();
        core0_in(doing_n);
        CHECK(run(s_answered, true) == CORE1_USER_FINE);
        CHECK(data.result == 71);
        core0_off();
    }
    core0_marks = true;
    core0_answers = false;
    answer_no = taken_no = 0;
}

int tests(void) {
    extern char __flash_binary_start[], __flash_binary_end[];
    core1_regions_t t = {0};
    core1_regions_add(&t, (core1_span_t){NUM(__flash_binary_start), NUM(__flash_binary_end)}, CORE1_MAY_USER | CORE1_MAY_RUN);
    core1_regions_add(&t, (core1_span_t){NUM(stack), NUM(stack) + sizeof stack}, CORE1_MAY_USER | CORE1_MAY_WRITE);
    core1_regions_add(&t, (core1_span_t){NUM(&data), NUM(&data) + ((sizeof data + 31) & ~31u)}, CORE1_MAY_USER | CORE1_MAY_WRITE);
    core1_regions_add(&t, (core1_span_t){NUM(arena), NUM(arena) + sizeof arena}, CORE1_MAY_USER | CORE1_MAY_WRITE);
    mpu_load(&t);
    fault_boot();
    fault_contain(stack, sizeof stack, true, true);
    REG(0xe000ed20) = REG(0xe000ed20) | 0x80u << 24;    // the tick, as all interrupts
    irq_set_exclusive_handler(TIMER1_IRQ, core0);
    irq_set_enabled(TIMER1_IRQ, true);
    ((volatile uint8_t *)0xe000e400)[TIMER1_IRQ] = 0;   // core 0 waits for nobody
    box_ring_init();
    box_ring_listen();

    doing = "without a tick";
    core1_user_forget();
    CHECK(run(s_good, false) == CORE1_USER_FINE);
    right = data.result;
    CHECK(right > 5 && !data.ticks);
    doing = "ends";
    for (doing_n = 0; doing_n < 4; doing_n++)
        for (doing_m = 0; doing_m < 150; doing_m += 5) {
            tick_every = 700 + doing_m;
            core1_user_forget();
            CHECK(run(ENDS[doing_n].fn, true) == ENDS[doing_n].end);
            if (ENDS[doing_n].end == CORE1_USER_FAULTED)
                CHECK(fault_taken().program && fault_taken().cfsr);
            good_runs();
        }
    looks();
    cuts("a script that computes", s_busy, 1, 850);         // over a tick
    cuts("one that sleeps", s_sleeps, 9, 150);
    cuts("one at its prompt", s_prompt, 17, 150);
    cuts("one that waits for an answer", s_asks, 5, 150);
    cuts("one that waits for room", s_room, 13, 150);
    answers();
    say("%d checks, %d failed\n", checks, failed);
    return failed;
}
