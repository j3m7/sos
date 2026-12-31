// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Several scripts at once, with a program beside them. Each script has a part of the same variables (SPANS), as Lua and Python
// do: the parts overlap and differ in where they start and in how long they are. All have the double coprocessor, and each
// script has an arena. Each must find its own values after every turn of another's, and zeros when it starts, whoever was there
// before and however that one ended. The runner, the turns, the switch and the fault handler are the board's.

#include <string.h>

#include "core/core1.h"
#include "core/core1_box.h"
#include "core/core1_box_chip.h"
#include "core/core1_places.h"
#include "core/core1_tick.h"
#include "core/core1_user.h"
#include "core/fault.h"
#include "core/mpu.h"
#include "hardware/structs/m33.h"
#include "hardware/structs/mpu.h"
#include "hardware/sync.h"
#include "machine.h"

#define NUM(p) ((uint32_t)(uintptr_t)(p))
#define A32 __attribute__((aligned(32)))
#define SCRIPTS (CORE1_PLACES - 1u)      // the last place has a program
#define VARS 32u                        // words: four of a region's lines

static A32 uint32_t runner[CORE1_PLACES_STACK / 4];
// Below the variables, as in the PSRAM of a Pico Plus 2 W: above them, a stack pointer there is under its limit.
static A32 uint32_t __attribute__((section(".data.stacks"))) stack[SCRIPTS][128];
static A32 uint32_t other_stack[64], other_data[8];      // the program's: its rounds, wrong values, and whether it found zeros
static A32 volatile uint32_t arena[SCRIPTS][16];
static A32 volatile uint32_t vars[VARS];
static A32 volatile uint32_t dcp[8];    // the coprocessor's six words: this machine has none
static struct A32 {
    volatile uint32_t rounds, bad, not_zero, done;
    uint32_t from, words;               // which of the variables it has
} data[SCRIPTS];
static const struct { uint32_t from, words; } SPANS[] = {{0, 16}, {8, 24}};     // the second line is in both
static core1_user_t user[SCRIPTS];
static uint32_t kept[SCRIPTS][VARS + CORE1_DOUBLES_WORDS], other_kept[CORE1_DOUBLES_WORDS];
static volatile uint32_t clock_us;
static uint32_t step = 300;             // instructions from one SysTick to the next, 50 of them a microsecond
static int failed, checks;
static uint32_t doing;

static void check_at(bool ok, const char *what, uint32_t n, int line) {
    checks++;
    if (!ok && failed++ < 20)
        say("FAILED: run %lu, %lu (line %d): %s\n", (unsigned long)doing, (unsigned long)n, line, what);
}
#define CHECK(c, n) check_at((c), #c, (uint32_t)(n), __LINE__)

core1_task_t core1_task;
core1_pulse_t core1_pulse;
void loop_wake(uint32_t classes) { (void)classes; }
void meter_core1_is(meter_id_t line) { (void)line; }
bool box_sau_ok(uint32_t *sau) { (void)sau; return true; }
uint64_t time_us_64(void) {
    static uint32_t last;
    uint32_t at = clock_us + (step - 1 - (REG(0xe000e018) & 0xffffff)) / 50;
    return last = at > last ? at : last;
}
static bool boxed;
void core1_mpu_box(const core1_regions_t *t) { mpu_load(t); boxed = true; }
void core1_mpu_own(void) { static const core1_regions_t none; mpu_load(&none); boxed = false; }
bool core1_mpu_boxed(void) { return boxed; }
void core1_tick_nothing(void) {}
static uint64_t alarm_at;
static void (*alarm_fn)(void);
void core1_tick_stop(void) { alarm_at = 0; }
void core1_tick_start(void (*fn)(void)) { alarm_at = 1; alarm_fn = fn; }
void core1_tick_at(uint64_t at, void (*fn)(void)) { alarm_at = at ? at : 1; alarm_fn = fn; }
void core1_sleep(uint64_t until) { (void)until; __wfe(); }

static uint32_t swaps;
void __wrap_box_doubles_out(uint32_t *to);
void __wrap_box_doubles_in(const uint32_t *from);
void __wrap_box_doubles_out(uint32_t *to) { swaps++; for (int i = 0; i < 6; i++) to[i] = dcp[i]; }
void __wrap_box_doubles_in(const uint32_t *from) { for (int i = 0; i < 6; i++) dcp[i] = from[i]; }

// --- scripts ------------------------------------------------------------------------------------------

static bool __attribute__((noinline)) mine(uint32_t me, uint32_t seed) {
    bool ok = true;
    for (uint32_t i = 0; i < data[me].words; i++)
        ok &= vars[data[me].from + i] == seed + i;
    for (uint32_t i = 0; i < 6; i++)
        ok &= dcp[i] == ~seed - i;
    for (uint32_t i = 0; i < 16; i++)
        ok &= arena[me][i] == (seed ^ i);
    return ok;
}
static void __attribute__((noinline)) begin(uint32_t me) {
    uint32_t any = 0;
    for (uint32_t i = 0; i < data[me].words; i++)
        any |= vars[data[me].from + i];
    for (uint32_t i = 0; i < 6; i++)
        any |= dcp[i];
    for (uint32_t i = 0; i < 16; i++)
        any |= arena[me][i];
    data[me].not_zero += any != 0;
}
static void __attribute__((noinline)) round_of(uint32_t me, uint32_t n) {
    uint32_t seed = (me + 1) << 24 | n << 8;
    for (uint32_t i = 0; i < data[me].words; i++)
        vars[data[me].from + i] = seed + i;
    for (uint32_t i = 0; i < 6; i++)
        dcp[i] = ~seed - i;
    for (uint32_t i = 0; i < 16; i++)
        arena[me][i] = seed ^ i;
    for (int look = 0; look < 6; look++) {
        data[me].bad += !mine(me, seed);
        if (look == 2)
            core1_user_now();
        if (look == 4 && n % 8 == me)
            core1_user_sleep(core1_user_now() + 40);
    }
    data[me].rounds = data[me].rounds + 1;
}
static void s_watches(void *arg) {
    uint32_t me = NUM(arg);
    begin(me);
    for (uint32_t n = 0; n < 60; n++)
        round_of(me, n);
    data[me].done = 1;
}
static void s_faults(void *arg) { begin(NUM(arg)); round_of(NUM(arg), 1); round_of(NUM(arg), 2); *(volatile uint32_t *)NUM(user) = 1; }
// Its stack pointer among the variables: what an interrupt stores there goes out and comes back with them. No
// floating point: the frame has to fit.
static uint32_t __attribute__((naked, noinline)) elsewhere(void *top) {
    (void)top;
    __asm volatile("push {r4-r7, lr}\n mov r4, sp\n mov sp, r0\n movw r5, #0x5a5a\n mov r6, r5\n mov r7, r5\n mov r12, r5\n"
                   "movs r0, #0\n mov r1, #6000\n"
                   "1: cmp r6, r5\n it ne\n orrne r0, #1\n cmp r7, r5\n it ne\n orrne r0, #1\n cmp r12, r5\n it ne\n orrne r0, #1\n"
                   "subs r1, #1\n bne 1b\n"
                   "mov sp, r4\n pop {r4-r7, pc}\n");
}
static volatile uint32_t came_back;
static void s_elsewhere(void *arg) {
    begin(NUM(arg));
    data[NUM(arg)].bad += elsewhere((void *)NUM(vars + data[NUM(arg)].from + data[NUM(arg)].words)) != 0;
    data[NUM(arg)].done = 2;
}
static void s_ends(void *arg) { begin(NUM(arg)); round_of(NUM(arg), 3); }
static void s_goes_on(void *arg) { begin(NUM(arg)); for (uint32_t n = 0;; n++) round_of(NUM(arg), n & 0xffff); }

// The program has the coprocessor and no variables of the scripts'.
static void p_computes(volatile uint32_t *d) {
    uint32_t any = 0;
    for (uint32_t i = 0; i < 6; i++)
        any |= dcp[i];
    d[2] = any ? 2 : 1;
    for (uint32_t n = 1;; n++) {
        for (uint32_t i = 0; i < 6; i++)
            dcp[i] = n << 8 | i;
        for (int look = 0; look < 4; look++)
            for (uint32_t i = 0; i < 6; i++)
                d[1] += dcp[i] != (n << 8 | i);
        d[0] = n;
    }
}
static box_regs_t other_regs;
static void other_entry(core1_place_t *p) {
    while (!p->mark)
        if (core1_place_go(p, &other_regs) == BOX_FAULT)
            CHECK(!"the program faulted", 0);
}

// --- core 0 -------------------------------------------------------------------------------------------

static core1_mem_t mem[SCRIPTS];
static uint32_t started[SCRIPTS], turns_left, ticks, marked, ended_as[CORE1_USER_FAULTED + 8];
static bool leaving;

static void put(unsigned i, void (*fn)(void *)) {
    extern char __flash_binary_start[], __flash_binary_end[];
    core1_place_t *p = &core1_place[i];
    memset(kept[i], 0, sizeof kept[i]);
    // Two that watch differ; in the last place each kind of end comes with both.
    const unsigned which = (i < SCRIPTS - 1 ? i : started[i] / 4) % 2;
    data[i].from = SPANS[which].from;
    data[i].words = SPANS[which].words;
    const core1_span_t span = {NUM(vars + data[i].from), NUM(vars + data[i].from + data[i].words)};
    mem[i] = (core1_mem_t){.stack = (uint8_t *)stack[i], .stack_len = sizeof stack[i], .arena = (uint8_t *)NUM(arena[i]), .arena_len = sizeof arena[i]};
    user[i] = (core1_user_t){.entry = fn, .arg = (void *)(uintptr_t)i, .mem = &mem[i], .end = 99};
    p->table = (core1_regions_t){0};
    core1_regions_add(&p->table, (core1_span_t){NUM(__flash_binary_start), NUM(__flash_binary_end)}, CORE1_MAY_USER | CORE1_MAY_RUN);
    core1_regions_add(&p->table, (core1_span_t){NUM(stack[i]), NUM(stack[i]) + sizeof stack[i]}, CORE1_MAY_USER | CORE1_MAY_WRITE);
    core1_regions_add(&p->table, span, CORE1_MAY_USER | CORE1_MAY_WRITE);
    core1_regions_add(&p->table, (core1_span_t){NUM(dcp), NUM(dcp) + sizeof dcp}, CORE1_MAY_USER | CORE1_MAY_WRITE);
    core1_regions_add(&p->table, (core1_span_t){NUM(arena[i]), NUM(arena[i]) + sizeof arena[i]}, CORE1_MAY_USER | CORE1_MAY_WRITE);
    core1_regions_add(&p->table, (core1_span_t){NUM(&data[i]), NUM(&data[i]) + sizeof data[i]}, CORE1_MAY_USER | CORE1_MAY_WRITE);
    p->frames = (core1_span_t){NUM(stack[i]), NUM(stack[i]) + sizeof stack[i]};
    p->vars = span;
    p->kept = kept[i];
    p->doubles_kept = kept[i] + data[i].words;
    p->entry = core1_user_entry;
    p->arg = &user[i];
    p->stays = p->doubles = true;
    p->stop = p->mark = p->news = false;
    p->stack = NUM(runner) + i * CORE1_PLACE_STACK;
    p->state = CORE1_START;
    started[i]++;
    core1_place_put(p);
}
static void put_program(void) {
    extern char __flash_binary_start[], __flash_binary_end[];
    core1_place_t *p = &core1_place[SCRIPTS];
    uint32_t *f = other_stack + 64 - 8;
    memset(f, 0, 32);
    f[0] = NUM(other_data);
    f[6] = NUM(p_computes) & ~1u;
    f[7] = 1u << 24;
    other_regs = (box_regs_t){.psp = NUM(f), .psplim = NUM(other_stack), .exc_return = BOX_EXC_BASIC};
    p->table = (core1_regions_t){0};
    core1_regions_add(&p->table, (core1_span_t){NUM(__flash_binary_start), NUM(__flash_binary_end)}, CORE1_MAY_USER | CORE1_MAY_RUN);
    core1_regions_add(&p->table, (core1_span_t){NUM(other_stack), NUM(other_stack) + sizeof other_stack}, CORE1_MAY_USER | CORE1_MAY_WRITE);
    core1_regions_add(&p->table, (core1_span_t){NUM(other_data), NUM(other_data) + sizeof other_data}, CORE1_MAY_USER | CORE1_MAY_WRITE);
    core1_regions_add(&p->table, (core1_span_t){NUM(dcp), NUM(dcp) + sizeof dcp}, CORE1_MAY_USER | CORE1_MAY_WRITE);
    p->frames = (core1_span_t){NUM(other_stack), NUM(other_stack) + sizeof other_stack};
    p->kept = NULL;
    memset(other_kept, 0, sizeof other_kept);
    p->doubles_kept = other_kept;
    p->entry = other_entry;
    p->doubles = true;
    p->stays = p->stop = p->mark = p->news = false;
    p->stack = NUM(runner) + SCRIPTS * CORE1_PLACE_STACK;
    p->state = CORE1_START;
    core1_place_put(p);
}

// The last script's place has one after the other, which end in every way; the others watch.
void agent(void) {
    static void (*const KINDS[])(void *) = {s_faults, s_goes_on, s_ends, s_elsewhere};
    clock_us += step / 50;
    if (++ticks > 60000) {
        say("FAILED: run %lu: it never ends\n", (unsigned long)doing);
        for (unsigned i = 0; i <= SCRIPTS; i++)
            say("  place %u: state %d, out %d, idle %d, waiting %d, end %d, %lu rounds, started %lu\n", i, core1_place[i].state,
                core1_place_out(&core1_place[i]), core1_place[i].idle, core1_place[i].waiting, i < SCRIPTS ? (int)user[i].end : 0,
                i < SCRIPTS ? (unsigned long)data[i].rounds : 0ul, i < SCRIPTS ? (unsigned long)started[i] : 0ul);
        say("  %lu more to start, leaving %d, program at %lu\n", (unsigned long)turns_left, leaving, (unsigned long)other_data[0]);
        leave(6);
    }
    if (alarm_at && clock_us >= alarm_at) {
        alarm_at = clock_us + CORE1_TICK_US;
        alarm_fn();
    }
    core1_place_t *last = &core1_place[SCRIPTS - 1];
    if (core1_place_out(last)) {
        if (user[SCRIPTS - 1].end < 8)
            ended_as[user[SCRIPTS - 1].end]++;
        came_back += user[SCRIPTS - 1].entry == s_elsewhere && data[SCRIPTS - 1].done == 2;
        data[SCRIPTS - 1].done = 0;
        if (turns_left) {
            put(SCRIPTS - 1, KINDS[turns_left-- % 4]);
            marked = ticks + 8 + doing % 13;
            box_ring();
        }
    } else if (user[SCRIPTS - 1].entry == s_goes_on && ticks == marked) {
        last->mark = true;
        box_ring();
    }
    bool all = core1_place_out(last) && !turns_left;
    for (unsigned i = 0; i < SCRIPTS - 1; i++)
        all &= core1_place_out(&core1_place[i]);
    if (all && !leaving) {
        leaving = true;
        core1_place[SCRIPTS].mark = true;
        core1_places_leave(true);
        box_ring();
    }
}

int tests(void) {
    fault_boot();
    REG(0xe000ed20) = REG(0xe000ed20) | 0x80u << 24;
    box_ring_init();
    box_ring_listen();
    __asm volatile("msr msplim, %0" : : "r"(0x100));
    uint32_t rounds = 0;
    for (doing = 0; doing < 40; doing++) {
        step = 900 + doing * 7;         // where the turns end is another place in each run
        memset((void *)data, 0, sizeof data);
        memset((void *)vars, 0xa5, sizeof vars);        // whoever had core 1 before
        memset((void *)dcp, 0xa5, sizeof dcp);
        memset((void *)arena, 0xa5, sizeof arena);
        memset(other_data, 0, sizeof other_data);
        ticks = 0;
        leaving = false;
        turns_left = 16;
        core1_places_leave(false);
        for (unsigned i = 0; i < SCRIPTS - 1; i++)
            put(i, s_watches);
        put_program();
        user[SCRIPTS - 1].end = 99;
        REG(0xe000e014) = step - 1;
        REG(0xe000e018) = 0;
        REG(0xe000e010) = 7;
        core1_places_run(runner);
        REG(0xe000e010) = 0;
        for (unsigned i = 0; i < SCRIPTS; i++) {
            CHECK(!data[i].bad, i);
            CHECK(!data[i].not_zero, i);
            rounds += data[i].rounds;
        }
        for (unsigned i = 0; i < SCRIPTS - 1; i++)
            CHECK(data[i].done && user[i].end == CORE1_USER_FINE, i);
        CHECK(other_data[0] > 20, other_data[0]);          // (one round is six words written and 24 compared)
        CHECK(!other_data[1], other_data[1]);
        CHECK(other_data[2] == 1, other_data[2]);
    }
    CHECK(ended_as[CORE1_USER_FAULTED] >= 100, ended_as[CORE1_USER_FAULTED]);
    CHECK(ended_as[CORE1_USER_CUT] >= 100, ended_as[CORE1_USER_CUT]);
    CHECK(ended_as[CORE1_USER_FINE] >= 100, ended_as[CORE1_USER_FINE]);
    CHECK(swaps > 1000, swaps);
    CHECK(came_back == 160, came_back);
    say("%lu rounds, %lu times another one had the coprocessor; %d checks, %d failed\n", (unsigned long)rounds, (unsigned long)swaps, checks, failed);
    return failed;
}
