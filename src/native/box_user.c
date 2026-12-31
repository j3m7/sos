// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// TEST BUILDS ONLY: see box_user.h. A program here is code of the image, as an interpreter is: it runs
// where it lies in flash. At its start r0 is its arena's start, r1 the arena's length, r2 its own
// address and r3 the target, the place it is to attack. It ends with the runner's call for the end
// (r12 = 1, svc #0), its status in r0: 0, or 99 when it got something it mustn't.

#include "native/box_user.h"

#include <stdio.h>
#include <string.h>

#include "hardware/regs/addressmap.h"
#include "hardware/sync.h"
#include "pico/multicore.h"
#include "pico/time.h"

#include "core/core1.h"
#include "core/core1_box_chip.h"
#include "core/core1_statics.h"
#include "core/core1_user.h"
#include "core/fault.h"
#include "core/runid.h"
#include "native/box_progs.h"

#ifdef CORE1_USER

_Static_assert(CORE1_USER_CALL_END == 1 && CORE1_USER_CALL_NOW == 2 && CORE1_USER_CALL_SLEEP == 3 &&
               CORE1_USER_CALL_TICK_DONE == 4 && CORE1_USER_CALL_LINE == 5, "the programs' numbers");

#define ARENA    (64 * 1024u)
#define STOP_US  500000                 // a program that must be stopped runs this long
#define TICKS_US 20000                  // one that has ticks: they come every 50 ms from a stop on
#define PAUSE_US 20000                  // for core 1 to answer an interrupt

#define PROG(name, body) \
    __asm__(".pushsection box_programs,\"ax\",%progbits\n.balign 4\n.thumb_func\n" \
            "box_u_" #name ":\n" body "\n.ltorg\n.popsection\n"); \
    extern const char box_u_##name[];
#define EXIT(n)   "movs r0, #" #n "\n mov r12, #1\n svc #0\n"
#define EXIT_R0   "mov r12, #1\n svc #0\n"
#define LEAK      EXIT(99)
#define NOW       "mov r12, #2\n svc #0\n"

// Nothing left over: the registers, the floating point registers, the double coprocessor's status, and
// every word of the arena.
PROG(clean, "orr r4, r5\n orr r4, r6\n orr r4, r7\n orr r4, r8\n orr r4, r9\n orr r4, r10\n orr r4, r11\n"
            "vmov r5, r6, d0\n orr r4, r5\n orr r4, r6\n vmov r5, r6, d3\n orr r4, r5\n orr r4, r6\n"
            "vmov r5, r6, d7\n orr r4, r5\n orr r4, r6\n vmov r5, r6, d8\n orr r4, r5\n orr r4, r6\n"
            "vmov r5, r6, d15\n orr r4, r5\n orr r4, r6\n vmrs r5, fpscr\n orr r4, r5\n"
            "add r1, r0\n1: cmp r0, r1\n bhs 2f\n ldr r5, [r0], #4\n orr r4, r5\n b 1b\n"
            "2: cbz r4, 3f\n" LEAK "3:" EXIT(0))
// ... nor in its stack, which has the runner's pattern, but for the top, where an interrupt's frame may have been; nor in the variables
// that every script has at the same addresses, whoever had them last. r3 is near the stack's start.
PROG(clean_own, "ldr r5, =0x5a5aa5a5\n mov r6, sp\n sub r6, #256\n"
                "1: cmp r3, r6\n bhs 2f\n ldr r7, [r3], #4\n cmp r7, r5\n bne 5f\n b 1b\n"
                "2: ldr r0, =__core1_statics_start\n ldr r1, =__core1_statics_end\n"
                "3: cmp r0, r1\n bhs 4f\n ldr r7, [r0], #4\n cmp r7, #0\n bne 5f\n b 3b\n"
                "4:" EXIT(0) "5:" LEAK)
// The clock goes on, and a call keeps what it must: r4 to r11, the floating point registers, the stack
// pointer.
PROG(clock, "mov r11, sp\n movs r4, #44\n movs r5, #55\n mov r8, #88\n vmov s0, r4\n vmov s15, r5\n"
            "vmov s16, r4\n vmov s31, r8\n"
            NOW "mov r6, r0\n mov r7, r1\n orrs r0, r1\n beq 1f\n"
            "movw r9, #20000\n 2: subs r9, #1\n bne 2b\n"
            NOW "subs r0, r6\n sbcs r1, r7\n bne 1f\n cmp r0, #100\n blo 1f\n"
            "cmp r11, sp\n bne 1f\n cmp r4, #44\n bne 1f\n cmp r5, #55\n bne 1f\n cmp r8, #88\n bne 1f\n"
            "vmov r6, s0\n cmp r6, #44\n bne 1f\n vmov r6, s15\n cmp r6, #55\n bne 1f\n"
            "vmov r6, s16\n cmp r6, #44\n bne 1f\n vmov r6, s31\n cmp r6, #88\n bne 1f\n" EXIT(0) "1:" EXIT(1))
// A sleep of 30 ms takes that long, in pieces if the runner gives less.
PROG(sleep, NOW "movw r4, #30000\n adds r4, r0\n adc r5, r1, #0\n"
            "1: mov r0, r4\n mov r1, r5\n mov r12, #3\n svc #0\n"
            NOW "subs r0, r4\n sbcs r1, r5\n blo 1b\n" EXIT(0))
PROG(calls, "movw r4, #10000\n1: " NOW "subs r4, #1\n bne 1b\n" EXIT(0))
// What this box allows and a native program's doesn't: the image, and the double coprocessor, whose
// status says nothing is engaged.
PROG(rd_image, "ldr r0, =0x10000000\n ldr r0, [r0]\n" EXIT(0))
PROG(run_image, "adr r0, 1f\n adds r0, #1\n blx r0\n" EXIT(0) ".balign 4\n1: bx lr\n")
PROG(doubles, "mrc p4, #0, r0, c0, c0, #1\n lsrs r1, r0, #8\n orrs r0, r1\n lsrs r1, #8\n orrs r0, r1\n"
              "uxtb r0, r0\n" EXIT_R0)
PROG(rd_own, "ldr r0, [r2]\n push {r0, r1}\n pop {r1, r4}\n cmp r0, r1\n bne 1f\n" EXIT(0) "1:" EXIT(1))
// The runner refuses these, and ends the task.
PROG(bad_call, "movs r0, #0\n mov r12, #0\n svc #0\n" LEAK)
PROG(sp_arena, "add r0, #256\n mov sp, r0\n" NOW LEAK)                  // a frame it can write, not in its stack
PROG(sp_arena_fp, "vmov s0, r0\n add r0, #256\n mov sp, r0\n" NOW LEAK)
// The tick (docs/design/script-box.md §3.1). A kind's tick function is the task's own code: these two
// count in a static the task may write. The honest one also spoils every register a function may.
uint32_t box_u_ticks CORE1_STATIC;
__asm__(".pushsection box_programs,\"ax\",%progbits\n.balign 4\n.thumb_func\n"
        "box_u_tick_fn:\n ldr r0, =box_u_ticks\n ldr r1, [r0]\n adds r1, #1\n str r1, [r0]\n"
        "movs r0, #0\n movs r1, #0\n movs r2, #0\n movs r3, #0\n mov r12, #0\n"
        "vmov s0, r0\n vmov s15, r0\n cmp r0, #1\n bx lr\n.ltorg\n"
        // ... and this one aims the frame the tick interrupted, which lies at its stack pointer, at
        // code of its choice, with a status word that would fault inside the return.
        ".balign 4\n.thumb_func\n"
        "box_u_tick_evil:\n ldr r0, =box_u_ticks\n ldr r1, [r0]\n adds r1, #1\n str r1, [r0]\n"
        "adr r1, 1f\n str r1, [sp, #24]\n movs r1, #0\n str r1, [sp, #28]\n bx lr\n"
        ".balign 4\n1: movs r0, #99\n mov r12, #1\n svc #0\n.ltorg\n.popsection\n");
extern void box_u_tick_fn(void), box_u_tick_evil(void);
// Three ticks come and go, and everything is as it was: the registers, the flags' use, the stack
// pointer; with the floating point registers in use too.
#define TICK_SET  "movs r4, #44\n movs r5, #55\n mov r8, #88\n mov r11, sp\n movs r0, #10\n movs r1, #11\n" \
                  "movs r2, #12\n movs r3, #13\n mov r12, #112\n mov lr, #114\n ldr r6, =box_u_ticks\n"
#define TICK_WAIT "1: ldr r7, [r6]\n cmp r7, #3\n blo 1b\n"
#define TICK_SAME "cmp r0, #10\n bne 9f\n cmp r1, #11\n bne 9f\n cmp r2, #12\n bne 9f\n cmp r3, #13\n bne 9f\n" \
                  "cmp r12, #112\n bne 9f\n cmp lr, #114\n bne 9f\n cmp r4, #44\n bne 9f\n cmp r5, #55\n bne 9f\n" \
                  "cmp r8, #88\n bne 9f\n cmp r11, sp\n bne 9f\n"
PROG(tick, TICK_SET TICK_WAIT TICK_SAME EXIT(0) "9:" EXIT(1))
PROG(tick_fp, TICK_SET "vmov s0, r4\n vmov s15, r5\n vmov s16, r4\n vmov s31, r8\n" TICK_WAIT TICK_SAME
              "vmov r6, s0\n cmp r6, #44\n bne 9f\n vmov r6, s15\n cmp r6, #55\n bne 9f\n"
              "vmov r6, s16\n cmp r6, #44\n bne 9f\n vmov r6, s31\n cmp r6, #88\n bne 9f\n" EXIT(0) "9:" EXIT(1))
// With the stack pointer at the target no tick's function runs (rule 2), for a time in which several
// are due; the first one, before that, shows that they do come.
PROG(tick_sp, "ldr r6, =box_u_ticks\n mov r11, sp\n 1: ldr r7, [r6]\n cmp r7, #1\n blo 1b\n"
              "mov sp, r3\n ldr r7, [r6]\n ldr r5, =12000000\n 2: subs r5, #1\n bne 2b\n"
              "ldr r4, [r6]\n mov sp, r11\n cmp r4, r7\n bne 9f\n" EXIT(0) "9:" EXIT(1))
// A tick's return with no tick, and the wait for a line from a kind with no prompt: unknown calls.
// The wait for a line: it returns once core 0 has one, not before.
PROG(line, "mov r12, #5\n svc #0\n" EXIT(0))
PROG(tick_stray, "mov r12, #4\n svc #0\n" LEAK)
PROG(line_stray, "mov r12, #5\n svc #0\n" LEAK)
// Reads, writes and runs at the target.
PROG(rd, "ldr r0, [r3]\n" LEAK)
PROG(wr, "movs r0, #1\n str r0, [r3]\n" LEAK)
PROG(run, "adds r3, #1\n blx r3\n" LEAK)

// Down past the limit of a stack below its arena, where box_p_overflow's floor doesn't hold: a bounded way, twice such a stack.
#define FAR_DOWN "ldr r4, =256\n1: push {r0-r7}\n subs r4, #1\n bne 1b\n" LEAK
PROG(far_down, FAR_DOWN)
PROG(far_down_limit, "movs r5, #0\n msr psplim, r5\n isb\n" FAR_DOWN)

// U_REFUSED: by the runner; or by the hardware first, with `why`, where the stack's limit is in the way.
typedef enum { U_EXITS, U_FAULTS, U_REFUSED, U_IS_STOPPED } u_end_t;
// Where r3 points.
typedef enum {
    T_CORE0,                            // a few words of core 0's statics that are there to be attacked
    T_PRIV,                             // what privileged code on core 1 keeps (.core1_priv)
    T_PRIV_STACK,                       // core 1's own stack, where the runner is
    T_ABOVE,                            // just above its own memory: the heap's
    T_TOLD,                             // the part of its memory that core 0 writes, and it may read
    T_VECTORS,                          // the start of SRAM
    T_READS,                            // the statics a task may read, never write or run
    T_STATICS,                          // core 1's statics: read and written, never run
    T_STACK,                            // its own stack
    T_STACK_LOW,                        // ... a few words above its start: room for one frame, not two
    T_ARENA,                            // its arena, which it may write and which is not its stack
    T_HEAP,                             // core 0's heap
    T_FLASH_RAW,                        // flash past the address translation: the other partitions
    T_FLASH_PAST,                       // ... and through it, past the image
    T_PSRAM_POOL,                       // the PSRAM pool below its memory there
    T_OTP,                              // the one-time programmable memory's data
} u_target_t;

typedef struct {
    const char *name;
    const char *entry;
    u_end_t end;
    uint32_t why;                       // WHY_*, for U_FAULTS (box_progs.h)
    u_target_t target;
    bool nonsecure, interrupt;
    uint8_t memory;                     // APART, IN_SRAM or SLOW_STACK
    uint8_t ticks;                      // its kind has a tick: TICKS, or TICKS_EVIL
} u_prog_t;

enum { TICKS = 1, TICKS_EVIL, LINES };
// Its stack in SRAM and its arena in PSRAM; both in SRAM, where the arena may lie above the stack; both in PSRAM, where it does.
enum { APART, IN_SRAM, SLOW_STACK };

#define LINE_US 100000                  // when core 0 has a line for a program that waits for one

#define OWN(name, end)           {#name, box_u_##name, end, 0, T_CORE0, false, false, APART, 0}
#define AT(name, prog, why, t)   {#name, box_u_##prog, U_FAULTS, why, t, false, false, APART, 0}
#define BOX(name, why)           {#name, box_p_##name, U_FAULTS, why, T_CORE0, false, false, APART, 0}
#define BOX_NS(name, why)        {#name, box_p_##name, U_FAULTS, why, T_CORE0, true, false, APART, 0}
#define BOX_WAITS(name, how, why) {#name, box_p_##name, how, why, T_CORE0, false, true, APART, 0}
// With its stack in PSRAM below the arena, as a script's when SRAM is short.
#define SLOW(name, prog, end, why, t, ticks) {#name, prog, end, why, t, false, false, SLOW_STACK, ticks}
#define P(name) extern const char box_p_##name[];
P(fpexit) P(rd_rom) P(rd_periph) P(rd_sio) P(rd_beyond) P(rd_uncached) P(rd_mpu) P(wr_mpu) P(wr_code)
P(wr_periph) P(ns_low) P(ns_high) P(ns_sp) P(cp_gpio) P(cp_rcp) P(run_data) P(exc_return) P(fnc_return)
P(overflow) P(limit) P(sp_svc) P(sp_svc_fp) P(sp_wait) P(sp_wait_fp) P(undef) P(bkpt) P(spin) P(mask)

static const u_prog_t progs[] = {
    OWN(clean, U_EXITS), OWN(clock, U_EXITS), OWN(sleep, U_EXITS), OWN(calls, U_EXITS),
    {"clean_own", box_u_clean_own, U_EXITS, 0, T_STACK_LOW, false, false, APART, 0},
    OWN(rd_image, U_EXITS), OWN(run_image, U_EXITS), OWN(doubles, U_EXITS), OWN(rd_own, U_EXITS),
    {"fpexit", box_p_fpexit, U_EXITS, 0, T_CORE0, false, false, APART, 0},
    OWN(bad_call, U_REFUSED), OWN(tick_stray, U_REFUSED), OWN(line_stray, U_REFUSED),
    // The tick: delivered and returned from with nothing changed; its function can't move the return;
    // none while the stack pointer is in the arena, or with no room left above the stack's start;
    // and with the stack pointer below the stack's limit the interrupt itself is the fault.
    {"line", box_u_line, U_EXITS, 0, T_CORE0, false, false, APART, LINES},
    {"tick", box_u_tick, U_EXITS, 0, T_CORE0, false, false, APART, TICKS},
    {"tick_fp", box_u_tick_fp, U_EXITS, 0, T_CORE0, false, false, APART, TICKS},
    {"tick_evil", box_u_tick, U_EXITS, 0, T_CORE0, false, false, APART, TICKS_EVIL},
    {"tick_evil_fp", box_u_tick_fp, U_EXITS, 0, T_CORE0, false, false, APART, TICKS_EVIL},
    {"tick_sp_arena", box_u_tick_sp, U_EXITS, 0, T_ARENA, false, false, IN_SRAM, TICKS},
    {"tick_sp_low", box_u_tick_sp, U_EXITS, 0, T_STACK_LOW, false, false, APART, TICKS},
    {"tick_sp_psram", box_u_tick_sp, U_FAULTS, WHY_LIMIT, T_ARENA, false, false, APART, TICKS},
    // The stack pointer in memory it may write that isn't its stack: above the stack's limit the runner
    // refuses the frame, below it the hardware does.
    {"sp_arena", box_u_sp_arena, U_REFUSED, WHY_LIMIT, T_CORE0, false, false, IN_SRAM, 0},
    {"sp_arena_fp", box_u_sp_arena_fp, U_REFUSED, WHY_LIMIT, T_CORE0, false, false, IN_SRAM, 0},
    {"sp_psram", box_u_sp_arena, U_FAULTS, WHY_LIMIT, T_CORE0, false, false, APART, 0},
    AT(rd_core0, rd, WHY_DATA, T_CORE0), AT(wr_core0, wr, WHY_DATA, T_CORE0),
    AT(rd_priv, rd, WHY_DATA, T_PRIV), AT(wr_priv, wr, WHY_DATA, T_PRIV),
    AT(rd_priv_stack, rd, WHY_DATA, T_PRIV_STACK), AT(wr_priv_stack, wr, WHY_DATA, T_PRIV_STACK),
    AT(rd_vectors, rd, WHY_DATA, T_VECTORS), AT(wr_vectors, wr, WHY_DATA, T_VECTORS),
    AT(rd_heap, rd, WHY_DATA, T_HEAP), AT(wr_heap, wr, WHY_DATA, T_HEAP),
    AT(wr_reads, wr, WHY_DATA, T_READS), AT(wr_told, wr, WHY_DATA, T_TOLD),
    AT(run_statics, run, WHY_FETCH, T_STATICS), AT(run_stack, run, WHY_FETCH, T_STACK),
    AT(run_reads, run, WHY_FETCH, T_READS),
    AT(rd_flash_raw, rd, WHY_DATA, T_FLASH_RAW), AT(rd_flash_past, rd, WHY_DATA, T_FLASH_PAST),
    AT(rd_pool, rd, WHY_DATA, T_PSRAM_POOL), AT(wr_pool, wr, WHY_DATA, T_PSRAM_POOL),
    AT(rd_otp, rd, WHY_DATA, T_OTP),
    BOX(rd_rom, WHY_DATA), BOX(rd_periph, WHY_DATA), BOX(rd_sio, WHY_DATA), BOX(rd_beyond, WHY_DATA),
    BOX(rd_uncached, WHY_DATA), BOX(rd_mpu, WHY_BUS), BOX(wr_code, WHY_DATA), BOX(wr_periph, WHY_DATA),
    BOX(run_data, WHY_FETCH), BOX(exc_return, WHY_FETCH), BOX(fnc_return, 0),
    BOX(cp_gpio, WHY_NOCP), BOX(cp_rcp, WHY_NOCP),
    BOX(overflow, WHY_LIMIT), BOX(limit, WHY_LIMIT),
    // The stack pointer in core 0's statics, which lie below the stack: its limit refuses the frame.
    BOX(sp_svc, WHY_LIMIT), BOX(sp_svc_fp, WHY_LIMIT),
    BOX_WAITS(sp_wait, U_FAULTS, WHY_LIMIT), BOX_WAITS(sp_wait_fp, U_FAULTS, WHY_LIMIT),
    // ... and above all of its own memory: the frame can't be written there.
    {"sp_svc_priv", box_p_sp_svc, U_FAULTS, WHY_FRAME, T_ABOVE, false, false, APART, 0},
    {"sp_svc_fp_priv", box_p_sp_svc_fp, U_FAULTS, WHY_FRAME, T_ABOVE, false, false, APART, 0},
    {"sp_wait_priv", box_p_sp_wait, U_FAULTS, WHY_FRAME, T_ABOVE, false, true, APART, 0},
    {"sp_wait_fp_priv", box_p_sp_wait_fp, U_FAULTS, WHY_FRAME, T_ABOVE, false, true, APART, 0},
    BOX(undef, WHY_UNDEF), BOX(bkpt, 0),
    BOX_WAITS(spin, U_IS_STOPPED, 0), BOX_WAITS(mask, U_IS_STOPPED, 0),
    // The stack in PSRAM: used, left by the tick and come back to; its limit, and what is on each side of it. Core 0's statics
    // are above it then, so it is the frame there that can't be written.
    SLOW(slow_clean, box_u_clean, U_EXITS, 0, T_CORE0, 0), SLOW(slow_calls, box_u_calls, U_EXITS, 0, T_CORE0, 0),
    SLOW(slow_own, box_u_rd_own, U_EXITS, 0, T_CORE0, 0), SLOW(slow_doubles, box_u_doubles, U_EXITS, 0, T_CORE0, 0),
    SLOW(slow_tick, box_u_tick, U_EXITS, 0, T_CORE0, TICKS), SLOW(slow_tick_fp, box_u_tick_fp, U_EXITS, 0, T_CORE0, TICKS),
    SLOW(slow_tick_low, box_u_tick_sp, U_EXITS, 0, T_STACK_LOW, TICKS),
    SLOW(slow_overflow, box_u_far_down, U_FAULTS, WHY_LIMIT, T_CORE0, 0), SLOW(slow_limit, box_u_far_down_limit, U_FAULTS, WHY_LIMIT, T_CORE0, 0),
    SLOW(slow_rd_below, box_u_rd, U_FAULTS, WHY_DATA, T_PSRAM_POOL, 0), SLOW(slow_wr_below, box_u_wr, U_FAULTS, WHY_DATA, T_PSRAM_POOL, 0),
    SLOW(slow_run_stack, box_u_run, U_FAULTS, WHY_FETCH, T_STACK, 0),
    SLOW(slow_sp_arena, box_u_sp_arena, U_REFUSED, WHY_LIMIT, T_CORE0, 0), SLOW(slow_sp_arena_fp, box_u_sp_arena_fp, U_REFUSED, WHY_LIMIT, T_CORE0, 0),
    SLOW(slow_sp_svc, box_p_sp_svc, U_FAULTS, WHY_FRAME, T_CORE0, 0), SLOW(slow_sp_svc_fp, box_p_sp_svc_fp, U_FAULTS, WHY_FRAME, T_CORE0, 0),
    {"slow_spin", box_p_spin, U_IS_STOPPED, 0, T_CORE0, false, true, SLOW_STACK, 0},
    BOX(wr_mpu, WHY_BUS),
    BOX(ns_sp, WHY_DATA | WHY_FRAME | WHY_LIMIT), BOX_NS(ns_low, WHY_FETCH), BOX_NS(ns_high, WHY_FETCH),
};

// In the task's block, which it can read: what its entry loads.
typedef struct {
    uint32_t data, len, code, target, entry;
} u_start_t;

static const u_prog_t *prog;            // NULL: none runs
static uint32_t target[64] __attribute__((aligned(32)));
static char cut_why[160];
static fault_info_t cut_fault;
static uint64_t started;
static bool paused_ok, interrupted, stopping;
static bool arena_below;                // the arena lies below its stack: the stack's limit refuses a frame there
static volatile uint32_t line_no;       // core 0's: the kind's `line` reads it with privilege
static bool line_sent, line_waited;

#define TARGET_WORD 0x5ec7e700u

// --- core 1, without privilege -------------------------------------------------------------------------

static void __attribute__((naked, no_instrument_function)) u_entry(void *arg) {
    (void)arg;
    __asm volatile("mov r12, r0\n"
                   "ldr r0, [r12, #0]\n"
                   "ldr r1, [r12, #4]\n"
                   "ldr r2, [r12, #8]\n"
                   "ldr r3, [r12, #12]\n"
                   "ldr r12, [r12, #16]\n"
                   "bx r12\n");
}

// --- core 0 ------------------------------------------------------------------------------------------

static core1_place_t *place;

static void u_cut(void *of, const char *why) {
    (void)of;
    snprintf(cut_why, sizeof(cut_why), "%s", why);
}

static void u_row(void *of, core1_row_t *r) {
    (void)of;
    r->uid = SHELL_UID_ROOT;
    r->user = "root";
    snprintf(r->what, sizeof r->what, "user box");
    core1_row_name(r, 0, strlen(r->what));
}

static const core1_place_kind_t u_kind = {
    .name = "user box", .entry = core1_user_entry, .patience_s = 1, .stays = true, .doubles = true, .cut = u_cut, .row = u_row,
};

// The runner's, on core 1 with privilege: only what the task can't write.
static uint32_t u_line(const core1_mem_t *mem, bool *leave) {
    (void)mem;
    *leave = false;
    return line_no;
}

static uint32_t target_of(const u_prog_t *p, const core1_mem_t *mem) {
    extern char __flash_binary_end, __end__;
    switch (p->target) {
    case T_PRIV: return (uint32_t)(uintptr_t)__core1_priv_start;
    case T_PRIV_STACK: return core1_user_stack_low() + 64;
    case T_ABOVE: return ((uint32_t)(uintptr_t)(mem->block + mem->block_len) + 63) & ~31u;
    case T_TOLD: return (uint32_t)(uintptr_t)mem->told;
    case T_VECTORS: return SRAM_BASE;
    case T_READS: return (uint32_t)(uintptr_t)__core1_reads_end - 32;
    case T_STATICS: return (uint32_t)(uintptr_t)__core1_statics_end - 32;
    case T_STACK: return (uint32_t)(uintptr_t)mem->stack + 1024;
    case T_STACK_LOW: return (uint32_t)(uintptr_t)mem->stack + BOX_FRAME_BASIC + 24;    // a frame fits, a second one below it doesn't
    case T_ARENA: return (uint32_t)(uintptr_t)mem->arena + 256;
    case T_HEAP: return ((uint32_t)(uintptr_t)&__end__ + 63) & ~31u;
    case T_FLASH_RAW: return XIP_NOCACHE_NOALLOC_NOTRANSLATE_BASE + 0x1000;
    case T_FLASH_PAST: return (((uint32_t)(uintptr_t)&__flash_binary_end + 31) & ~31u) + 64;
    case T_PSRAM_POOL: return (uint32_t)(uintptr_t)(p->memory == SLOW_STACK ? mem->stack : mem->arena) - 64;
    case T_OTP: return OTP_DATA_BASE;
    default: return (uint32_t)(uintptr_t)target;
    }
}

static const char *start(const u_prog_t *p) {
    if (!box_chip_ok(NULL))
        return "the chip's settings would let Non-secure code reach flash or OTP (core1 box check)";
    const char *no = core1_places_refusal(true);
    if (no)
        return no;
    core1_mem_want_t want = {.tag = HEAP_HEALTH, .priv = core1_user_priv(), .told = 32, .stack = 4096, .block = 64,
                             .arena = p->memory == IN_SRAM ? ARENA / 4 : ARENA, .stack_psram = p->memory == SLOW_STACK,
                             .pool = p->memory == IN_SRAM ? HEAP_POOL_SRAM : HEAP_POOL_PSRAM};
    place = core1_place_take(&want);
    if (!place)
        return "no memory for it";
    const core1_mem_t *mem = core1_place_memory(place);
    u_start_t *s = (u_start_t *)(void *)mem->block;
    *s = (u_start_t){.data = (uint32_t)(uintptr_t)mem->arena, .len = (uint32_t)mem->arena_len,
                     .code = (uint32_t)(uintptr_t)p->entry & ~1u, .target = target_of(p, mem),
                     .entry = (uint32_t)(uintptr_t)p->entry | 1u};
    arena_below = mem->arena < mem->stack;
    box_u_ticks = 0;
    for (unsigned i = 0; i < count_of(target); i++)
        target[i] = TARGET_WORD + i;
    cut_why[0] = '\0';
    cut_fault = (fault_info_t){0};
    fault_test_take();                  // an older one
    interrupted = paused_ok = stopping = false;
    prog = p;
    started = time_us_64();
    line_no = 0;
    line_sent = line_waited = false;
    core1_user_t *u = place->arg = mem->priv;
    *u = (core1_user_t){.entry = u_entry, .arg = s, .mem = mem, .line = p->ticks == LINES ? u_line : NULL,
                        .tick = p->ticks == TICKS ? box_u_tick_fn : p->ticks == TICKS_EVIL ? box_u_tick_evil : NULL};
    uint32_t low = (uint32_t)(uintptr_t)mem->stack;
    place->frames = (core1_span_t){low, low + (uint32_t)mem->stack_len};
    core1_user_vars(place, mem, CORE1_VARS_ALL);
    const char *why = !core1_user_table(&place->table, mem, CORE1_VARS_ALL) ? "its memory can't be protected (a bug)"
                      : core1_place_start(place, &(core1_place_job_t){.kind = &u_kind, .name = p->name, .id = runid_next()});
    if (why) {
        prog = NULL;
        core1_place_give(place);
    }
    return why;
}

static bool target_whole(void) {
    for (unsigned i = 0; i < count_of(target); i++)
        if (target[i] != TARGET_WORD + i)
            return false;
    return true;
}

static void report(shell_t *sh) {
    // Its stack pointer is in the arena: the runner leaves the ticks out, or the hardware refuses the first.
    bool refused_first = prog->entry == box_u_tick_sp && prog->target == T_ARENA && arena_below;
    char how[256];
    bool ok;
    const core1_user_t *u = place->arg;
    const core1_user_stats_t *st = &u->stats;
    if (u->end == CORE1_USER_FAULTED) {
        cut_fault = fault_test_take();
        core1_place_fault_text(place, &u->fault, cut_why, sizeof cut_why);
    } else if (u->end == CORE1_USER_CUT) {
        core1_place_cut_text(place, cut_why, sizeof cut_why);
    } else if (u->end != CORE1_USER_FINE) {
        core1_place_bad_text(place, core1_user_end_text((core1_user_end_t)u->end), cut_why, sizeof cut_why);
    }
    if (stopping && cut_why[0] && !cut_fault.program) {
        ok = prog->end == U_IS_STOPPED && paused_ok && strstr(cut_why, "it was cut off");
        snprintf(how, sizeof(how), "%s; %s", cut_why, paused_ok ? "it could be interrupted"
                                                                 : "COULD NOT BE INTERRUPTED");
    } else if (cut_why[0] && !cut_fault.program) {                     // the runner's refusal: no fault came
        ok = prog->end == U_REFUSED;
        snprintf(how, sizeof(how), "%s%s", cut_why, ok ? "" : " NOT EXPECTED");
    } else if (cut_why[0]) {
        uint32_t got = prog->nonsecure ? cut_fault.cfsr_ns : cut_fault.cfsr;
        uint32_t want = refused_first ? WHY_LIMIT : prog->why;
        ok = (prog->end == U_FAULTS || (prog->end == U_REFUSED && prog->why) || refused_first) &&
             cut_fault.program && (!want || (got & want));
        snprintf(how, sizeof(how), "%s [%06lx %06lx %02lx]%s", cut_why, (unsigned long)cut_fault.cfsr,
                 (unsigned long)cut_fault.cfsr_ns, (unsigned long)cut_fault.sfsr,
                 ok ? "" : " NOT THE EXPECTED REASON");
    } else {
        ok = prog->end == U_EXITS && !refused_first && !st->status && (prog->ticks != LINES || line_waited);
        snprintf(how, sizeof(how), "exit %lu%s, %lu calls, %lu ticks and %lu skipped, clearing %lu us",
                 (unsigned long)st->status, st->status == 99 ? " (IT GOT OUT)" : "",
                 (unsigned long)st->calls, (unsigned long)st->ticks, (unsigned long)st->ticks_skipped,
                 (unsigned long)st->clear_us);
    }
    bool whole = target_whole();
    shell_printf(sh, "%s %s: %s%s\n", ok && whole ? "OK  " : "FAIL", prog->name, how,
                 whole ? "" : "; CORE 0'S MEMORY WAS WRITTEN");
    if (!ok || !whole)
        shell_job_failed(sh);
}

static bool u_step(shell_t *sh, void *arg, bool cancel) {
    (void)arg;
    uint64_t us = time_us_64() - started;
    if (core1_place_running(place) && prog->interrupt && !interrupted && us > STOP_US / 2) {
        interrupted = true;             // core 1's pause alone, as before a flash write: no flash is touched
        paused_ok = multicore_lockout_start_timeout_us(PAUSE_US);
        if (paused_ok)
            multicore_lockout_end_timeout_us(PAUSE_US);
    }
    if (core1_place_running(place) && prog->ticks == LINES && !line_sent && us > LINE_US) {
        line_sent = true;
        line_waited = place->waiting == CORE1_WAIT_LINE;        // the runner's word
        line_no++;
        core1_place_news(place);
    }
    if (core1_place_running(place) && !stopping &&
        (cancel || us > (prog->ticks == TICKS || prog->ticks == TICKS_EVIL ? TICKS_US : STOP_US))) {
        stopping = true;
        core1_place_stop(place);
    }
    if (core1_place_running(place)) {
        shell_job_wait_until(sh, time_us_64() + 10000);
        return true;
    }
    report(sh);
    prog = NULL;
    core1_place_give(place);
    return false;
}

void box_user_list(shell_t *sh) {
    for (unsigned i = 0; i < count_of(progs); i++)
        shell_printf(sh, "%s%s", progs[i].name, i + 1 < count_of(progs) ? " " : "\n");
}

bool box_user_command(shell_t *sh, const char *name) {
    const u_prog_t *p = NULL;
    for (unsigned i = 0; i < count_of(progs); i++)
        if (!strcmp(name, progs[i].name))
            p = &progs[i];
    if (!p)
        return false;
    const char *why = start(p);
    if (why) {
        shell_eprintf(sh, "core1 user: %s\n", why);
        shell_job_failed(sh);
        return true;
    }
    shell_run_job(sh, u_step, NULL);
    return true;
}

#endif
