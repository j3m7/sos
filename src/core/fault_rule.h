// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What a hard fault's registers say: whether it can be contained (docs/design/lua-arena.md §5.6),
// whether its frame can be read, and its text. No hardware here: core/fault.c reads the registers,
// tests/test_fault_rule.c makes them up. The inline ones run in the fault handler, from RAM.

#ifndef SOS_FAULT_RULE_H
#define SOS_FAULT_RULE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// CFSR, the Cortex-M33's fault status.
#define CFSR_MEM         0xffu          // MemManage status
#define CFSR_IACCVIOL    (1u << 0)      // the MPU refused to run what is there
#define CFSR_DACCVIOL    (1u << 1)      // the MPU refused a read or a write
#define CFSR_MSTKERR     (1u << 4)      // the MPU refused the frame
#define CFSR_MMARVALID   (1u << 7)      // MMFAR holds the address
#define CFSR_BUS         (0xffu << 8)   // BusFault status
#define CFSR_IMPRECISERR (1u << 10)     // reported late: from some instruction before
#define CFSR_STKERR      (1u << 12)     // a bus error while the frame was stacked
#define CFSR_BFARVALID   (1u << 15)     // BFAR holds the address
#define CFSR_UNDEFINSTR  (1u << 16)
#define CFSR_STKOF       (1u << 20)     // UsageFault: stack limit (MSPLIM) reached
#define CFSR_DIVBYZERO   (1u << 25)

// EXC_RETURN, the link register's value on entry to a handler.
#define EXC_RETURN_PSP    (1u << 2)     // the frame is on the process stack
#define EXC_RETURN_THREAD (1u << 3)     // taken from thread mode, not from another handler
#define EXC_RETURN_SECURE (1u << 6)     // the frame is on a Secure stack

// A panic, a failed assertion or a canary in a boxed task: it leaves this, then traps on purpose.
enum { FAULT_TRAP_NONE, FAULT_TRAP_PANIC, FAULT_TRAP_STACK };

typedef struct {
    uint32_t pc, lr;                    // 0: not known (no readable frame)
    uint32_t cfsr;
    uint32_t addr;                      // MMFAR or BFAR, when cfsr says it is valid
    uint32_t trap;                      // FAULT_TRAP_*, and what it left:
    uint32_t trap_at, trap_arg;         // its caller; the message's address, or the stack pointer
#ifdef SOS_BOX_TEST
    uint32_t cfsr_ns, sfsr;             // the Non-secure state's CFSR, and the SecureFault status
#endif
    bool program;                       // an unprivileged program's fault (docs/design/native.md §4):
                                        // its mistake, and reads are refused too
} fault_info_t;

// Only a program runs on the process stack, or gets into the Non-secure state.
static inline __attribute__((always_inline)) bool fault_of_program(uint32_t exc_return) {
    return (exc_return & EXC_RETURN_PSP) || !(exc_return & EXC_RETURN_SECURE);
}

// The task that faulted could only have harmed its own memory: core 1, its MPU with the box's
// table (`boxed`: on is not enough, core/memguard.h's is on all the time), not in an interrupt handler, and
// - for a task held by the MPU itself (Lua's), not a late report, which may be from before that;
// - for one that runs an unprivileged program (`program`), a fault of the program's, late or not: a
//   program must not be able to reset the chip. (A late report that first arrives in the handler of
//   its call still would; none is known to be possible from the memory it may write.) The runner beside it is privileged and may write
//   everything, so its own fault is never contained.
static inline __attribute__((always_inline)) bool fault_containable(unsigned core,
                                                                     uint32_t exc_return,
                                                                     uint32_t cfsr, bool boxed,
                                                                     bool program) {
    return core == 1 && boxed && (exc_return & EXC_RETURN_THREAD) &&
           (program ? fault_of_program(exc_return) : !(cfsr & CFSR_IMPRECISERR));
}

// The exception frame (r0-r3, r12, lr, pc, xpsr) was pushed, and is all in [lo, hi). One from the
// Non-secure state is on a stack of that state's, wherever its pointer says: never read.
static inline __attribute__((always_inline)) bool fault_frame_ok(uint32_t cfsr, uint32_t exc_return,
                                                                 uintptr_t frame, uintptr_t lo,
                                                                 uintptr_t hi) {
    return (exc_return & EXC_RETURN_SECURE) && !(cfsr & (CFSR_STKOF | CFSR_MSTKERR | CFSR_STKERR)) &&
           !(frame & 3) && frame >= lo && frame < hi && hi - frame >= 32;
}

// "stack overflow", "bad memory access", ...
const char *fault_what(uint32_t cfsr);
// The same for a fault that reset the board, SOS's own mostly: what core/memguard.h refuses has its words.
const char *fault_what_reset(uint32_t cfsr);

// A failed check of the redundancy coprocessor: where each core was, 0 if that isn't known.
void fault_describe_rcp(uint32_t pc0, uint32_t pc1, char *out, size_t cap);

// A contained fault in words: "bad memory access at 0x1006a3c4 (write to 0x2003f1a0)". `panic` is
// the panic's message, NULL when it can't be read.
void fault_describe(const fault_info_t *f, const char *panic, char *out, size_t cap);

#endif
