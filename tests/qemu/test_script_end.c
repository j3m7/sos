// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A script in a place (docs/design/scripts-beside-programs.md §2): its runner (src/core/core1_user.c), the turns, the
// switch and the fault handler as the board has them, alone and beside a program that computes. Core 0 is two timers:
// SysTick moves the clock on, the other does one thing to the script at any instruction: of the script's, the runner's
// and the program's.

#include <string.h>

#include "core/core1.h"
#include "core/core1_box.h"
#include "core/core1_box_chip.h"
#include "core/core1_places.h"
#include "core/core1_tick.h"
#include "core/core1_user.h"
#include "core/fault.h"
#include "core/mpu.h"
#include "hardware/irq.h"
#include "hardware/structs/m33.h"
#include "hardware/structs/mpu.h"
#include "hardware/sync.h"
#include "machine.h"

#define TIMER1     0x50001000u          // CMSDK timer 1
#define TIMER1_IRQ 4u
#define NUM(p) ((uint32_t)(uintptr_t)(p))
#define A32 __attribute__((aligned(32)))
#ifndef BESIDE
#define BESIDE 0
#endif
#define STEP 300u                       // instructions from one SysTick to the next, 50 of them a microsecond

static A32 uint32_t runner[3072];       // core 1's stack: a small one for each place, and the loop's
static A32 uint32_t stack[512], other_stack[64], other_data[8];
static A32 uint8_t arena[256];
static struct A32 {
    volatile uint32_t result, ticks, tick_sum, entered, told, in_tick, nested;
    volatile float tick_float;
} data;                                 // the script's statics
static struct A32 {                     // what core 0 tells the script, which may only read it. Its size is whole regions' lines
    volatile uint32_t line_no, answer_no, taken_no;
    volatile bool leave_prompt, stop_word;
    bool slow_tick;                     // the first tick takes longer than it is to the next
} core0_told;
#define line_no core0_told.line_no
#define answer_no core0_told.answer_no
#define taken_no core0_told.taken_no
#define leave_prompt core0_told.leave_prompt
#define stop_word core0_told.stop_word
#define slow_tick core0_told.slow_tick
static volatile uint32_t clock_us;
static int failed, checks;
static const char *doing = "";
static uint32_t doing_n, doing_m;
static bool beside;                     // a program computes in the next place
static bool serves;                     // the task is a service

static void check_at(bool ok, const char *what, int line) {
    checks++;
    if (!ok && failed++ < 20)
        say("FAILED: %s, %lu %lu%s (line %d): %s\n", doing, (unsigned long)doing_n, (unsigned long)doing_m,
            beside ? " beside" : "", line, what);
}
#define CHECK(c) check_at((c), #c, __LINE__)

core1_task_t core1_task;
core1_pulse_t core1_pulse;
void loop_wake(uint32_t classes) { (void)classes; }
void meter_core1_is(meter_id_t line) { (void)line; }
bool box_sau_ok(uint32_t *sau) { (void)sau; return true; }
uint64_t time_us_64(void) {
    static uint32_t last;
    uint32_t at = clock_us + (STEP - 1 - (REG(0xe000e018) & 0xffffff)) / 50;
    return last = at > last ? at : last;
}
static const core1_regions_t *loaded;
void core1_mpu_box(const core1_regions_t *t) { mpu_load(t); loaded = t; }
void core1_mpu_own(void) { static const core1_regions_t none; mpu_load(&none); loaded = NULL; }
bool core1_mpu_boxed(void) { return loaded != NULL; }

// --- core 1's timer: agent() looks whether it is due ----------------------------------------------------

static uint64_t alarm_at;               // 0: off
static void (*alarm_fn)(void);
void core1_tick_nothing(void) {}
void core1_tick_stop(void) { alarm_at = 0; }
void core1_tick_start(void (*fn)(void)) { alarm_at = 1; alarm_fn = fn; }
void core1_tick_at(uint64_t at, void (*fn)(void)) { alarm_at = at ? at : 1; alarm_fn = fn; }
void core1_sleep(uint64_t until) { (void)until; __wfe(); }

// --- core 0 -------------------------------------------------------------------------------------------

static core1_user_t user;
static core1_place_t *const script = &core1_place[0], *const other = &core1_place[1];
static uint32_t ticks;
static bool script_over;
static uint32_t measured, stop_at, told_after;    // when it was asked to stop, and how long after that its own code knew

void agent(void) {
    clock_us += STEP / 50;
    if (stop_at && data.told) {
        told_after = clock_us - stop_at;
        measured++;
        stop_at = 0;
    }
    if (++ticks > 20000) {
        say("FAILED: %s, %lu %lu: it never ends\n", doing, (unsigned long)doing_n, (unsigned long)doing_m);
        say("  state %d end %lu waiting %d idle %d news %d stop %d seen %d look %lu now %lu; %lu ticks, %lu skipped, %lu calls, busy %d, told %lu; stop_word at %lx, data %lx, pc %lx\n",
            script->state, (unsigned long)user.end, script->waiting, script->idle, script->news, script->stop, script->stop_seen,
            (unsigned long)script->look_at, (unsigned long)clock_us, (unsigned long)user.stats.ticks, (unsigned long)user.stats.ticks_skipped,
            (unsigned long)user.stats.calls, user.busy, (unsigned long)data.told, (unsigned long)NUM(&stop_word), (unsigned long)NUM(&data), (unsigned long)((uint32_t *)(uintptr_t)user.regs.psp)[6]);
        leave(6);
    }
    if (alarm_at && clock_us >= alarm_at) {
        alarm_at = clock_us + CORE1_TICK_US;
        alarm_fn();
    }
    if (script->state != CORE1_DONE)
        return;
    static uint32_t had;                // what the program had counted when the script was over: it goes on from there
    if (!script_over)
        had = other_data[0];
    script_over = true;
    if (other->state == CORE1_RUNNING && other_data[0] == had)
        return;
    if (other->state == CORE1_RUNNING && !other->mark) {
        other->mark = true;             // it would go on for ever
        box_ring();
    } else if (other->state != CORE1_START && other->state != CORE1_RUNNING) {
        core1_places_leave(true);
    }
}

typedef enum { NOTHING, RING, MARK, STOP, ANSWER, LINE, QUIT } act_t;
static act_t act;
static void news(void) {                // core1_place_news(), and core 0 may ring where it needn't
    script->news = true;
    box_ring();
}
static void core0(void) {
    REG(TIMER1) = 0;
    REG(TIMER1 + 12) = 1;
    uint32_t mpu = mpu_hw->ctrl;        // core 0 has a table of its own: what it tells is read-only for this one
    mpu_hw->ctrl = 0;
    __dsb();
    switch (act) {
    case MARK: script->mark = true; box_ring(); break;
    case RING: box_ring(); break;
    case STOP: stop_at = data.entered ? clock_us : 0; stop_word = script->stop = true; news(); break;
    case ANSWER: answer_no = 7; taken_no = 1; news(); break;
    case LINE: line_no++; news(); break;
    case QUIT: leave_prompt = true; news(); break;
    case NOTHING: break;
    }
    __dsb();
    mpu_hw->ctrl = mpu;
    __dsb();
}
static void core0_off(void) {
    REG(TIMER1) = 0;
    REG(TIMER1 + 12) = 1;
    __dsb();
    REG(0xe000e280) = 1u << TIMER1_IRQ;
}
static void core0_in(uint32_t instructions, act_t what) {
    core0_off();
    act = what;
    REG(TIMER1 + 8) = 0;
    REG(TIMER1 + 4) = instructions;
}

// --- scripts ------------------------------------------------------------------------------------------

static void __attribute__((used)) ticked(void) {    // the script's own code, floating point and all
    if (data.in_tick)
        data.nested = 1;
    data.in_tick = 1;
    if (data.entered == 2)
        data.result = *(volatile uint32_t *)NUM(&user);
    if (slow_tick && !data.ticks)
        for (volatile uint32_t i = 0; i < 1500; i++)
            ;
    data.ticks = data.ticks + 1;
    data.tick_sum = data.tick_sum + data.ticks;
    data.tick_float = data.tick_float * 1.5f + 1.0f;
    if (stop_word)
        data.told = 1;
    data.in_tick = 0;
}
// Where it begins, what it interrupted lies right at its stack pointer: a script can write there.
static void __attribute__((naked)) tick_fn(void) {
    __asm volatile("ldr r0, =0x5eed5eed\n mov r1, r0\n mov r2, r0\n mov r3, r0\n"
                   "stmia sp, {r0-r3}\n str r0, [sp, #16]\n str r0, [sp, #20]\n str r0, [sp, #24]\n str r0, [sp, #28]\n"
                   "b ticked\n .ltorg\n");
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
static void s_longer(void *arg) { uint32_t n = 0; for (int i = 0; i < 8; i++) n += reckons(); data.result = n + NUM(arg); }
static void s_busy(void *arg) {
    (void)arg;
    data.entered = 1;
    for (;;)
        data.result = reckons();
}
static void s_faults(void *arg) { (void)arg; reckons(); data.result = *(volatile uint32_t *)NUM(&user); }
static void s_tick_faults(void *arg) { (void)arg; data.entered = 2; for (;;) data.result = data.result + 1; }
static void s_writes(void *arg) { (void)arg; reckons(); stop_word = false; }
static void s_peeks(void *arg) { (void)arg; reckons(); data.result = *(volatile uint32_t *)NUM(other_data); }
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
static void s_room_once(void *arg) { (void)arg; core1_user_room(0); data.result = taken_no; }
static void s_told(void *arg) { (void)arg; data.entered = 1; while (!data.told) data.result = data.result + 1; }  // never calls
static void s_sleep_ends(void *arg) { (void)arg; data.entered = 1; while (!stop_word) core1_user_sleep(UINT64_MAX); data.told = 1; }
static void s_room_ends(void *arg) { (void)arg; data.entered = 1; while (!stop_word) core1_user_room(0); data.told = 1; }
static void s_line(void *arg) { (void)arg; while (!line_no && !leave_prompt) core1_user_line(); data.result = line_no * 10 + leave_prompt; }
static void s_naps(void *arg) { (void)arg; uint64_t t = core1_user_now(); core1_user_sleep(t + 100); data.result = core1_user_now() - t >= 100; }

// As a decoder that works for core 0 (files/unz_apart.c): it waits for a word, does its piece and says that it is there.
static uint32_t works(void) {           // (without a call: a service may make only two)
    volatile float f = 1.0f;
    uint32_t n = 0x4321;
    for (uint32_t i = 0; i < 60; i++) {
        n = n * 33 + i;
        f = f + 0.5f;
    }
    return n + (uint32_t)f;
}
static void s_serves(void *arg) {
    (void)arg;
    data.entered = 1;
    core1_user_room(0);
    data.result = works() + taken_no;
    core1_user_wake();
}
static void s_serves_on(void *arg) {
    (void)arg;
    for (data.entered = 1;;) {
        data.result = works();
        core1_user_wake();
        core1_user_room(taken_no + 9);          // back at once
        core1_user_room(taken_no);
    }
}
static void s_works_on(void *arg) { (void)arg; for (data.entered = 1;; data.result = works()) core1_user_wake(); }
static void s_naps_as_a_service(void *arg) { (void)arg; core1_user_wake(); core1_user_sleep(UINT64_MAX); }

static uint32_t line_of(const core1_mem_t *m, bool *leave) { (void)m; *leave = leave_prompt; return line_no; }
static const volatile uint32_t *answer_of(const core1_mem_t *m) { (void)m; return &answer_no; }
static const volatile uint32_t *taken_of(const core1_mem_t *m) { (void)m; return &taken_no; }

// --- the program beside it: every register it can write -------------------------------------------------

static box_regs_t other_regs;
static void __attribute__((naked, noinline)) p_counts(void) {
    __asm volatile("movs r1, #0\n"
                   "1: adds r1, #1\n str r1, [r0]\n"
                   "mov r2, r1\n mov r3, r1\n mov r4, r1\n mov r5, r1\n mov r6, r1\n mov r7, r1\n mov r8, r1\n"
                   "mov r9, r1\n mov r10, r1\n mov r11, r1\n mov r12, r1\n vmov s0, r1\n vmov s1, r1\n vmov s15, r1\n"
                   "vmov s16, r1\n vmov s17, r1\n vmov s31, r1\n vmsr fpscr, r1\n b 1b\n");
}
static void other_entry(core1_place_t *p) {
    while (!p->mark)
        CHECK(core1_place_go(p, &other_regs) == BOX_LOOK);
}

static const core1_mem_t mem = {.stack = (uint8_t *)stack, .stack_len = sizeof stack, .arena = arena, .arena_len = sizeof arena};

static void table(core1_regions_t *t, const void *st, size_t st_len, const void *d, size_t d_len) {
    extern char __flash_binary_start[], __flash_binary_end[];
    *t = (core1_regions_t){0};
    core1_regions_add(t, (core1_span_t){NUM(__flash_binary_start), NUM(__flash_binary_end)}, CORE1_MAY_USER | CORE1_MAY_RUN);
    core1_regions_add(t, (core1_span_t){NUM(st), NUM(st) + st_len}, CORE1_MAY_USER | CORE1_MAY_WRITE);
    core1_regions_add(t, (core1_span_t){NUM(d), NUM(d) + ((d_len + 31) & ~31u)}, CORE1_MAY_USER | CORE1_MAY_WRITE);
}

// This machine has no double coprocessor.
static uint32_t dcp[CORE1_DOUBLES_WORDS];
void __wrap_box_doubles_out(uint32_t *to);
void __wrap_box_doubles_in(const uint32_t *from);
void __wrap_box_doubles_out(uint32_t *to) { memcpy(to, dcp, sizeof dcp); }
void __wrap_box_doubles_in(const uint32_t *from) { memcpy(dcp, from, sizeof dcp); }
static uint32_t doubles_of_script[CORE1_DOUBLES_WORDS];

static core1_user_end_t run(void (*entry)(void *), bool with_tick) {
    uint32_t before, after, lim, lim_after, control;
    memset((void *)&data, 0, sizeof data);
    memset(arena, 0xa5, sizeof arena);
    user = (core1_user_t){.entry = entry, .arg = (void *)5, .tick = with_tick ? tick_fn : NULL, .mem = &mem,
                          .line = line_of, .answered = answer_of, .taken = taken_of, .serves = serves, .end = 99};
    for (core1_place_t *p = script; p <= other; p++) {
        p->stop = p->mark = p->news = p->stays = p->doubles = false;
        p->state = CORE1_IDLE;
    }
    table(&script->table, stack, sizeof stack, &data, sizeof data);
    core1_regions_add(&script->table, (core1_span_t){NUM(arena), NUM(arena) + sizeof arena}, CORE1_MAY_USER | CORE1_MAY_WRITE);
    core1_regions_add(&script->table, (core1_span_t){NUM(&core0_told), NUM(&core0_told) + ((sizeof core0_told + 31) & ~31u)}, CORE1_MAY_USER);
    script->frames = (core1_span_t){NUM(stack), NUM(stack) + sizeof stack};
    script->entry = core1_user_entry;
    script->arg = &user;
    script->stays = script->doubles = true;
    script->doubles_kept = doubles_of_script;
    script->stack = NUM(runner);
    script->state = CORE1_START;
    core1_place_put(script);
    if (beside) {
        uint32_t *f = other_stack + 64 - 8;
        memset(f, 0, 32);
        f[0] = NUM(other_data);
        f[6] = NUM(p_counts) & ~1u;
        f[7] = 1u << 24;
        other_data[0] = 0;
        other_regs = (box_regs_t){.psp = NUM(f), .psplim = NUM(other_stack), .exc_return = BOX_EXC_BASIC};
        table(&other->table, other_stack, sizeof other_stack, other_data, sizeof other_data);
        other->frames = (core1_span_t){NUM(other_stack), NUM(other_stack) + sizeof other_stack};
        other->entry = other_entry;
        other->stack = NUM(runner) + CORE1_PLACE_STACK;
        other->state = CORE1_START;
        core1_place_put(other);
    }
    core1_places_leave(false);
    script_over = false;
    ticks = 0;
    REG(0xe000e014) = STEP - 1;
    REG(0xe000e018) = 0;
    REG(0xe000e010) = 7;
    __asm volatile("mrs %0, msp" : "=r"(before));
    __asm volatile("mrs %0, msplim" : "=r"(lim));
    if (act != NOTHING)
        REG(TIMER1) = 9;
    core1_places_run(runner);
    REG(0xe000e010) = 0;
    core0_off();
    __asm volatile("mrs %0, msp" : "=r"(after));
    __asm volatile("mrs %0, msplim" : "=r"(lim_after));
    __asm volatile("mrs %0, control" : "=r"(control));
    CHECK(before == after && lim == lim_after && !(control & 3) && !loaded);
    CHECK(script->state == CORE1_DONE && script->waiting == CORE1_WAIT_NONE);
    CHECK(!beside || (other->state == CORE1_DONE && other_data[0]));
    CHECK(!m33_hw->cfsr && !m33_hw->hfsr && !(m33_hw->shcsr & M33_SHCSR_SVCALLPENDED_BITS));
    act = NOTHING;
    stop_word = leave_prompt = false;
    line_no = 0;
    return (core1_user_end_t)user.end;
}
static uint32_t right, right_longer;
static bool ticks_right(void) { return !data.nested && data.tick_sum == data.ticks * (data.ticks + 1) / 2; }

static void good_runs(void) {
    CHECK(run(s_good, true) == CORE1_USER_FINE);
    CHECK(data.result == right && ticks_right());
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
    {"the program's data", s_peeks, CORE1_USER_FAULTED}, {"what core 0 tells", s_writes, CORE1_USER_FAULTED},
    {"a fault in a tick", s_tick_faults, CORE1_USER_FAULTED},
};

// Left at every 23rd instruction from the runner's start, `first` the first, and then at each of `after` once the script has
// begun.
static void cuts(const char *name, void (*fn)(void *), uint32_t first, uint32_t after) {
    uint32_t early = 0, inside = 0;
    doing = name;
    doing_m = 0;
    for (doing_n = first; inside < after && doing_n < 60000; doing_n += inside ? 1 : 23) {
        core0_in(doing_n, MARK);
        bool was = serves;
        CHECK(run(fn, !serves) == CORE1_USER_CUT);
        early += !data.entered;
        inside += data.entered;
        serves = false;
        good_runs();
        serves = was;
    }
    CHECK(early && inside == after);
    say("  %s%s: cut %lu times before it began, %lu in it\n", name, beside ? ", beside a program" : "", (unsigned long)early,
        (unsigned long)inside);
}

// One thing at any instruction, and the script comes to its own end with the right result.
static void comes(const char *name, void (*fn)(void *), act_t what, uint32_t result, uint32_t upto, uint32_t step) {
    doing = name;
    uint32_t most = 0, late = 0;
    measured = 0;
    for (doing_n = 1; doing_n < upto; doing_n += step)
        for (doing_m = 0; doing_m < 2; doing_m++) {     // with a tick and without
            answer_no = taken_no = 0;
            core0_in(doing_n, what);
            bool tick = !doing_m || what == STOP;
            CHECK(run(fn, tick) == CORE1_USER_FINE);
            CHECK(ticks_right() && (tick || !data.ticks));
            CHECK(what == STOP ? data.told == 1 : data.result == result);
            most = ticks > most ? ticks : most;
            if (told_after > late)
                late = told_after;
            stop_at = told_after = 0;
        }
    // A stop, an answer or a line is there within a turn of the program's, and not at the end of anything.
    CHECK(beside || (late < CORE1_USER_STOP_US && (what != STOP || measured > 100)));     // (the stop's tick comes after that)
    say("  %s%s: over after %lu us at most\n", name, beside ? ", beside a program" : "", (unsigned long)most * STEP / 50);
}

int tests(void) {
    fault_boot();
    REG(0xe000ed20) = REG(0xe000ed20) | 0x80u << 24;    // SysTick, as all interrupts
    irq_set_exclusive_handler(TIMER1_IRQ, core0);
    irq_set_enabled(TIMER1_IRQ, true);
    ((volatile uint8_t *)0xe000e400)[TIMER1_IRQ] = 0;   // core 0 waits for nobody
    box_ring_init();
    box_ring_listen();
    __asm volatile("msr msplim, %0" : : "r"(0x100));     // what core 1 has from its launch

    doing = "without a tick";
    CHECK(run(s_good, false) == CORE1_USER_FINE);
    right = data.result;
    CHECK(right > 5 && !data.ticks);
    CHECK(run(s_longer, false) == CORE1_USER_FINE);
    right_longer = data.result;
    CHECK(run(s_longer, true) == CORE1_USER_FINE);
    CHECK(data.ticks > 3 && ticks_right() && data.result == right_longer);
    size_t peak = core1_user_stack_peak(&mem);
    CHECK(peak > 32 && peak < sizeof stack / 2);
    {
        beside = BESIDE;                // run.sh makes two images of this file
        doing = "ends";
        for (doing_n = 0; doing_n < sizeof ENDS / sizeof *ENDS; doing_n++)
            for (doing_m = 0; doing_m < 150; doing_m += 5) {
                core0_in(300 + doing_m * 7, RING);
                CHECK(run(ENDS[doing_n].fn, true) == ENDS[doing_n].end);
                if (ENDS[doing_n].end == CORE1_USER_FAULTED)
                    CHECK(user.fault.program && user.fault.cfsr);
                good_runs();
            }
        comes("a ring that isn't for it", s_good, RING, right, 9000, 7);
        comes("a ring in a longer one", s_longer, RING, right_longer, 30000, 97);
        comes("a stop for one that computes", s_told, STOP, 0, 6000, 7);
        comes("a stop for one that sleeps", s_sleep_ends, STOP, 0, 6000, 7);
        comes("a stop for one that waits for room", s_room_ends, STOP, 0, 6000, 7);
        comes("an answer", s_answered, ANSWER, 71, 6000, 3);
        comes("room", s_room_once, ANSWER, 1, 6000, 7);
        slow_tick = true;
        comes("a tick that takes long", s_longer, RING, right_longer, 12000, 97);
        slow_tick = false;
        comes("a line", s_line, LINE, 10, 6000, 7);
        comes("the end of the prompt", s_line, QUIT, 1, 6000, 7);
        comes("a sleep of 100 us", s_naps, RING, 1, 9000, 31);
        cuts("a script that computes", s_busy, 1, BESIDE ? 300 : 850);       // over a tick
        cuts("one that sleeps", s_sleeps, 9, 150);
        cuts("one at its prompt", s_prompt, 17, 150);
        cuts("one that waits for an answer", s_asks, 5, 150);
        cuts("one that waits for room", s_room, 13, 150);
        serves = true;
        doing = "a service's calls";
        const uint32_t worked = works();
        core0_in(400, RING);
        CHECK(run(s_naps_as_a_service, false) == CORE1_USER_BAD_CALL && user.stats.wakes == 1);
        for (doing_n = 1; doing_n < 6000; doing_n += 3) {
            taken_no = 0;
            core0_in(doing_n, ANSWER);
            CHECK(run(s_serves, false) == CORE1_USER_LEFT);     // it isn't for a service to end
            CHECK(data.result == worked + 1 && user.stats.wakes == 1 && user.stats.calls == 3);
        }
        cuts("a service that waits", s_serves_on, 3, 150);
        cuts("a service at work", s_works_on, 7, 400);
        serves = false;
    }
    say("%d checks, %d failed\n", checks, failed);
    return failed;
}
