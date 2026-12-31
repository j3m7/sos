// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Two programs on one core, then as many as there are places (docs/design/two-programs.md §2, §3): the turns (src/core/core1_turns.c), the switch and the
// fault handler as the board has them. Core 0 is two timers: SysTick answers calls and moves the clock on, the other does
// one thing to one program, at any instruction: of either program's, of the runner's, of a switch between the two.

#include <string.h>

#include "core/core1.h"
#include "core/core1_mpu.h"
#include "core/core1_places.h"
#include "core/core1_tick.h"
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
#define NAKED __attribute__((naked, noinline, used)) static void
#define STACK_WORDS 256u
#define DATA_WORDS  64u

#define HAVE CORE1_SLOTS
static A32 uint32_t runner[3072];       // core 1's stack, for the limit of the loop's: the places bring theirs along
static A32 uint32_t stack[HAVE][STACK_WORDS], data[HAVE][DATA_WORDS];
static A32 uint32_t code[DATA_WORDS];   // place 0's programs have it as code, and the runner clears it for the next one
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
static volatile uint32_t clock_us;
static uint32_t naps;
void meter_core1_is(meter_id_t line) { (void)line; }
static bool fine;                       // time goes by with every instruction: 50 of them, a microsecond
uint64_t time_us_64(void) {
    static uint32_t last;
    if (!fine)
        return last = clock_us;
    uint32_t at = clock_us + (599 - (REG(0xe000e018) & 0xffffff)) / 50;
    return last = at > last ? at : last;    // SysTick has begun again, and agent() hasn't run yet
}
// The timer: agent() looks whether it is due.
static uint64_t alarm_at;               // 0: off
static uint32_t alarms;                 // how often it rang
static void (*alarm_fn)(void);
void core1_tick_nothing(void) {}
void core1_tick_stop(void) { alarm_at = 0; }
void core1_tick_start(void (*fn)(void)) { alarm_at = 1; alarm_fn = fn; }
void core1_tick_at(uint64_t at, void (*fn)(void)) { alarm_at = at ? at : 1; alarm_fn = fn; }
void core1_sleep(uint64_t until) { (void)until; naps++; __wfe(); }
// This machine has no double coprocessor and its access bits stay 0: what the switch asks for is kept here,
// and so is its state.
static uint32_t dcp[CORE1_DOUBLES_WORDS];
void __wrap_box_doubles_out(uint32_t *to);
void __wrap_box_doubles_in(const uint32_t *from);
void __wrap_box_doubles_out(uint32_t *to) { memcpy(to, dcp, sizeof dcp); }
void __wrap_box_doubles_in(const uint32_t *from) { memcpy(dcp, from, sizeof dcp); }
static bool doubles_open;
void __real_box_doubles(bool open);
void __wrap_box_doubles(bool open);
void __wrap_box_doubles(bool open) { doubles_open = open; __real_box_doubles(open); }
static const core1_regions_t *loaded;   // whose table the MPU has
static uint32_t contains;               // where the stack starts that the fault handler has the bounds of; 0: none
void __real_fault_contain(const void *st, size_t len, bool program, bool leaves, bool says);
void __wrap_fault_contain(const void *st, size_t len, bool program, bool leaves, bool says);
void __wrap_fault_contain(const void *st, size_t len, bool program, bool leaves, bool says) {
    contains = NUM(st);
    __real_fault_contain(st, len, program, leaves, says);
}
void core1_mpu_box(const core1_regions_t *t) { mpu_load(t); loaded = t; }
void core1_mpu_own(void) { static const core1_regions_t none; mpu_load(&none); loaded = NULL; }
bool core1_mpu_boxed(void) { return loaded != NULL; }

typedef enum { RUNS, EXITED, STOPPED, CUT, FAULTED } end_t;
static struct {
    box_regs_t regs;
    volatile end_t end;
    volatile bool asked, answered;
    uint32_t every;                     // its own code looks so often, in microseconds; 0: never
    uint32_t told, own_looks;           // its own code learnt of a stop; its other looks
    uint64_t last_look, longest;        // from one of these to the next
    uint64_t used;                      // what it had in all, once it is over
} job[HAVE];

// --- the memory a place brings along ------------------------------------------------------------------------

// Its record and its own code's stack. Once its slot is empty they belong to somebody else: this machine's memory protection
// controllers then shut them, for privileged code and interrupts too, and a single look at them is a bus fault.
#define SHUT_BLOCK 1024u
#define PATTERN 0x5a5aa5a5u
static __attribute__((aligned(SHUT_BLOCK))) struct {
    union {
        core1_place_t p;
        uint8_t block[SHUT_BLOCK];
    };
    uint32_t stack[CORE1_PLACE_STACK / 4];
} brought[HAVE];
#define PLACE(i) (brought[i].p)
_Static_assert(sizeof(core1_place_t) <= SHUT_BLOCK, "one block");
static volatile bool started[HAVE];     // ... and not given back
static bool owed[HAVE];                 // core 0 is to be woken once it is over
static core1_place_t *volatile *slot_of[HAVE];
static uint32_t most_stack, clean[HAVE];        // so many of its words have the pattern

static void shut(unsigned i, bool yes) {
    uint32_t masked;
    __asm volatile("mrs %0, primask\n cpsid i" : "=r"(masked));
    for (uint32_t at = NUM(&brought[i]); at < NUM(&brought[i + 1]); at += SHUT_BLOCK) {
        uint32_t off = at - 0x30000000u, mpc = 0x50083000u + off / 0x8000u * 0x1000u, n = off % 0x8000u / SHUT_BLOCK;
        REG(mpc) = (REG(mpc) & ~0x100u) | 0x10u;        // the index stays, and a refusal is a bus error
        REG(mpc + 0x18) = n / 32;
        uint32_t bit = 1u << n % 32, now = REG(mpc + 0x1c);
        REG(mpc + 0x1c) = yes ? now | bit : now & ~bit;
    }
    __dsb();
    __asm volatile("msr primask, %0" : : "r"(masked));
}

// Core 0, at any instruction: what is over is freed. True: place `i` was.
static bool free_one(unsigned i) {
    if (!started[i] || *slot_of[i] == &PLACE(i))
        return false;
    started[i] = false;
    CHECK(PLACE(i).state == CORE1_DONE && PLACE(i).waiting == CORE1_WAIT_NONE);
    CHECK(loaded != &PLACE(i).table && contains != PLACE(i).frames.start);
    job[i].used = PLACE(i).used;
    uint32_t n = 0;
    while (n < CORE1_PLACE_STACK / 4 && brought[i].stack[n] == PATTERN)
        n++;
    clean[i] = n;
    CHECK(n >= 64);                     // far from full
    if (CORE1_PLACE_STACK - 4 * n > most_stack)
        most_stack = CORE1_PLACE_STACK - 4 * n;
    shut(i, true);
    return true;
}
void loop_wake(uint32_t classes) {
    (void)classes;
    for (unsigned i = 0; i < HAVE; i++)
        if (owed[i] && *slot_of[i] != &PLACE(i))
            owed[i] = false;
}

// --- programs. r0: their data -------------------------------------------------------------------------

// Every register goes into the result, r0 to r3 and the flags too, and each changes all the time. Calls 2, now and then.
NAKED p_work(void) {
    __asm volatile(
        "mov r3, r0\n"
        "movs r4, #1\n movs r5, #2\n movs r6, #3\n movs r7, #4\n"
        "mov r8, #5\n mov r9, #6\n mov r10, #7\n mov r11, #8\n"
        "vmov.f32 s0, #1.0\n vmov.f32 s1, #2.0\n vmov.f32 s2, #3.0\n vmov.f32 s15, #0.5\n"
        "vmov.f32 s17, #1.5\n vmov.f32 s31, #2.5\n vmov.f32 s16, #0.25\n"
        "ldr r2, =0x00400000\n vmsr fpscr, r2\n"
        "mov r12, #200\n"
        "1: mov r1, r4\n mov r2, r5\n"
        "add r4, r4, r5\n eor r5, r5, r4, lsl #3\n"
        "adds r6, r6, r5\n adc r7, r7, r6, ror #5\n"
        "eor r7, r7, r2\n add r8, r8, r7\n"
        "eor r9, r9, r8, ror #7\n add r10, r10, r9\n"
        "eor r11, r11, r10, ror #9\n add r4, r4, r11\n"
        "add r6, r6, r1\n"
        "push {r4-r11}\n"
        "vadd.f32 s1, s1, s0\n vadd.f32 s17, s17, s1\n vsub.f32 s2, s17, s1\n"
        "vadd.f32 s31, s31, s2\n vadd.f32 s15, s15, s16\n"
        "pop {r4-r11}\n"
        "tst r12, #31\n bne 2f\n"
        "movs r0, #2\n svc #0\n add r4, r4, r0\n"
        "2: subs r12, r12, #1\n bne 1b\n"
        "stmia r3!, {r4-r11}\n vmrs r0, fpscr\n str r0, [r3], #4\n vstmia r3!, {s0-s31}\n"
        "movs r0, #1\n svc #0\n b .\n"
        ".ltorg\n");
}
#define RESULT 41u
NAKED p_loop(void) { __asm volatile("movs r1, #1\n str r1, [r0]\n b .\n"); }
NAKED p_counts(void) { __asm volatile("movs r1, #0\n 1: adds r1, #1\n str r1, [r0]\n b 1b\n"); }      // never calls
NAKED p_waits(void) { __asm volatile("movs r0, #4\n svc #0\n b .\n"); }     // for ever
NAKED p_sleeps(void) { __asm volatile("movs r0, #3\n svc #0\n movs r0, #1\n svc #0\n b .\n"); }
NAKED p_naps(void) { __asm volatile("mov r2, r0\n mov r4, #0\n 1: adds r4, #1\n str r4, [r2]\n movs r0, #5\n svc #0\n b 1b\n"); }   // 1 us, again and again
NAKED p_naps_long(void) { __asm volatile("mov r2, r0\n mov r4, #0\n 1: adds r4, #1\n str r4, [r2]\n movs r0, #6\n svc #0\n b 1b\n"); }     // 5 ms
#define WORK_6MS "ldr r3, =75000\n 2: subs r3, #1\n bne 2b\n"
NAKED p_bursts(void) { __asm volatile("mov r2, r0\n mov r4, #0\n 1: " WORK_6MS "adds r4, #1\n str r4, [r2]\n movs r0, #8\n svc #0\n b 1b\n .ltorg\n"); }      // 6 ms, then 50 us
NAKED p_bursts_far(void) { __asm volatile("mov r2, r0\n mov r4, #0\n 1: " WORK_6MS "adds r4, #1\n str r4, [r2]\n movs r0, #9\n svc #0\n b 1b\n .ltorg\n"); }  // ... 1 ms
NAKED p_pieces(void) { __asm volatile("mov r2, r0\n mov r4, #0\n 1: ldr r3, =37500\n 2: subs r3, #1\n bne 2b\n adds r4, #1\n str r4, [r2]\n movs r0, #8\n svc #0\n b 1b\n .ltorg\n"); }      // 3 ms, then 50 us
NAKED p_naps_4ms(void) { __asm volatile("mov r2, r0\n mov r4, #0\n 1: adds r4, #1\n str r4, [r2]\n movs r0, #10\n svc #0\n b 1b\n"); }
NAKED p_works_and_naps(void) {          // most of a turn's length, then a nap
    __asm volatile("mov r2, r0\n mov r4, #0\n 1: ldr r3, =100000\n 2: subs r3, #1\n bne 2b\n adds r4, #1\n str r4, [r2]\n movs r0, #5\n svc #0\n b 1b\n .ltorg\n");
}
NAKED p_long_then_naps(void) {          // 100 ms of work, then naps with 200 us of work between them: it is left in one
    __asm volatile("ldr r3, =2500000\n 2: subs r3, #1\n bne 2b\n"
                   "1: movs r0, #5\n svc #0\n ldr r3, =5000\n 2: subs r3, #1\n bne 2b\n b 1b\n .ltorg\n");
}
NAKED p_sleeps_then_counts(void) {      // nine sleeps of 20 ms, then work
    __asm volatile("mov r2, r0\n movs r4, #9\n 1: movs r0, #3\n svc #0\n subs r4, #1\n bne 1b\n 2: adds r4, #1\n str r4, [r2]\n b 2b\n");
}
NAKED p_chats(void) { __asm volatile("1: movs r0, #7\n svc #0\n b 1b\n"); } // calls that never wait
NAKED p_late_peek(void) { __asm volatile("ldr r3, =2500000\n 1: subs r3, #1\n bne 1b\n ldr r0, [r1]\n b .\n .ltorg\n"); }
NAKED p_peeks(void) { __asm volatile("ldr r0, [r1]\n b .\n"); }              // the other's data
NAKED p_peeks_late(void) { __asm volatile("ldr r2, [r1]\n movs r0, #11\n svc #0\n ldr r0, [r1]\n b .\n"); }  // may at first
NAKED p_exit(void) { __asm volatile("movs r0, #1\n svc #0\n b .\n"); }
NAKED p_work_short(void) { __asm volatile("ldr r2, =0x1234\n movs r3, #100\n 1: adds r2, #1\n subs r3, #1\n bne 1b\n str r2, [r0]\n movs r0, #1\n svc #0\n b .\n .ltorg\n"); }
NAKED p_deep(void) { __asm volatile("1: push {r0-r7}\n b 1b\n"); }

// --- the runner's side, as native/run_core1.c has it ----------------------------------------------------

static fault_info_t fault;
static uint32_t nap_gap[HAVE];  // the longest from the end of one nap to the end of the next
static uint64_t last_nap[HAVE];
static uint32_t late[HAVE];     // the longest that each had to wait after its nap was over

// The runner's own floating point registers are the place's: the compiler may keep something in them.
static void turn_away(core1_place_t *p, unsigned i, uint64_t until) {
    uint32_t low, high;
    __asm volatile("vmov s16, %0\n vmov s31, %0" : : "r"(0x3f800000u + i) : "s16", "s31");
    core1_place_wait(p, until);
    __asm volatile("vmov %0, s16\n vmov %1, s31" : "=r"(low), "=r"(high));
    CHECK(low == 0x3f800000u + i && high == low);
}

static end_t serve(core1_place_t *p, unsigned i) {
    for (;;) {
        if (p->stop && !p->stays)
            return STOPPED;
        if (p->stop && !p->stop_seen) { // one that stays goes on, and only knows of it
            p->stop_seen = true;
            job[i].told++;
        }
        box_back_t back = core1_place_go(p, &job[i].regs);
        CHECK(loaded == &p->table || back == BOX_LOOK);
        CHECK(back == BOX_LOOK || doubles_open == p->doubles);
        if (back == BOX_LOOK && !p->mark) {
            CHECK(p->stays && ((p->stop && !p->stop_seen) || time_us_64() >= p->look_at));
            if (time_us_64() >= p->look_at) {
                uint64_t now = time_us_64();
                if (job[i].own_looks++ && now - job[i].last_look > job[i].longest)
                    job[i].longest = now - job[i].last_look;
                job[i].last_look = now;
                p->look_at = now + job[i].every;
            }
            continue;
        }
        if (back == BOX_FAULT) {
            fault = fault_taken();
            return FAULTED;
        }
        if (back == BOX_LOOK)
            return CUT;
        uint32_t *f = (uint32_t *)(uintptr_t)job[i].regs.psp;
        CHECK(NUM(f) >= NUM(stack[i]) && NUM(f) + 32 <= NUM(stack[i]) + sizeof stack[i]);
        uint64_t until = time_us_64() + 20000;
        switch (f[0]) {
        case 1:
            return EXITED;
        case 11:                        // as after the loader's routine: one region less
            CHECK(p->table.n == 5);
            p->table.n--;
            core1_place_table(p);
            job[i].told++;
            break;
        case 2:
        case 4:
            job[i].answered = false;
            job[i].asked = true;
            p->waiting = CORE1_WAIT_CORE0;
            while (!(f[0] == 2 && job[i].answered) && !core1_place_leaves(p))
                turn_away(p, i, UINT64_MAX);
            p->waiting = CORE1_WAIT_NONE;
            f[0] = 0x55;
            break;
        case 5:
        case 6:
        case 8:
        case 9:
        case 10:
            until = time_us_64() + (f[0] == 5 ? 1 : f[0] == 6 ? 5000 : f[0] == 8 ? 50 : f[0] == 9 ? 1000 : 4100);
            // fall through
        case 3:
            p->waiting = CORE1_WAIT_SLEEP;
            while (time_us_64() < until && !core1_place_leaves(p))
                turn_away(p, i, until);
            p->waiting = CORE1_WAIT_NONE;
            if (f[0] >= 5 && f[0] != 7 && time_us_64() - until > late[i] && !core1_place_leaves(p))
                late[i] = (uint32_t)(time_us_64() - until);
            if (f[0] == 5 && last_nap[i] && time_us_64() - last_nap[i] > nap_gap[i])
                nap_gap[i] = (uint32_t)(time_us_64() - last_nap[i]);
            last_nap[i] = time_us_64();
            break;
        default:
            break;
        }
    }
}
static void entry(core1_place_t *p) {
    unsigned i = (unsigned)((NUM(p) - NUM(brought)) / sizeof brought[0]);
    CHECK(p->arg == &job[i]);
    if (!i)
        memset(code, 0, sizeof code);
    if (job[i].every)
        p->look_at = time_us_64() + job[i].every;
    job[i].end = serve(p, i);
}

// --- core 0 -------------------------------------------------------------------------------------------

typedef enum { NOTHING, RING, MARK, STOP } act_t;
static act_t act;
static unsigned act_on;                 // which place
static bool again;                      // place 0 gets a new program each time it is over
static uint32_t agains;
static uint32_t all_end_at;             // those that only compute are left then
static bool then_ends_other;            // once place 0 is over, place 1's program is left: it would go on for ever

static void put(unsigned i) {
    unsigned n = 0;
    while (n < CORE1_SLOTS && core1_slot[n])
        n++;
    CHECK(n < CORE1_SLOTS);
    slot_of[i] = &core1_slot[n];
    owed[i] = started[i] = true;
    CHECK(core1_place_put(&PLACE(i)) && core1_slot[n] == &PLACE(i));
}
static void start_later(unsigned i, void (*fn)(void), bool now) {
    core1_place_t *p = &PLACE(i);
    CHECK(!started[i]);
    shut(i, false);
    memset(p, 0xa5, sizeof *p);         // the memory's last owner
    for (unsigned w = clean[i]; w < CORE1_PLACE_STACK / 4; w++)
        brought[i].stack[w] = PATTERN;
    memset(&job[i], 0, sizeof job[i]);
    memset(stack[i], 0, sizeof stack[i]);
    memset(data[i], 0, sizeof data[i]);
    uint32_t *f = stack[i] + STACK_WORDS - 8;
    f[0] = NUM(data[i]);
    f[1] = NUM(data[(i + 1) % HAVE]);
    f[6] = NUM(fn) & ~1u;
    f[7] = 1u << 24;
    job[i].regs = (box_regs_t){.psp = NUM(f), .psplim = NUM(stack[i]), .exc_return = BOX_EXC_BASIC};
    extern char __flash_binary_start[], __flash_binary_end[];
    p->table = (core1_regions_t){0};
    core1_regions_add(&p->table, (core1_span_t){NUM(__flash_binary_start), NUM(__flash_binary_end)}, CORE1_MAY_USER | CORE1_MAY_RUN);
    core1_regions_add(&p->table, (core1_span_t){NUM(stack[i]), NUM(stack[i]) + sizeof stack[i]}, CORE1_MAY_USER | CORE1_MAY_WRITE);
    core1_regions_add(&p->table, (core1_span_t){NUM(data[i]), NUM(data[i]) + sizeof data[i]}, CORE1_MAY_USER | CORE1_MAY_WRITE);
    if (!i)
        core1_regions_add(&p->table, (core1_span_t){NUM(code), NUM(code) + sizeof code}, CORE1_MAY_USER | CORE1_MAY_RUN);
    p->frames = (core1_span_t){NUM(stack[i]), NUM(stack[i]) + sizeof stack[i]};
    p->kept = NULL;                     // core1_place_take()'s
    p->entry = entry;
    p->arg = &job[i];
    p->stack = NUM(brought[i].stack);
    p->line = 0;
    p->stop = p->mark = p->news = p->stays = p->doubles = false;
    p->state = CORE1_START;
    if (now)
        put(i);
}
static void start(unsigned i, void (*fn)(void)) { start_later(i, fn, true); }

// One whose own code sees to a stop, as a script's does.
static uint32_t doubles_of[CORE1_SLOTS][CORE1_DOUBLES_WORDS];
static void start_staying(unsigned i, void (*fn)(void), uint32_t every) {
    start_later(i, fn, false);
    PLACE(i).stays = PLACE(i).doubles = true;
    PLACE(i).doubles_kept = doubles_of[i];
    job[i].every = every;
    put(i);
}

static uint32_t right[RESULT], ticks;
static bool is_right(unsigned i) { return !memcmp(data[i], right, sizeof right); }

static uint32_t too_much, stood_still;  // looks at core1_place_used() that can't be right
static uint64_t used_before, begun;     // with one program alone: what it had at the last look
static bool looks, alone;
static volatile bool looks_later;       // place 0 is the timer's to free first; with `to_come` all are
static uint32_t to_come;                // so many more are started, each where one is over
static uint32_t look_every = 600;       // instructions, from one look of core 0's to the next (`fine` counts on this)

// Core 0 looks. (Here it does so in an interrupt of core 1's, and may come in the middle of a change: then it is told
// what was before the turn, so only with one program, which has a single turn, is it to grow with every look.)
static void look_at_the_time(void) {
    uint64_t a = started[0] ? core1_place_used(&PLACE(0)) : job[0].used, b = started[1] ? core1_place_used(&PLACE(1)) : job[1].used;
    too_much += a + b > time_us_64() - begun;
    if (alone && started[0] && PLACE(0).state == CORE1_RUNNING) {
        stood_still += ticks > 5 && ticks < 900 && a <= used_before;      // from its start until before it is left
        used_before = a;
    }
}

static void agent_does(void);
void agent(void) {                       // core 0 is one: the timer's part of it waits
    __asm volatile("cpsid i");
    agent_does();
    // A look in the middle of a change tries again some times, and may take longer than from one tick to the next: that
    // one is left out, or core 1 would never get on.
    REG(0xe000ed04) = 1u << 25;
    __asm volatile("cpsie i");
}
static void agent_does(void) {
    clock_us += fine ? 12 : 3000;
    if (looks)                          // (it takes them a third of their instructions)
        look_at_the_time();
    if (++ticks > 40000) {                  // twice what the longest needs (every slot in use)
        say("FAILED: %s, %lu %lu: it never ends\n", doing, (unsigned long)doing_n, (unsigned long)doing_m);
        leave(6);
    }
    if (alarm_at && clock_us >= alarm_at) {
        alarm_at = clock_us + CORE1_TICK_US;
        alarms++;
        alarm_fn();
    }
    if (all_end_at && ticks == all_end_at) {
        all_end_at = 0;
        for (unsigned i = 0; i < HAVE; i++)
            if (started[i])
                PLACE(i).mark = true;
        box_ring();
    }
    unsigned running = 0;
    for (unsigned i = 0; i < HAVE; i++) {
        if (!started[i] && !again)
            continue;
        if (!looks_later || (i && !to_come))
            free_one(i);
        if (job[i].asked && started[i]) {
            job[i].asked = false;
            job[i].answered = true;
            PLACE(i).news = true;     // core1_place_news()
            box_ring();
        }
        if (again && i == 0 && !started[0]) {
            CHECK(job[0].end == EXITED && is_right(0));
            agains++;
            ticks = 0;                  // the limit is for each
            again = agains < 200;
            if (again)
                start(0, p_work);
        }
        running += started[i];
    }
    if (then_ends_other && !again && !started[0] && started[1]) {
        then_ends_other = false;
        PLACE(1).mark = true;
        if (started[2])
            PLACE(2).mark = true;
        box_ring();
    }
    if (!running && !again)
        core1_places_leave(true);
}
static void (*at_the_timer)(void);      // the test's own, first
static void core0(void) {
    REG(TIMER1) = 0;
    REG(TIMER1 + 12) = 1;
    __dsb();
    if (at_the_timer)
        at_the_timer();
    if (act == MARK && started[act_on])
        PLACE(act_on).mark = true;
    if (act == STOP && started[act_on])
        PLACE(act_on).stop = PLACE(act_on).news = true;     // core1_place_stop()
    if (act != NOTHING)
        box_ring();
}
static void core0_in(uint32_t instructions, act_t what, unsigned who) {
    act = what;
    act_on = who;
    REG(TIMER1) = 0;
    REG(TIMER1 + 12) = 1;
    REG(TIMER1 + 8) = 0;
    REG(TIMER1 + 4) = instructions;
    REG(TIMER1) = 9;
}

// Both places' programs to their ends.
static void run(void) {
    uint32_t msp, lim, after, lim_after, control;
    core1_places_leave(false);
    for (unsigned i = 0; i < HAVE; i++)
        job[i].used = 0;
    ticks = 0;
    REG(0xe000e014) = look_every - 1;
    REG(0xe000e018) = 0;                // before the first look at the time: a count left from longer looks would make it stand still
    begun = time_us_64();
    used_before = 0;
    REG(0xe000e010) = 7;
    __asm volatile("mrs %0, msp" : "=r"(msp));
    __asm volatile("mrs %0, msplim" : "=r"(lim));
    // Core 1's stack is the one this test runs on, which lies above the small ones.
    core1_places_run(runner);
    __asm volatile("mrs %0, msp" : "=r"(after));
    __asm volatile("mrs %0, msplim" : "=r"(lim_after));
    __asm volatile("mrs %0, control" : "=r"(control));
    REG(0xe000e010) = 0;
    REG(TIMER1) = 0;
    CHECK(msp == after && lim == lim_after && !(control & 3) && !loaded);
    CHECK(!m33_hw->cfsr && !m33_hw->hfsr && !(m33_hw->shcsr & M33_SHCSR_SVCALLPENDED_BITS));
    for (unsigned i = 0; i < HAVE; i++)
        CHECK(!started[i] && !owed[i] && !core1_slot[i]);
}

// Until all are left, after so many of core 0's looks.
static void run_for(uint32_t looks) {
    all_end_at = looks;
    run();
}

// --- the tests ----------------------------------------------------------------------------------------

// One thing done to place `who` at each of many instructions, while place 1 works or waits.
static void at_any(const char *name, void (*fn)(void), act_t what, unsigned who, end_t want, uint32_t upto, uint32_t step) {
    doing = name;
    uint32_t early = 0;
    core1_turns = 0;
    for (doing_n = 1; doing_n < upto; doing_n += step) {
        start(0, fn);
        start(1, p_work);
        core0_in(doing_n, what, who);
        run();
        if (what == RING) {
            CHECK(job[0].end == want && is_right(0));
        } else {
            CHECK(job[0].end == want || job[0].end == EXITED);
            early += job[0].end == EXITED;
        }
        CHECK(job[1].end == EXITED && is_right(1));
    }
    say("  %s: %lu turns, %lu times over before it\n", name, (unsigned long)core1_turns, (unsigned long)early);
    CHECK(core1_turns > upto / step);
}

// As many as there are places. The ones that compute share evenly, and one whose wait is over is behind each of them by
// CORE1_LEAST_US at most, wherever it stands among them.
static void more_than_two(void) {
    fine = true;
    for (doing_n = 2; doing_n <= CORE1_PLACES; doing_n++) {
        doing = "that many compute";
        for (unsigned i = 0; i < doing_n; i++)
            start(i, p_counts);
        run_for(6000);
        uint32_t least = UINT32_MAX, most = 0;
        for (unsigned i = 0; i < doing_n; i++) {
            CHECK(job[i].end == CUT);
            least = data[i][0] < least ? data[i][0] : least;
            most = data[i][0] > most ? data[i][0] : most;
        }
        say("  %lu that compute: %lu to %lu rounds\n", (unsigned long)doing_n, (unsigned long)least, (unsigned long)most);
        CHECK(least > most / 2);
        doing = "one naps, the others compute";
        for (doing_m = 0; doing_m < doing_n; doing_m++) {
            late[doing_m] = 0;
            for (unsigned i = 0; i < doing_n; i++)
                start(i, i == doing_m ? p_naps : p_counts);
            run_for(4500);      // 54 ms: a turn for each, and more
            CHECK(data[doing_m][0] > 50 && late[doing_m] < (doing_n - 1) * (CORE1_LEAST_US + 50));
            for (unsigned i = 0; i < doing_n; i++)
                CHECK(data[i][0]);
        }
    }
    // Some wake now and then or work in bursts, in any place: each of the ones that compute has its part all the same.
    static const struct { const char *name; void (*fn[2])(void); } mixes[] = {
        {"5 ms naps", {p_naps_long, NULL}}, {"1 us naps", {p_naps, NULL}}, {"work, 1 us naps", {p_works_and_naps, p_naps}},
        {"two with 1 us naps", {p_naps, p_naps}},
        {"6 ms bursts, 4 ms naps", {p_bursts, p_naps_4ms}}, {"6 ms bursts 1 ms apart, 4 ms naps", {p_bursts_far, p_naps_4ms}},
    };
    for (unsigned m = 0; m < sizeof mixes / sizeof *mixes; m++) {
        unsigned some = mixes[m].fn[1] ? 2 : 1;
        doing = mixes[m].name;
        for (doing_n = m < 3 ? some + 2 : some + 1; doing_n <= CORE1_PLACES; doing_n++) {
            for (doing_m = 0; doing_m < doing_n; doing_m++) {
                memset(late, 0, sizeof late);
                for (unsigned i = 0; i < doing_n; i++) {
                    unsigned k = (i + doing_n - doing_m) % doing_n;
                    start(i, k < some ? mixes[m].fn[k] : p_counts);
                }
                run_for(10000);         // 120 ms
                uint32_t least = UINT32_MAX, most = 0, naps = late[(doing_m + some - 1) % doing_n];
                for (unsigned i = 0; i < doing_n; i++) {
                    if ((i + doing_n - doing_m) % doing_n < some)
                        continue;
                    uint32_t us = (uint32_t)job[i].used;
                    least = us < least ? us : least;
                    most = us > most ? us : most;
                }
                say("  %s, %lu %lu: %lu to %lu us, the one that naps %lu us late\n", doing, (unsigned long)doing_n, (unsigned long)doing_m, (unsigned long)least, (unsigned long)most, (unsigned long)naps);
                CHECK(most - least < 2 * CORE1_TURN_US);            // however long they run
                CHECK(least > 120000 / doing_n - 3 * CORE1_TURN_US / 2);
                CHECK(naps < (some + 1) * (CORE1_LEAST_US + 50) && data[(doing_m + some - 1) % doing_n][0] > 20);
            }
        }
    }
    // One that waits for a moment after each short piece of work, as a decoder does for core 0: it has its part, and no more.
    doing = "3 ms pieces, 50 us apart";
    for (doing_n = 2; doing_n <= CORE1_PLACES; doing_n++)
        for (doing_m = 0; doing_m < doing_n; doing_m++) {
            for (unsigned i = 0; i < doing_n; i++)
                start(i, i == doing_m ? p_pieces : p_counts);
            run_for(15000);             // 180 ms
            uint32_t least = UINT32_MAX, its = (uint32_t)job[doing_m].used, part = 180000 / doing_n;
            for (unsigned i = 0; i < doing_n; i++)
                if (i != doing_m && job[i].used < least)
                    least = (uint32_t)job[i].used;
            say("  %s, %lu %lu: %lu us, the others %lu at least\n", doing, (unsigned long)doing_n, (unsigned long)doing_m, (unsigned long)its, (unsigned long)least);
            CHECK(least > part - 3 * CORE1_TURN_US / 2 && its > part - 3 * CORE1_TURN_US / 2);
        }
    fine = false;

    static const struct { const char *name; void (*fn)(void); act_t what; end_t want; } cases[] = {
        {"all work, a ring for nobody", p_work, RING, EXITED},  {"all work, one computes and is left", p_loop, MARK, CUT},
        {"all work, one waits and is left", p_waits, MARK, CUT}, {"all work, one waits and is stopped", p_waits, STOP, STOPPED},
    };
    for (unsigned c = 0; c < sizeof cases / sizeof *cases; c++) {
        doing = cases[c].name;
        for (doing_n = 1; doing_n < 12000; doing_n += 241) {
            unsigned who = doing_n % CORE1_PLACES;
            doing_m = who;
            for (unsigned i = 0; i < CORE1_PLACES; i++)
                start(i, i == who ? cases[c].fn : p_work);
            core0_in(doing_n, cases[c].what, who);
            run();
            for (unsigned i = 0; i < CORE1_PLACES; i++)
                CHECK(i == who && cases[c].what != RING ? job[i].end == cases[c].want : job[i].end == EXITED && is_right(i));
        }
    }
    doing_m = 0;
}

// A stop is news for one that stays: its own code learns of it once, at any instruction and in any wait, and it goes on.
static void one_that_stays(void) {
    static const struct { const char *name; void (*fn)(void); } cases[] = {
        {"one that stays computes", p_work}, {"one that stays waits", p_waits}, {"one that stays calls", p_chats},
        {"one that stays never calls", p_counts},
    };
    for (unsigned c = 0; c < sizeof cases / sizeof *cases; c++) {
        doing = cases[c].name;
        for (doing_m = 0; doing_m < 2; doing_m++) {     // alone, and beside one that works
            uint32_t told = 0;
            for (doing_n = 1; doing_n < 9000; doing_n += 61) {
                start_staying(0, cases[c].fn, 0);
                if (doing_m)
                    start(1, p_work);
                core0_in(doing_n, STOP, 0);
                all_end_at = c ? 150 : 0;               // those would go on for ever; the other is over long before
                run();
                told += job[0].told;
                CHECK(job[0].told == 1 || (!c && !job[0].told));
                CHECK(c ? job[0].end == CUT : job[0].end == EXITED && is_right(0));
                CHECK(!doing_m || (job[1].end == EXITED && is_right(1)));
                if (doing_n == 1)
                    say("  %s, %lu beside it: ended %d and %d\n", doing, (unsigned long)doing_m, job[0].end, job[1].end);
            }
            CHECK(told > 50);
        }
    }
    // Asked to stop and waiting still, it takes no turns from the others.
    doing = "one that stays was stopped and waits";
    doing_n = doing_m = 0;
    fine = true;
    start(0, p_counts);
    run_for(4000);
    uint32_t alone = data[0][0];
    start(0, p_counts);
    start_staying(1, p_waits, 0);
    core0_in(200000, STOP, 1);
    run_for(4000);
    say("  %s: %lu of %lu rounds beside it\n", doing, (unsigned long)data[0][0], (unsigned long)alone);
    CHECK(job[1].told == 1 && job[1].end == CUT && data[0][0] > alone / 20 * 18);
    // Its own code has core 1 back when it asked for it, alone and beside others; none is late by more than their turns.
    for (doing_n = 0; doing_n < 3; doing_n++) {
        doing = "its own looks";
        start_staying(0, p_counts, 2000);
        for (unsigned i = 1; i <= doing_n; i++)
            start(i, p_counts);
        run_for(6000);                  // 72 ms
        say("  %s beside %lu: %lu, at most %lu us apart\n", doing, (unsigned long)doing_n, (unsigned long)job[0].own_looks, (unsigned long)job[0].longest);
        CHECK(job[0].own_looks > 30 / (doing_n + 1) && job[0].longest < 2000 + 200 + doing_n * 3 * CORE1_TURN_US / 2);
        for (unsigned i = 0; i <= doing_n; i++)
            CHECK(job[i].end == CUT && data[i][0] > 1000);
    }
    fine = false;
    doing_n = 0;
    // While it waits for core 0 alone, the timer that was on for its turn rings once more, and is off then.
    doing = "the timer in a long wait";
    alarms = 0;
    start_staying(0, p_waits, 20000);
    run_for(1000);                      // 3 s
    say("  %s: rang %lu times\n", doing, (unsigned long)alarms);
    CHECK(job[0].end == CUT && alarms > 0 && alarms < 4);
}

// --- slots: a place's memory is somebody else's as soon as it is out ------------------------------------------

static void (*next_fn)(void);           // what place 0 gets at that very instruction; NULL: nothing
static bool then_marked;                // ... and it is left again before it has begun
static bool freed_there;
static void frees(void) {
    looks_later = false;
    box_ring();                         // for nobody, or for the one that starts
    if (!free_one(0))
        return;
    freed_there = true;
    if (next_fn) {
        start_later(0, next_fn, false);
        PLACE(0).mark = then_marked;
        put(0);
        __sev();
    }
}

typedef struct {
    const char *name;
    void (*fn)(void);
    bool mark, stop;
    end_t want;
} ends_t;
static void end_once(const ends_t *e, void (*other)(void)) {
    start_later(0, e->fn, false);
    PLACE(0).mark = e->mark;
    PLACE(0).stop = e->stop;
    put(0);
    if (other)
        start(1, other);
    look_every = 600;
    if (other == p_loop) {              // one computes and one wakes: the loop looks whose turn was the last
        start(2, p_naps);
        look_every = 2400;              // each look is 3 ms: with fewer instructions a turn is over before it did anything
    }
    then_ends_other = other == p_waits || other == p_loop;
    freed_there = false;
    looks_later = true;                 // nobody frees it before the timer rings
    at_the_timer = frees;
    core0_in(doing_n, NOTHING, 0);
    run();
    at_the_timer = NULL;
    then_ends_other = looks_later = false;
    look_every = 600;
    if (next_fn && freed_there)
        CHECK(then_marked ? job[0].end == CUT : job[0].end == EXITED && data[0][0] == 0x1234 + 100);
    else
        CHECK(job[0].end == e->want);
    CHECK(!other || job[1].end == (other == p_exit ? EXITED : CUT));
}

// Core 0 rings, and frees it if it is over, at every instruction from well before its end until long after it.
#define BEFORE 400u
#define AFTER  300u
static void an_end(const ends_t *e, unsigned variants) {
    static void (*const beside[])(void) = {NULL, p_exit, p_waits, p_loop};
    doing = e->name;
    for (doing_m = 0; doing_m < 4 * variants; doing_m++) {
        void (*other)(void) = beside[doing_m % 4];
        next_fn = doing_m / 4 ? p_work_short : NULL;
        then_marked = doing_m / 4 == 2;
        freed_there = false;
        for (doing_n = 50; !freed_there && doing_n < 20000; doing_n += 50)
            end_once(e, other);
        CHECK(freed_there);
        uint32_t found = doing_n, freed = 0;
        for (doing_n = found > BEFORE ? found - BEFORE : 1; doing_n < found + AFTER; doing_n++) {
            end_once(e, other);
            freed += freed_there;
        }
        CHECK(freed > AFTER && freed < AFTER + 200);
        if (doing_m < 4)
            say("  %s, %lu: over after %lu instructions\n", doing, (unsigned long)doing_m, (unsigned long)(found + AFTER - freed));
    }
    next_fn = NULL;
    doing_m = 0;
}

static void comes_and_goes(void) {
    for (unsigned i = 0; i < HAVE; i++) {
        bool ran = started[i];
        free_one(i);
        if (started[i] || !ran)
            continue;
        CHECK(job[i].end == EXITED && is_right(i));
        if (to_come) {
            to_come--;
            ticks = 0;
            start(i, p_work);
            box_ring();
        }
    }
    looks_later = to_come != 0;         // the last ones are the usual look's
    if (to_come)
        core0_in(700 + to_come * 37 % 1000, NOTHING, 0);
}

static void slots(void) {
    static const ends_t ends[] = {
        {"an end", p_exit, false, false, EXITED},  {"a fault's end", p_deep, false, false, FAULTED},
        {"left before it began", p_loop, true, false, CUT}, {"stopped before it began", p_waits, false, true, STOPPED},
    };
    for (unsigned i = 0; i < sizeof ends / sizeof *ends; i++)
        an_end(&ends[i], i ? 2 : 3);

    // The other's end leaves the fault handler the bounds of the one that goes on: else core 1 stays in the handler.
    doing = "a fault after the other's end";
    start(0, p_late_peek);
    start(1, p_waits);
    core0_in(1000000, STOP, 1);
    run();
    CHECK(job[0].end == FAULTED && fault.program && fault.pc && job[1].end == STOPPED);

    doing = "every slot in use";
    look_every = 1800;                  // or core 0 has nearly all of the instructions, as it has more to look at
    for (unsigned i = 0; i < HAVE; i++)
        start(i, p_work);
    static core1_place_t one_more;
    CHECK(!core1_place_put(&one_more) && core1_place_out(&one_more));
    run();
    for (unsigned i = 0; i < HAVE; i++)
        CHECK(job[i].end == EXITED && is_right(i));

    look_every = 600;

    doing = "all compute, in every slot";
    fine = true;
    for (unsigned i = 0; i < HAVE; i++)
        start(i, p_counts);
    run_for(20000 - 100);
    uint64_t least = UINT64_MAX, most = 0;
    for (unsigned i = 0; i < HAVE; i++) {
        CHECK(job[i].end == CUT);
        least = job[i].used < least ? job[i].used : least;
        most = job[i].used > most ? job[i].used : most;
    }
    say("  %s: %lu to %lu us\n", doing, (unsigned long)least, (unsigned long)most);
    CHECK(most - least < 2 * CORE1_TURN_US && least > 10000);

    doing = "one naps, all other slots compute";
    for (doing_m = 0; doing_m < HAVE; doing_m++) {
        late[doing_m] = 0;
        for (unsigned i = 0; i < HAVE; i++)
            start(i, i == doing_m ? p_naps : p_counts);
        run_for(9000);
        CHECK(data[doing_m][0] > 50 && late[doing_m] < (HAVE - 1) * (CORE1_LEAST_US + 50));
        for (unsigned i = 0; i < HAVE; i++)
            CHECK(data[i][0]);
    }
    fine = false;
    doing_m = 0;

    doing = "300 come and go in every slot";
    to_come = 300;
    look_every = 6000;                  // or core 0 has most of the instructions
    looks_later = true;
    for (unsigned i = 0; i < HAVE; i++)
        start(i, p_work);
    at_the_timer = comes_and_goes;
    core0_in(700, NOTHING, 0);
    run();
    at_the_timer = NULL;
    looks_later = false;
    look_every = 600;
    CHECK(!to_come);
    for (unsigned i = 0; i < HAVE; i++)
        CHECK(job[i].end == EXITED && is_right(i));
}

#ifdef SEVERAL                          // run.sh makes four images of this file, which run at the same time
static const bool several = true;
#else
static const bool several = false;
#endif
#ifdef STAYS
static const bool stays = true;
#else
static const bool stays = false;
#endif
#ifdef SLOTS
static const bool only_slots = true;
#else
static const bool only_slots = false;
#endif

int tests(void) {
    for (unsigned i = 0; i < HAVE; i++)
        shut(i, true);
    fault_boot();
    REG(0xe000ed20) = REG(0xe000ed20) | 0x80u << 24;    // SysTick, as all interrupts
    irq_set_exclusive_handler(TIMER1_IRQ, core0);
    irq_set_enabled(TIMER1_IRQ, true);
    ((volatile uint8_t *)0xe000e400)[TIMER1_IRQ] = 0;   // core 0 waits for nobody
    box_ring_init();
    box_ring_listen();
    __asm volatile("msr msplim, %0" : : "r"(0x100));     // what core 1 has from its launch

    doing = "alone";
    for (unsigned i = 0; i < CORE1_PLACES; i++) {
        core1_turns = 0;
        start(i, p_work);
        run();
        CHECK(job[i].end == EXITED && core1_turns <= 1);
        if (!i)
            memcpy(right, data[0], sizeof right);
        CHECK(is_right(i) && right[0] && right[8] == 0x00400000);
    }
    if (several) {
        if (only_slots)
            slots();
        else if (stays)
            one_that_stays();
        else
            more_than_two();
        say("%d checks, %d failed\n", checks, failed);
        return failed;
    }
    doing = "two";
    core1_turns = 0;
    start(0, p_work);
    start(1, p_work);
    run();
    CHECK(is_right(0) && is_right(1) && core1_turns > 8);

    at_any("a ring for nobody", p_work, RING, 0, EXITED, 12000, 29);
    at_any("one is left", p_work, MARK, 0, CUT, 12000, 29);
    at_any("one that waits is left", p_waits, MARK, 0, CUT, 6000, 17);
    at_any("one that waits is stopped", p_waits, STOP, 0, STOPPED, 6000, 17);
    at_any("one that computes is left", p_loop, MARK, 0, CUT, 6000, 17);
    at_any("one that calls is left", p_chats, MARK, 0, CUT, 6000, 17);

    doing = "one that waits is stopped while the other computes";
    for (doing_n = 1; doing_n < 12000; doing_n += 47) {
        start(0, p_waits);
        start(1, p_loop);
        core0_in(doing_n, STOP, 0);
        then_ends_other = true;         // were it not for the ring, the first one would never have its turn
        run();
        CHECK(job[0].end == STOPPED && job[1].end == CUT);
    }

    // One that never calls: the other one's answers, its sleep's end and its turn come all the same.
    doing = "one that works beside one that computes";
    core1_turns = 0;
    fine = true;
    for (doing_n = 0; doing_n < 20; doing_n++) {
        start(0, p_work);
        start(1, p_counts);
        then_ends_other = true;
        run();
        CHECK(job[0].end == EXITED && is_right(0) && ticks < 1200);     // of 12 us: one whole turn, when the other began, and not one for each call
        CHECK(job[1].end == CUT && data[1][0]);
    }
    fine = false;
    doing = "one that sleeps beside one that computes";
    start(0, p_sleeps);
    start(1, p_counts);
    then_ends_other = true;
    run();
    CHECK(job[0].end == EXITED && ticks < 40 && job[1].end == CUT);     // about 20: with a tick each 600 instructions, the runner's own count
    say("  one that sleeps beside one that computes: %lu ticks\n", (unsigned long)ticks);
    doing = "two that compute";
    start(0, p_counts);
    start(1, p_counts);
    all_end_at = 400;
    core1_turns = 0;
    run();
    CHECK(job[0].end == CUT && job[1].end == CUT);
    say("  two that compute: %lu and %lu rounds, %lu turns\n", (unsigned long)data[0][0], (unsigned long)data[1][0], (unsigned long)core1_turns);
    CHECK(data[0][0] > data[1][0] / 2 && data[1][0] > data[0][0] / 2 && core1_turns > 60 && core1_turns < 140);

    // Many short waits, or short waits after long work: the other one has its part all the same.
    fine = true;
    for (int i = 0; i < 2; i++) {
        doing = i ? "one that works and naps" : "one that naps all the time";
        start(0, p_counts);
        run_for(12000);
        uint32_t alone = data[0][0];
        start(0, p_counts);
        start(1, i ? p_works_and_naps : p_naps);
        run_for(12000);
        say("  beside %s: %lu of %lu rounds, and %lu\n", doing, (unsigned long)data[0][0], (unsigned long)alone, (unsigned long)data[1][0]);
        CHECK(data[0][0] > alone / 20 * 8 && data[1][0] > 5);
    }
    // One worked for long while the other slept, and naps now: it doesn't pay for all of that. (Two turns at most, and
    // half of one if it was left just before a nap: then it counts as one that computes.)
    doing = "one that worked for long";
    last_nap[0] = nap_gap[0] = 0;
    start(0, p_long_then_naps);
    start(1, p_sleeps_then_counts);
    run_for(19000);
    say("  %s waits for %lu us at most\n", doing, (unsigned long)nap_gap[0]);
    CHECK(data[1][0] > 1000 && nap_gap[0] > CORE1_TURN_US && nap_gap[0] < 5 * CORE1_TURN_US / 2 + 1000);
    // One of two that compute was asked to stop, and isn't left yet: the other has its turns.
    doing = "one that computes is asked to stop";
    start(0, p_counts);
    start(1, p_counts);
    core0_in(2000000, STOP, 1);         // after some turns: both have begun
    run_for(6000);
    say("  beside %s: %lu rounds, and %lu\n", doing, (unsigned long)data[0][0], (unsigned long)data[1][0]);
    CHECK(data[1][0] > 1000 && data[0][0] > data[1][0] / 5 * 4);
    fine = false;

    doing = "faults";
    for (doing_n = 0; doing_n < 40; doing_n++) {
        start(0, doing_n & 1 ? p_peeks : p_deep);
        start(1, p_work);
        run();
        CHECK(job[0].end == FAULTED && fault.program && job[1].end == EXITED && is_right(1));
        CHECK(!(doing_n & 1) || fault.addr == NUM(data[1]));
    }

    doing = "a region taken away";      // alone, and beside one whose turns load a table between
    for (doing_n = 0; doing_n < 40; doing_n++) {
        start_later(0, p_peeks_late, false);
        core1_regions_add(&PLACE(0).table, (core1_span_t){NUM(data[1]), NUM(data[1]) + sizeof data[1]}, CORE1_MAY_USER);
        put(0);
        if (doing_n & 1)
            start(1, p_work);
        run();
        CHECK(job[0].told == 1 && job[0].end == FAULTED && fault.addr == NUM(data[1]));
        CHECK(!(doing_n & 1) || (job[1].end == EXITED && is_right(1)));
    }

    doing = "sleeps";
    doing_n = naps = 0;
    start(0, p_sleeps);
    start(1, p_sleeps);
    run();
    CHECK(job[0].end == EXITED && job[1].end == EXITED && naps > 2);

    doing = "200 programs beside one";
    again = true;
    agains = 0;
    start(0, p_work);
    start(1, p_chats);
    then_ends_other = true;
    run();
    CHECK(agains == 200 && job[1].end == CUT);

    doing = "200 programs beside one that waits";     // nothing else loads a table between two of them
    again = true;
    agains = 0;
    start(0, p_work);
    start(1, p_waits);
    then_ends_other = true;
    run();
    CHECK(agains == 200 && job[1].end == CUT);

    doing = "one that computes alone: its time";
    fine = looks = alone = true;
    start(0, p_counts);
    run_for(1000);
    alone = false;
    say("  alone: %lu us of %lu\n", (unsigned long)job[0].used, (unsigned long)(time_us_64() - begun));
    CHECK(!stood_still && used_before > 900 * 12);
    CHECK(job[0].used >= used_before && job[0].used <= time_us_64() - begun);

    doing = "one that computes and one that sleeps: their times";
    start(0, p_counts);
    start(1, p_waits);
    run_for(2000);
    say("  %lu us and %lu us of %lu\n", (unsigned long)job[0].used,
        (unsigned long)job[1].used, (unsigned long)(time_us_64() - begun));
    CHECK(job[0].used > 10 * job[1].used);
    CHECK(job[0].used > (time_us_64() - begun) / 2);
    start(0, p_works_and_naps);         // many turns, and what core 0 is told is never more than there was
    start(1, p_naps);
    run_for(4000);
    CHECK(!too_much);
    fine = looks = false;

    say("  a place's stack: %lu bytes at most\n", (unsigned long)most_stack);
    say("%d checks, %d failed\n", checks, failed);
    return failed;
}
