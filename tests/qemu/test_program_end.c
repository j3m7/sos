// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// How a program ends and the next one starts, without a reset of the core (docs/design/program-end.md): the
// switch (src/core/core1_box.c) and the fault handler (src/core/fault.c) as the board has them, on QEMU's Cortex-M33.
// Core 0 is the SysTick interrupt here: it comes at any instruction, and rings.

#include <string.h>

#include "core/core1_box.h"
#include "core/core1_regions.h"
#include "core/fault.h"
#include "core/mpu.h"
#include "hardware/structs/m33.h"
#include "hardware/sync.h"
#include "machine.h"

#define A32   __attribute__((aligned(32)))
#define NAKED __attribute__((naked, noinline, used)) static void
#define NUM(p) ((uint32_t)(uintptr_t)(p))

static A32 uint32_t stack[256];         // the program's
static A32 uint32_t data[64];           // its data: what it found, and works with
static A32 volatile uint32_t secret[72] = {[64] = 0x5ec4e7};    // the program is given its middle
static box_regs_t regs, other;
static int failed, checks;
static const char *doing = "";
static uint32_t doing_n;

static void check_at(bool ok, const char *what, int line) {
    checks++;
    if (!ok && failed++ < 20)
        say("FAILED: %s, %lu (line %d): %s\n", doing, (unsigned long)doing_n, line, what);
}
#define CHECK(c) check_at((c), #c, __LINE__)

bool core1_mpu_boxed(void) { return true; }

// --- core 0 -------------------------------------------------------------------------------------------

static const box_regs_t *rings_for;     // NULL: SysTick does nothing
static const box_regs_t *volatile marked;       // the program to be left: the bell only says "look"
static uint32_t agent_runs;
static bool agent_floats;               // and leaves values in s0 to s15

void agent(void) {
    REG(0xe000e010) = 0;
    agent_runs++;
    if (agent_floats)
        __asm volatile("vmov s0, %0\n vmov s7, %0\n vmov s15, %0" : : "r"(0x5ec4e7) : "s0", "s7", "s15");
    if (rings_for) {
        marked = rings_for;
        box_ring();
    }
}
static void agent_in(uint32_t instructions, const box_regs_t *who) {
    rings_for = who;
    agent_runs = 0;
    REG(0xe000e014) = instructions;
    REG(0xe000e018) = 0;
    REG(0xe000e010) = 7;
}
static void agent_off(void) {
    REG(0xe000e010) = 0;
    REG(0xe000ed04) = 1u << 25;
    __dsb();
    __isb();
}

// --- the runner ---------------------------------------------------------------------------------------

typedef struct {
    uint32_t r4_r11[8], s[16], fpscr, msp, msplim, control, masks;
} mine_t;

static uint32_t go_rings __attribute__((used));
static uint32_t looks;                  // BOX_LOOK, and the program went on
// box_go() with the runner's registers all set, and looked at after it.
static box_back_t __attribute__((naked, noinline)) go_with(box_regs_t *r, mine_t *before, mine_t *after) {
    (void)r, (void)before, (void)after;
    __asm volatile(
        "push {r2, r4-r11, lr}\n"
        "vpush {s16-s31}\n"
        "add r3, r1, #32\n"
        "vldmia r3!, {s16-s31}\n"
        "ldr r3, [r3]\n"
        "vmsr fpscr, r3\n"
        "mrs r3, msp\n"
        "str r3, [r1, #100]\n"
        "ldmia r1, {r4-r11}\n"
        "ldr r1, =go_rings\n"
        "ldr r1, [r1]\n"
        "bl box_go\n"
        "ldr r2, [sp, #64]\n"
        "stmia r2!, {r4-r11}\n"
        "vstmia r2!, {s16-s31}\n"
        "vmrs r3, fpscr\n"
        "str r3, [r2], #4\n"
        "mrs r3, msp\n"
        "str r3, [r2], #4\n"
        "mrs r3, msplim\n"
        "str r3, [r2], #4\n"
        "mrs r3, control\n"
        "str r3, [r2], #4\n"
        "mrs r3, primask\n"
        "mrs r1, basepri\n"
        "orr r3, r1\n"
        "mrs r1, faultmask\n"
        "orr r3, r1\n"
        "str r3, [r2]\n"
        "movs r3, #0\n"
        "vmsr fpscr, r3\n"
        "vpop {s16-s31}\n"
        "pop {r2, r4-r11, pc}\n"
        ".ltorg\n");
}

static uint32_t msp_first;              // for the test of many

static box_back_t go_once(void) {
    static mine_t before, after;
    for (int i = 0; i < 8; i++)
        before.r4_r11[i] = 0x1000u + (uint32_t)i;
    for (int i = 0; i < 16; i++)
        before.s[i] = 0x3f800000u + (uint32_t)i;
    before.fpscr = 0x00c00000;          // a rounding of its own
    box_back_t back = go_with(&regs, &before, &after);
    CHECK(!memcmp(before.r4_r11, after.r4_r11, sizeof before.r4_r11));
    CHECK(!memcmp(before.s, after.s, sizeof before.s));
    CHECK(after.fpscr == before.fpscr);
    CHECK(after.msp == before.msp);
    CHECK(after.msplim == NUM(stack) + sizeof stack);   // what tests() set: above the program's
    CHECK(!(after.control & 3));
    CHECK(!after.masks);
    CHECK(!(m33_hw->shcsr & M33_SHCSR_SVCALLPENDED_BITS));
    CHECK(!m33_hw->cfsr && !m33_hw->hfsr);
    return back;
}
// BOX_LOOK: it is marked, and stands where it was found.
static box_back_t go(void) {
    for (;;) {
        go_rings = box_rings();
        if (marked == &regs)
            return BOX_LOOK;
        box_back_t back = go_once();
        if (back != BOX_LOOK)
            return back;
        looks++;
    }
}

static void start(void (*fn)(void), box_regs_t *r) {
    memset(r, 0, sizeof *r);
    memset(data, 0, sizeof data);
    memset(stack, 0, sizeof stack);
    uint32_t *f = stack + 256 - 8;
    f[0] = NUM(data);
    f[1] = NUM(secret + 64);
    f[6] = NUM(fn) & ~1u;
    f[7] = 1u << 24;
    for (int i = 0; i < 8; i++)
        r->r4_r11[i] = 0xa0u + (uint32_t)i;
    r->psp = NUM(f);
    r->psplim = NUM(stack);
    r->exc_return = BOX_EXC_BASIC;
}

// Until it ends. Its calls: 1 exits, others give their number + 1.
static box_back_t to_the_end(void) {
    for (int i = 0; i < 200; i++) {
        box_back_t back = go();
        if (back != BOX_CALL)
            return back;
        uint32_t *f = (uint32_t *)(uintptr_t)regs.psp;
        if (NUM(f) < NUM(stack) || NUM(f) + 32 > NUM(stack) + sizeof stack)
            return BOX_FAULT;           // as box_frame() refuses it (host tests)
        if (f[0] == 1)
            return BOX_CALL;
        f[0]++;
    }
    CHECK(!"it never ended");
    return BOX_CALL;
}

// --- programs. r0: their data, r1: the secret ---------------------------------------------------------

// Behaves: keeps r4 to r11 and the floating point registers over calls, and writes down what it found.
NAKED p_good(void) {
    __asm volatile(
        "mov r12, r0\n"
        "stmia r0!, {r4-r11}\n"         // [0..7]
        "vmrs r2, fpscr\n"
        "stmia r0!, {r2}\n"             // [8]
        "add.w r2, r12, #80\n"
        "vstmia r2, {s0-s31}\n"         // [20..51]
        "vmov.f32 s0, #1.5\n"
        "vmov.f32 s16, #2.0\n"
        "vmov.f32 s31, #3.0\n"
        "movs r0, #40\n"
        "svc #0\n"
        "str.w r0, [r12, #36]\n"        // [9] = 41
        "vadd.f32 s16, s16, s0\n"
        "vadd.f32 s31, s31, s16\n"
        "movs r0, #50\n"
        "svc #0\n"
        "str.w r0, [r12, #40]\n"        // [10] = 51
        "vstr s31, [r12, #44]\n"        // [11] = 6.5
        "add.w r0, r12, #48\n"
        "stmia r0!, {r4-r11}\n"         // [12..19]
        "movs r0, #1\n"
        "svc #0\n"
        "b .\n");
}
// Computes and calls, for ever.
NAKED p_busy(void) {
    __asm volatile(
        "mov r5, r0\n"
        "ldr r2, =0x00400000\n"
        "vmsr fpscr, r2\n"
        "1: movs r0, #7\n"
        "add r4, r0\n"
        "vmov s16, r4\n"
        "vadd.f32 s17, s16, s16\n"
        "str r4, [r5]\n"
        "push {r4-r7}\n"
        "pop {r4-r7}\n"
        "svc #0\n"
        "add r6, r0\n"
        "vmov r7, s17\n"
        "b 1b\n"
        ".ltorg\n");
}
// Uses no floating point until an interrupt has come and gone.
NAKED p_looks(void) {
    __asm volatile("mov r2, #400\n 1: subs r2, #1\n bne 1b\n vstmia r0, {s0-s15}\n movs r0, #1\n svc #0\n b .\n");
}
NAKED p_loop(void) { __asm volatile("b .\n"); }
NAKED p_exit(void) { __asm volatile("movs r0, #1\n svc #0\n b .\n"); }
// Faults, all with floating point in use and a rounding of their own.
#define FP "ldr r2, =0x00400000\n vmsr fpscr, r2\n vmov s0, r2\n vmov s15, r2\n vmov s16, r2\n vmov s31, r2\n"
NAKED p_reads(void) { __asm volatile(FP "ldr r0, [r1]\n b .\n .ltorg\n"); }
NAKED p_writes(void) { __asm volatile(FP "str r0, [r1]\n b .\n .ltorg\n"); }
NAKED p_runs_data(void) { __asm volatile(FP "orr r0, #1\n bx r0\n .ltorg\n"); }
NAKED p_undefined(void) { __asm volatile(FP "udf #1\n .ltorg\n"); }
NAKED p_deep(void) { __asm volatile(FP "1: push {r0-r7}\n b 1b\n .ltorg\n"); }
NAKED p_bus(void) { __asm volatile(FP "mvn r0, #0x1f000000\n ldr r0, [r0]\n b .\n .ltorg\n"); }
NAKED p_bad_return(void) { __asm volatile(FP "ldr r0, =0xfffffff1\n bx r0\n .ltorg\n"); }
NAKED p_nonsecure(void) { __asm volatile(FP "bxns r0\n .ltorg\n"); }
// Above its limit, in nothing of its own: the call's frame faults.
NAKED p_svc_outside(void) { __asm volatile("ldr r1, =_stack_top\n sub r1, #8192\n mov sp, r1\n movs r0, #1\n svc #0\n b .\n .ltorg\n"); }
NAKED p_svc_low(void) { __asm volatile("ldr r2, =stack\n add r2, #8\n mov sp, r2\n movs r0, #1\n svc #0\n b .\n .ltorg\n"); }
// A basic frame fits, the room for s0 to s15 doesn't.
NAKED p_svc_half(void) { __asm volatile(FP "ldr r2, =stack\n add r2, #64\n mov sp, r2\n movs r0, #1\n svc #0\n b .\n .ltorg\n"); }
NAKED p_waits_outside(void) { __asm volatile("ldr r1, =_stack_top\n sub r1, #8192\n mov sp, r1\n b .\n .ltorg\n"); }
// Its stack pointer where there is nothing of its own, and at once a fault of the instruction's own: the frame faults too.
#define OUTSIDE "ldr r3, =_stack_top\n sub r3, #8192\n mov sp, r3\n"
NAKED p_udf_outside(void) { __asm volatile(FP OUTSIDE "udf #1\n .ltorg\n"); }
NAKED p_load_outside(void) { __asm volatile(FP OUTSIDE "ldr r0, [r3]\n b .\n .ltorg\n"); }
// The same at places that are no memory, or the processor's own.
#define AT(name, sp_) \
    NAKED p_svc_##name(void) { __asm volatile("ldr r3, =" #sp_ "\n mov sp, r3\n movs r0, #1\n svc #0\n b .\n .ltorg\n"); } \
    NAKED p_udf_##name(void) { __asm volatile(FP "ldr r3, =" #sp_ "\n mov sp, r3\n udf #1\n .ltorg\n"); } \
    NAKED p_spin_##name(void) { __asm volatile("ldr r3, =" #sp_ "\n mov sp, r3\n b .\n .ltorg\n"); }
AT(scb, 0xe000ed00)
AT(scs, 0xe000e000)
AT(high, 0xf0000000)
AT(top, 0xfffffff8)
AT(zero, 0x8)
// The two instructions that save and load all of floating point for a call to Non-secure code.
NAKED p_vlstm_call(void) { __asm volatile(FP "sub sp, #136\n vlstm sp\n movs r0, #1\n svc #0\n b .\n .ltorg\n"); }
NAKED p_vlstm_loop(void) { __asm volatile("sub sp, #136\n 1: vmov s0, r0\n vlstm sp\n vlldm sp\n b 1b\n"); }
NAKED p_vlstm_outside(void) { __asm volatile(FP "vlstm r1\n b .\n .ltorg\n"); }
NAKED p_vlstm_odd(void) { __asm volatile(FP "adds r0, #4\n vlstm r0\n b .\n .ltorg\n"); }
NAKED p_vlldm_ones(void) {
    __asm volatile("vmov s0, r0\n mov r2, r0\n mvn r3, #0\n movs r4, #34\n 1: str r3, [r2], #4\n subs r4, #1\n bne 1b\n"
                   "vlldm r0\n movs r0, #1\n svc #0\n b .\n");
}
// To Non-secure code with a return address on the stack.
NAKED p_nonsecure_call(void) { __asm volatile(FP "blxns r0\n b .\n .ltorg\n"); }
NAKED p_nonsecure_at_once(void) { __asm volatile("bxns r0\n"); }
// A call that is one half of a condition, and the other half after it.
NAKED p_it(void) {
    __asm volatile("mov r5, r0\n 1: movs r0, #40\n cmp r5, r5\n itet eq\n svceq #0\n movne r0, #0\n streq r0, [r5, #36]\n"
                   "ldr r1, [r5]\n adds r1, #1\n str r1, [r5]\n cmp r1, #3\n bne 1b\n movs r0, #1\n svc #0\n b .\n");
}
NAKED p_it_loop(void) { __asm volatile("1: movs r0, #40\n cmp r0, r0\n itte eq\n svceq #0\n addeq r4, #1\n addne r4, #2\n b 1b\n"); }
NAKED p_many_at_once(void) { __asm volatile("sub sp, #32\n 1: mov r2, r0\n ldmia r2!, {r3-r11}\n stmia r2!, {r3-r11}\n ldmia sp, {r3-r10}\n b 1b\n"); }
NAKED p_events(void) { __asm volatile("1: sev\n wfe\n sev\n wfe\n b 1b\n"); }
NAKED p_masks(void) { __asm volatile("cpsid i\n cpsid f\n msr basepri, r0\n msr faultmask, r0\n b .\n"); }

static void good_runs(void) {           // and finds nothing of the last one's
    marked = NULL;
    start(p_good, &regs);
    CHECK(to_the_end() == BOX_CALL);
    for (uint32_t i = 0; i < 8; i++)
        CHECK(data[i] == 0xa0 + i && data[12 + i] == 0xa0 + i);
    CHECK(data[8] == 0);
    for (int i = 20; i < 52; i++)
        CHECK(!data[i]);
    CHECK(data[9] == 41 && data[10] == 51);
    CHECK(data[11] == 0x40d00000);
}

// --- the tests ----------------------------------------------------------------------------------------

#define MEM 0xffu
#define USE 0xffff0000u
#define ANY 0xffffffffu
static const struct {
    const char *name;
    void (*fn)(void);
    uint32_t bits;                      // of CFSR: one of them. 0: a fault of the Security extension
    bool where;                         // its pc is known
} FAULTS[] = {
    {"reads outside", p_reads, 0x82, true},      {"writes outside", p_writes, 0x82, true},
    {"runs its data", p_runs_data, 0x01, true},  {"undefined", p_undefined, 0x10000, true},
    {"a full stack", p_deep, USE | MEM, false},  {"a refused address", p_bus, 0xff00 | MEM, true},
    {"a made-up return", p_bad_return, USE | MEM, false}, {"to Non-secure", p_nonsecure, 0, false},
    {"a call, sp outside", p_svc_outside, MEM, false}, {"a call, sp at the limit", p_svc_low, USE | MEM, false},
    {"a call, half a frame", p_svc_half, USE | MEM, false},
    {"undefined, sp outside", p_udf_outside, ANY, false}, {"reads, sp outside", p_load_outside, ANY, false},
#define THREE(name, sp_) {"a call, sp " sp_, p_svc_##name, ANY, false}, {"undefined, sp " sp_, p_udf_##name, ANY, false}
    THREE(scb, "at the system's registers"), THREE(scs, "below them"), THREE(high, "above them"), THREE(top, "at the end"),
    THREE(zero, "at 8"),
    {"vlstm outside", p_vlstm_outside, MEM, false}, {"vlstm at an odd address", p_vlstm_odd, USE, false},
    {"a call to Non-secure", p_nonsecure_call, 0, false},
};
#define N_FAULTS (sizeof FAULTS / sizeof *FAULTS)

static void one_fault(uint32_t i) {
    marked = NULL;
    start(FAULTS[i].fn, &regs);
    CHECK(to_the_end() == BOX_FAULT);
    fault_info_t f = fault_taken();
    CHECK(f.program);
    CHECK(!f.sfsr == !!FAULTS[i].bits); // the Security extension's own, and not the last one's
    CHECK(!FAULTS[i].bits || (f.cfsr & FAULTS[i].bits));
    CHECK(!FAULTS[i].bits || !(f.cfsr & ~(FAULTS[i].bits | 0x80u)));   // and nothing of the last one's
    CHECK(!FAULTS[i].where || (f.pc && (i == 2 || (f.pc >= (NUM(FAULTS[i].fn) & ~1u) && f.pc < NUM(FAULTS[i].fn) + 40))));
    if (FAULTS[i].bits == 0x82)
        CHECK(f.addr == NUM(secret + 64));
    CHECK(secret[64] == 0x5ec4e7);
}

static void faults(void) {
    doing = "faults";
    for (doing_n = 0; doing_n < N_FAULTS * N_FAULTS; doing_n++) {       // each after each
        one_fault(doing_n / N_FAULTS);
        one_fault(doing_n % N_FAULTS);
        good_runs();
    }
}

// A ring at every instruction from before the entry on.
static void cuts(const char *name, void (*fn)(void), uint32_t upto, bool may_fault) {
    static uint32_t cut_n, fault_n, early_n, there_n;
    doing = name;
    cut_n = fault_n = early_n = there_n = 0;
    for (doing_n = 1; doing_n < upto; doing_n++) {
        marked = NULL;
        start(fn, &regs);
        agent_in(doing_n, &regs);
        box_back_t back = to_the_end();
        CHECK(back == BOX_LOOK || (may_fault && back == BOX_FAULT));
        cut_n += back == BOX_LOOK;
        fault_n += back == BOX_FAULT;
        early_n += back == BOX_LOOK && regs.psp == NUM(stack + 256 - 8) && !regs.runner_exc;
        there_n += back == BOX_LOOK && !(regs.exc_return & 0x40);       // from the Non-secure state, where
                                                        // no frame can be stored: that is a fault
        agent_off();
        if (back == BOX_LOOK)
            CHECK(go() == BOX_LOOK);     // and it isn't entered again
        good_runs();
    }
    say("  %s: %lu cut, %lu of them before the entry, %lu faulted\n", name, (unsigned long)cut_n,
        (unsigned long)early_n, (unsigned long)fault_n);
    CHECK(!there_n);
    CHECK(cut_n > 0 || may_fault);
}

static void an_interrupts_floats(void) {
    doing = "an interrupt that uses floating point";
    doing_n = 0;
    marked = NULL;
    start(p_looks, &regs);
    agent_floats = true;
    agent_in(500, NULL);
    CHECK(to_the_end() == BOX_CALL);
    CHECK(agent_runs == 1);
    for (int i = 0; i < 16; i++)
        CHECK(!data[i]);
    agent_floats = false;
    agent_off();
}

static void late_rings(void) {
    doing = "late rings";
    // For another one, at every instruction: this one goes on, every register as it was.
    looks = 0;
    for (doing_n = 1; doing_n < 400; doing_n++) {
        marked = NULL;
        start(p_good, &regs);
        agent_in(doing_n, &other);
        CHECK(to_the_end() == BOX_CALL);
        CHECK(data[9] == 41 && data[10] == 51 && data[11] == 0x40d00000);
        agent_off();
    }
    CHECK(looks > 50);
    say("  rung for another: left %lu times, and it went on\n", (unsigned long)looks);
    // A ring that nobody has looked at when the next one starts.
    start(p_exit, &regs);
    CHECK(to_the_end() == BOX_CALL);
    box_ring();
    good_runs();
}

// Odd, but nothing of it is forbidden: it ends as it wants to.
static void odd_but_fine(void) {
    static void (*const P[])(void) = {p_vlstm_call, p_vlldm_ones, p_it};
    doing = "odd but fine";
    for (doing_n = 0; doing_n < 9; doing_n++) {
        marked = NULL;
        start(P[doing_n % 3], &regs);
        CHECK(to_the_end() == BOX_CALL);
        CHECK(doing_n % 3 != 2 || (data[0] == 3 && data[9] == 41));
        good_runs();
    }
}

static inline uint32_t msp_now(void) {
    uint32_t v;
    __asm volatile("mrs %0, msp" : "=r"(v));
    return v;
}
static void many(void) {
    doing = "1,000 ends";
    msp_first = msp_now();
    for (doing_n = 0; doing_n < 1000; doing_n++) {
        switch (doing_n % 3) {
        case 0:
            one_fault(doing_n / 3 % N_FAULTS);
            break;
        case 1:
            marked = NULL;
            start(p_busy, &regs);
            agent_in(100 + doing_n % 97, &regs);
            CHECK(to_the_end() == BOX_LOOK);
            break;
        case 2:
            good_runs();
        }
    }
    CHECK(msp_first == msp_now());
}

int tests(void) {
    extern char __flash_binary_start[], __flash_binary_end[];
    core1_regions_t t = {0};
    core1_regions_add(&t, (core1_span_t){NUM(__flash_binary_start), NUM(__flash_binary_end)}, CORE1_MAY_USER | CORE1_MAY_RUN);
    core1_regions_add(&t, (core1_span_t){NUM(stack), NUM(stack) + sizeof stack}, CORE1_MAY_USER | CORE1_MAY_WRITE);
    core1_regions_add(&t, (core1_span_t){NUM(data), NUM(data) + sizeof data}, CORE1_MAY_USER | CORE1_MAY_WRITE);
    mpu_load(&t);
    fault_boot();
    fault_contain(stack, sizeof stack, true, true, true);
    box_ring_init();
    box_ring_listen();
    m33_hw->aircr = 0x05fau << M33_AIRCR_VECTKEY_LSB | M33_AIRCR_BFHFNMINS_BITS;       // somebody's
    CHECK(!box_faults_ok());
    box_switch_init(false);
    CHECK(box_faults_ok());
    __asm volatile("msr msplim, %0" : : "r"(NUM(stack) + sizeof stack));   // any limit below, to see it kept
    good_runs();
    faults();
    cuts("a program that computes and calls", p_busy, 900, false);
    cuts("one that loops", p_loop, 400, false);
    cuts("one that masks interrupts", p_masks, 300, false);
    cuts("one that faults", p_reads, 400, true);
    cuts("one with its stack outside", p_waits_outside, 400, true);
    cuts("one whose call can't be stacked", p_svc_outside, 400, true);
    cuts("one that waits, sp at the system's registers", p_spin_scb, 200, true);
    cuts("one that waits, sp below them", p_spin_scs, 200, true);
    cuts("one that waits, sp above them", p_spin_high, 200, true);
    cuts("one that waits, sp at the end", p_spin_top, 200, true);
    cuts("one that waits, sp at 8", p_spin_zero, 200, true);
    cuts("one that saves floating point for Non-secure code", p_vlstm_loop, 400, false);
    cuts("one that goes to Non-secure code", p_nonsecure, 200, true);
    cuts("one that goes there at once", p_nonsecure_at_once, 200, true);
    cuts("one that calls it", p_nonsecure_call, 200, true);
    cuts("one with calls under a condition", p_it_loop, 400, false);
    cuts("one that loads and stores many at once", p_many_at_once, 400, false);
    cuts("one that sends itself events", p_events, 300, false);
    odd_but_fine();
    an_interrupts_floats();
    late_rings();
    many();
    say("%d checks, %d failed\n", checks, failed);
    return failed;
}
