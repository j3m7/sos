// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Odd instructions and stack pointers, one for each run, for ends-board.py: what tests/qemu/test_program_end.c does, on the
// chip. By GCC alone: tools/gcc.sh -O2 tests/ways.c -o out/ways.elf.
//   ways sp <address> <svc|udf|bkpt|bxns|load|spin> [plain]   its stack pointer there, then that; plain: no floating point
//   ways <read|write> <address>
//   ways <a name of FAULTS>         must be stopped
//   ways <a name of FINE>           must end with "held", status 0

#include "native/abi.h"
#include "sos.h"

static int is(const char *a, const char *b) {
    while (*a && *a == *b)
        a++, b++;
    return *a == *b;
}
static unsigned hex(const char *s) {
    unsigned n = 0;
    for (s += s[0] == '0' && s[1] == 'x' ? 2 : 0; *s; s++)
        n = n * 16 + (unsigned)(*s <= '9' ? *s - '0' : (*s | 32) - 'a' + 10);
    return n;
}

#define FLOATS "vmov s0, %0\n vmov s15, %0\n vmov s16, %0\n vmov s31, %0\n"
#define THEN(what) __asm__ volatile("mov r12, %1\n mov r4, %0\n movs r0, #0\n mov sp, r4\n" what "\n b .\n" \
                                    : : "r"(at), "r"(SOS_CALL_EXIT) : "r0", "r4", "r12")

static int stack_at(unsigned at, const char *what, int floats) {
    if (floats)
        __asm__ volatile(FLOATS : : "r"(at) : "s0", "s15", "s16", "s31");
    if (is(what, "svc"))
        THEN("svc #0");
    if (is(what, "udf"))
        THEN("udf #0");
    if (is(what, "bkpt"))
        THEN("bkpt #0");
    if (is(what, "bxns"))
        THEN("bxns r0");
    if (is(what, "load"))
        THEN("ldr r0, [r4]");
    if (is(what, "spin"))
        THEN("");
    return 2;
}

static unsigned room[64] __attribute__((aligned(8)));

// --- FAULTS
static void undefined(void) { __asm__ volatile("udf #1"); }
static void bad_return(void) { __asm__ volatile("mvn r0, #14\n bx r0" : : : "r0"); }
static void nonsecure(void) { __asm__ volatile("bxns %0" : : "r"(room)); }
static void nonsecure_call(void) { __asm__ volatile("blxns %0" : : "r"(room) : "lr", "memory"); }
static void vlstm_outside(void) { __asm__ volatile("vmov s0, %0\n vlstm %0" : : "r"(0x20000000) : "s0"); }
static void vlstm_odd(void) { __asm__ volatile("vmov s0, %0\n vlstm %0" : : "r"((char *)room + 4) : "s0", "memory"); }
static void vlstm_spin(void) { __asm__ volatile("vmov s0, %0\n vlstm %0\n b ." : : "r"(room) : "s0", "memory"); }     // until it is stopped
static void doubles_other(void) { __asm__ volatile("mcrr p5, #0, %0, %0, c0" : : "r"(0)); }     // the Non-secure state's double coprocessor
// Leaves ones in all of the double coprocessor, as half way through an operation, for the next one to look for (doubles_new).
static void doubles_left(void) {
    __asm__ volatile("mcrr p4, #0, %0, %0, c0\n mcrr p4, #0, %0, %0, c1\n mcrr p4, #0, %0, %0, c2\n udf #1" : : "r"(-1));
}
static void pins(void) { __asm__ volatile("mrc p0, #0, r0, c0, c8" : : : "r0"); }               // GPIO
static void redundancy(void) { __asm__ volatile("cdp p7, #0, c0, c0, c0, #1"); }                 // would restart the board

// --- FINE
static int vlstm(void) {
    for (int i = 0; i < 100000; i++)
        __asm__ volatile("vmov s0, %0\n vlstm %1\n vlldm %1" : : "r"(i), "r"(room) : "s0", "memory");
    return 0;
}
// It stores at once, not at the next use of floating point; and nothing more is stored by a call that comes then.
static int vlstm_now(void) {
    unsigned wrong = 0, got;
    for (unsigned i = 1; i < 1000; i++) {
        room[0] = 0;
        __asm__ volatile("vmov s0, %1\n vlstm %2\n ldr %0, [%2]" : "=&r"(got) : "r"(i), "r"(room) : "s0", "memory");
        wrong |= got != i;
        room[0] = ~i;
        isatty(1);
        wrong |= room[0] != ~i;
    }
    return wrong != 0;
}
static int vlldm_ones(void) {
    for (int i = 0; i < 64; i++)
        room[i] = ~0u;
    __asm__ volatile("vmov s0, %0\n vlldm %0" : : "r"(room) : "memory", "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7", "s8",
                     "s9", "s10", "s11", "s12", "s13", "s14", "s15", "s16", "s17", "s18", "s19", "s20", "s21", "s22", "s23",
                     "s24", "s25", "s26", "s27", "s28", "s29", "s30", "s31");
    return 0;
}
// A tick inside an instruction that loads or stores many, for three seconds: each has all its values.
static int many(void) {
    long long from, to;
    unsigned wrong = 0;
    for (int i = 0; i < 16; i++)
        room[i] = 0x01010101u * (unsigned)(i + 1);
    clock_us(&from);
    do {
        for (int i = 0; i < 20000; i++) {
            unsigned *a = room, *b = room + 32;
            __asm__ volatile("ldmia %0, {r3-r6, r8, r10, r12}\n stmia %1, {r3-r6, r8, r10, r12}"
                             : : "r"(a), "r"(b) : "r3", "r4", "r5", "r6", "r8", "r10", "r12", "memory");
            for (int k = 0; k < 7; k++)
                wrong |= a[k] ^ b[k], b[k] = 0;
        }
        clock_us(&to);
    } while (to - from < 3000000);
    return wrong != 0;
}
// A call that is one half of a condition, and the other half after it.
static int half(void) {
    unsigned wrong = 0;
    for (int i = 0; i < 1000; i++) {
        register int r0 __asm__("r0") = 1;
        register int r12 __asm__("r12") = SOS_CALL_ISATTY;
        int after = 0;
        __asm__ volatile("cmp %1, %1\n itte eq\n svceq #0\n moveq %1, #5\n movne %1, #6" : "+r"(r0), "+r"(after) : "r"(r12)
                         : "cc", "memory");
        wrong |= after != 5;
    }
    return wrong != 0;
}
static int doubles_new(void) {          // zeros, whoever was there before: `main` has computed no double
    unsigned w[6];
    __asm__ volatile("mrrc2 p4, #0, r0, r1, c8\n mrrc2 p4, #0, r2, r3, c9\n mrrc p4, #0, r4, r5, c10\n stmia %0, {r0-r5}"
                     : : "r"(w) : "r0", "r1", "r2", "r3", "r4", "r5", "memory");
    return (w[0] | w[1] | w[2] | w[3] | w[4] | w[5]) != 0;
}
static int doubles_kept(void) {         // its state, half way through an operation, over some seconds of others' turns
    for (unsigned i = 1; i < 3000000; i++) {
        unsigned bad;
        __asm__ volatile("mcrr p4, #1, %1, %2, c0\n mcrr p4, #1, %2, %1, c1\n"
                         "mrrc2 p4, #0, r0, r1, c8\n mrrc2 p4, #0, r2, r3, c9\n mrrc2 p4, #0, r4, r5, c10\n"
                         "mov r6, #20\n 1: subs r6, #1\n bne 1b\n"
                         "mrrc2 p4, #0, r6, r12, c8\n eor r0, r6\n eor r1, r12\n orr r0, r1\n"
                         "mrrc2 p4, #0, r6, r12, c9\n eor r2, r6\n eor r3, r12\n orr r0, r2\n orr r0, r3\n"
                         "mrrc p4, #0, r6, r12, c10\n eor r4, r6\n eor r5, r12\n orr r0, r4\n orr r0, r5\n mov %0, r0"
                         : "=r"(bad) : "r"(i * 2654435761u), "r"((i & 1023) << 20 | i) : "r0", "r1", "r2", "r3", "r4", "r5", "r6", "r12", "cc");
        if (bad)
            return 1;
    }
    return 0;
}
static int events(void) {
    for (int i = 0; i < 100000; i++)
        __asm__ volatile("sev\n wfe\n sev\n wfe");
    return 0;
}
static int masks(void) {                // not for it: nothing happens
    unsigned now;
    __asm__ volatile("cpsid i\n cpsid f\n msr basepri, %1\n msr faultmask, %1\n msr control, %2\n mrs %0, control"
                     : "=r"(now) : "r"(1), "r"(2));
    return !(now & 1);                  // unprivileged still
}

static const struct { const char *name; void (*run)(void); } FAULTS[] = {
    {"undefined", undefined}, {"bad_return", bad_return}, {"nonsecure", nonsecure}, {"nonsecure_call", nonsecure_call},
    {"vlstm_outside", vlstm_outside}, {"vlstm_odd", vlstm_odd}, {"vlstm_spin", vlstm_spin}, {"doubles_other", doubles_other}, {"doubles_left", doubles_left}, {"pins", pins}, {"redundancy", redundancy},
};
static const struct { const char *name; int (*run)(void); } FINE[] = {
    {"vlstm", vlstm}, {"vlstm_now", vlstm_now}, {"vlldm_ones", vlldm_ones}, {"many", many}, {"half", half}, {"doubles_new", doubles_new}, {"doubles_kept", doubles_kept}, {"events", events}, {"masks", masks},
};

int main(int argc, char **argv) {
    if (argc > 3 && is(argv[1], "sp"))
        return stack_at(hex(argv[2]), argv[3], argc == 4);
    if (argc == 3) {
        volatile unsigned *at = (volatile unsigned *)hex(argv[2]);
        if (is(argv[1], "read"))
            (void)*at;
        else
            *at = 0;
        write(1, "GOT OUT\n", 8);
        return 1;
    }
    for (unsigned i = 0; argc == 2 && i < sizeof FAULTS / sizeof *FAULTS; i++)
        if (is(argv[1], FAULTS[i].name)) {
            FAULTS[i].run();
            write(1, "GOT OUT\n", 8);
            return 1;
        }
    for (unsigned i = 0; argc == 2 && i < sizeof FINE / sizeof *FINE; i++)
        if (is(argv[1], FINE[i].name)) {
            int bad = FINE[i].run();
            write(1, bad ? "WRONG\n" : "held\n", bad ? 6 : 5);
            return bad;
        }
    return 2;
}
