// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "core/fault.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "hardware/structs/m33.h"
#include "hardware/structs/psm.h"
#include "hardware/structs/watchdog.h"
#include "hardware/sync.h"
#include "pico/platform.h"
#ifdef SOS_TEST_COMMANDS
#include "hardware/rcp.h"
#include "hardware/structs/qmi.h"
#include "pico/bootrom.h"
#endif

#include "core/core1_box.h"
#include "core/core1_mpu.h"
#include "core/core1_statics.h"
#include "core/core1_user.h"
#include "core/stackguard.h"

// The record: watchdog scratch registers 0-3 (the SDK uses 4-7 for reboots).
//   [0] magic (high 16 bits), kind, core
//   [1] program counter (fault) or the caller of panic()
//   [2] link register (fault) or the panic format string's address
//   [3] CFSR (fault) or the build the string belongs to (panic)
// A redundancy coprocessor's fault (KIND_RCP): [1] where core 0 was, [2] where core 1 was, 0 if not known.
// A stack canary (KIND_STACK): [1] where the check failed, [2] the stack pointer then.
#define MAGIC        0x50f70000u
#define KIND_FAULT   1u
#define KIND_PANIC   2u
#define KIND_STACK   4u
#define KIND_RCP     5u
#ifdef SOS_TEST_COMMANDS
#define KIND_TEST    3u     // fault_test_reset(): [1] the card write it fired before, [2] 0;
                            // fault_test_reset_block(): [1] the block it fired in, [2] 1
#endif

static char last[128];
static bool have_last;
static bool last_stack;

// In RAM, with the two below: a fault while flash is being erased or written (flashop.c, XIP
// off) would otherwise fetch the handler from flash and hang, and the watchdog's reset would
// carry no record (#546, audit F212).

// What watchdog_reboot(0, 0, 0) does. That one is in flash, and so can't be called then.
static void __attribute__((noreturn)) __not_in_flash_func(reset_chip)(void) {
    watchdog_hw->ctrl &= ~(WATCHDOG_CTRL_ENABLE_BITS | WATCHDOG_CTRL_PAUSE_DBG0_BITS |
                           WATCHDOG_CTRL_PAUSE_DBG1_BITS | WATCHDOG_CTRL_PAUSE_JTAG_BITS);
    watchdog_hw->scratch[4] = 0;        // an ordinary start, and no timeout (core/wdog.c)
    psm_hw->wdsel = PSM_WDSEL_BITS & ~(PSM_WDSEL_ROSC_BITS | PSM_WDSEL_XOSC_BITS);
    watchdog_hw->ctrl |= WATCHDOG_CTRL_TRIGGER_BITS;
    for (;;)
        tight_loop_contents();
}

static void __attribute__((noreturn)) __not_in_flash_func(record_and_reset)(uint32_t kind,
                                                       uint32_t a, uint32_t b, uint32_t c) {
    watchdog_hw->scratch[0] = MAGIC | kind << 8 | get_core_num();
    watchdog_hw->scratch[1] = a;
    watchdog_hw->scratch[2] = b;
    watchdog_hw->scratch[3] = c;
    reset_chip();
}

// The redundancy coprocessor (RP2350 datasheet §3.6.3) found a check failed: one of the boot ROM's own,
// SOS makes none but a test's. Both cores get the NMI in the same moment, and neither can tell whose check it was.
// Each writes where it was, in a word of its own, and gives the other the time to. (Core 1 writes none
// while it has no task: it is in the ROM then, with the ROM's handlers.) No instruction of
// that coprocessor's here, and no call into the ROM: they would stall until the watchdog's time is up.
static void __attribute__((noreturn)) __not_in_flash_func(record_rcp)(uint32_t pc) {
    watchdog_hw->scratch[1 + get_core_num()] = pc;
    watchdog_hw->scratch[0] = MAGIC | KIND_RCP << 8;
    __dsb();
    for (volatile unsigned i = 0; i < 1000; i++)    // some 50 us
        ;
    reset_chip();
}

// --- hard fault and NMI ----------------------------------------------------------------------------------

// Each core's handler has its own stack: after a stack overflow the faulting stack has no room left,
// and core 0 may fault while core 1 sits in its handler (contained_wait()).
#define FAULT_STACK_WORDS 128
static uint32_t fault_stack[2][FAULT_STACK_WORDS] __attribute__((aligned(8)));

// Core 1's contained fault (fault.h). The handler writes it: the MPU is off in it.
static fault_info_t contained;
static volatile bool contained_set;
static uintptr_t task_lo, task_hi;      // where the frames of the task that may be contained are
static bool task_program;               // it runs an unprivileged program
static bool task_says;                  // ... and what it left in `trap` is its own
static bool task_leaves;                // ... and a fault of that one's goes back to its runner
static fault_info_t taken;              // that fault

// What a panic, an assertion or a canary in such a task leaves before it traps. The one record here
// that a script's task itself can write.
CORE1_STATIC static struct {
    uint32_t kind, at, arg;
} trap;

#define EXC_NMI 2u                              // its number: the vector's, and IPSR's in it
#define CFSR_NS (*(io_rw_32 *)0xe002ed28u)     // the Non-secure state's, by its alias
#define SFSR    (*(io_rw_32 *)0xe000ede4u)

static void __not_in_flash_func(note)(fault_info_t *f, uint32_t cfsr, uint32_t exc_return,
                                      const uint32_t *frame) {
    *f = (fault_info_t){.cfsr = cfsr, .program = fault_of_program(exc_return)};
    if (cfsr & CFSR_MMARVALID)
        f->addr = m33_hw->mmfar;
    else if (cfsr & CFSR_BFARVALID)
        f->addr = m33_hw->bfar;
    if (fault_frame_ok(cfsr, exc_return, (uintptr_t)frame, task_lo, task_hi)) {
        f->lr = frame[5];
        f->pc = frame[6];
    }
    if ((cfsr & CFSR_UNDEFINSTR) && task_says) {
        f->trap = trap.kind;
        f->trap_at = trap.at;
        f->trap_arg = trap.arg;
    }
#ifdef SOS_BOX_TEST
    f->cfsr_ns = CFSR_NS;
    f->sfsr = SFSR;
#endif
}

// What a reset would have cleared: the causes, which stay set and would be the next fault's too, and the
// program's own call, when it was its frame that faulted. That one still waits.
static void __not_in_flash_func(forget)(uint32_t cfsr) {
    m33_hw->cfsr = cfsr;                // these are cleared by writing 1
    m33_hw->hfsr = m33_hw->hfsr;
    SFSR = SFSR;
    CFSR_NS = CFSR_NS;
    m33_hw->shcsr &= ~M33_SHCSR_SVCALLPENDED_BITS;
    __dsb();
    __isb();
}

static void __attribute__((noreturn)) __not_in_flash_func(contained_wait)(uint32_t cfsr,
                                                                          uint32_t exc_return,
                                                                          const uint32_t *frame) {
    note(&contained, cfsr, exc_return, frame);
    __dmb();
    contained_set = true;
    __dsb();
    __sev();                            // core 0's loop looks at its next pass, 100 ms at most
    for (;;)
        __wfe();
}

// Returns only when the program is to be left.
static void __attribute__((used)) __not_in_flash_func(hardfault_c)(const uint32_t *frame,
                                                                   uint32_t exc_return) {
    uint32_t cfsr = m33_hw->cfsr;
    uint32_t ipsr;
    __asm volatile("mrs %0, ipsr" : "=r"(ipsr));
    const bool nmi = ipsr == EXC_NMI;
    if (!nmi && fault_containable(get_core_num(), exc_return, cfsr, core1_mpu_boxed(), task_program)) {
        if (!task_leaves)
            contained_wait(cfsr, exc_return, frame);
        note(&taken, cfsr, exc_return, frame);
        forget(cfsr);
        return;
    }
    uint32_t pc = 0, lr = 0;
    // The exception frame (r0-r3, r12, lr, pc, xpsr), if it's where a stack can be. After a
    // stack overflow it wasn't pushed, so what's there isn't this fault's.
    uintptr_t f = (uintptr_t)frame;
    if (!(cfsr & CFSR_STKOF) && !(f & 3) && f >= SRAM_BASE && f + 32 <= SRAM_END) {
        lr = frame[5];
        pc = frame[6];
    }
    if (nmi)                            // (of the Non-secure state the frame is elsewhere)
        record_rcp(exc_return & EXC_RETURN_SECURE ? pc : 0);
    record_and_reset(KIND_FAULT, pc, lr, cfsr);
}

// The NMI's too: it never goes back, so it may take the stack of a hard fault it came upon.
// All code here runs on the main stack.
// no_instrument_function: GCC would put SOS_STACK_TRACE's entry hook even here, ahead of the
// assembly, on the stack that may have just overflowed (its limit not yet lifted).
static void __attribute__((naked, no_instrument_function)) __not_in_flash_func(hardfault_entry)(void) {
    __asm volatile(
        "mov r1, lr\n"                  // EXC_RETURN
        "tst r1, #4\n"                  // which stack has the exception frame
        "ite eq\n"
        "mrseq r0, msp\n"
        "mrsne r0, psp\n"
        "mrs r2, msp\n"                // the runner's, if it is a program that is left
        "mrs r3, msplim\n"
        "mov.w ip, #0\n"
        "msr msplim, ip\n"             // no stack limit for the handler
        "mov.w ip, #0xd0000000\n"      // SIO's first register: this core's number
        "ldr.w ip, [ip]\n"
        "ldr lr, =fault_stack_end\n"
        "ldr.w lr, [lr, ip, lsl #2]\n"
        "mov sp, lr\n"
        "push {r2, r3}\n"
        "bl hardfault_c\n"
        "pop {r2, r3}\n"
        "msr msp, r2\n"
        "msr msplim, r3\n"
#ifdef CORE1_USER
        "movs r0, #1\n"                // BOX_FAULT
        "ldr r3, =box_leave\n"
        "bx r3\n"
#else
        "b .\n"                        // never: no kind leaves here
#endif
        ".ltorg\n");
}

// Not const: a const pointer would sit in flash, which the handler can't read mid-erase.
static uint32_t *fault_stack_end[2] __attribute__((used)) = {
    fault_stack[0] + FAULT_STACK_WORDS, fault_stack[1] + FAULT_STACK_WORDS};

void fault_contain(const void *stack, size_t len, bool program, bool leaves, bool says) {
    task_lo = (uintptr_t)stack;
    task_hi = task_lo + len;
    task_program = program;
    task_leaves = leaves;
    task_says = says;
}

fault_info_t fault_taken(void) {
    return taken;
}

bool fault_contained(fault_info_t *f) {
    if (!contained_set)
        return false;
    __dmb();
    *f = contained;
    return true;
}

void fault_contained_clear(void) {
    contained_set = false;
}

#ifdef SOS_BOX_TEST
fault_info_t fault_test_take(void) {
    fault_info_t f = contained.cfsr || contained.sfsr || contained.cfsr_ns ? contained : taken;
    contained = taken = (fault_info_t){0};
    return f;
}
#endif

static bool image_string(const char *s) {
    extern char __flash_binary_start, __flash_binary_end;
    return s >= &__flash_binary_start && s < &__flash_binary_end &&
           memchr(s, 0, (size_t)(&__flash_binary_end - s));     // all of it: it ends in there too
}

const char *fault_panic_text(const fault_info_t *f) {
    const char *msg = (const char *)(uintptr_t)f->trap_arg;
    return f->trap == FAULT_TRAP_PANIC && image_string(msg) ? msg : NULL;
}

// Called where the task can't go on. In a boxed task's own code: into the fault handler, which
// contains it. Anywhere else, a program's runner included, it returns, and the caller resets the
// chip. No canary of its own: it is called where one has failed.
static void __attribute__((noinline, no_stack_protector)) trap_if_contained(uint32_t kind,
                                                                             uint32_t at,
                                                                             uint32_t arg) {
    // A task's own code without privilege (core/core1_user.h) is contained, and can ask for none of
    // the rest: the core's number, the MPU and this file's statics are closed to it.
    if (!core1_is_user()) {
        uint32_t ipsr;
        __asm volatile("mrs %0, ipsr" : "=r"(ipsr));
        if (get_core_num() != 1 || !core1_mpu_boxed() || task_program || ipsr)
            return;
    }
    trap.at = at;
    trap.arg = arg;
    trap.kind = kind;
    __dsb();
    __asm volatile("udf #0");
}

// --- panic (PICO_PANIC_FUNCTION, see CMakeLists.txt) -----------------------------------------------

void __attribute__((noreturn)) sos_panic(const char *fmt, ...) {
    trap_if_contained(FAULT_TRAP_PANIC, (uint32_t)(uintptr_t)__builtin_return_address(0),
                      (uint32_t)(uintptr_t)fmt);
    record_and_reset(KIND_PANIC, (uint32_t)(uintptr_t)__builtin_return_address(0),
                     (uint32_t)(uintptr_t)fmt, (uint32_t)SOS_BUILD_EPOCH);
}

// The C library's failed assertion, in place of the SDK's, which prints (a lock, and core 0's memory)
// and then stops in a breakpoint until the watchdog: a panic with the expression as its message.
void __attribute__((noreturn)) __assert_func(const char *file, int line, const char *func,
                                             const char *expr) {
    (void)file, (void)line, (void)func;
    uint32_t at = (uint32_t)(uintptr_t)__builtin_return_address(0);
    trap_if_contained(FAULT_TRAP_PANIC, at, (uint32_t)(uintptr_t)expr);
    record_and_reset(KIND_PANIC, at, (uint32_t)(uintptr_t)expr, (uint32_t)SOS_BUILD_EPOCH);
}

#ifdef SOS_TEST_COMMANDS
void fault_test_reset(uint32_t write_no) {
    record_and_reset(KIND_TEST, write_no, 0, 0);
}

void fault_test_reset_block(uint32_t block_no) {
    record_and_reset(KIND_TEST, block_no, 1, 0);
}
#endif

// --- stack canary (core/stackguard.h) ------------------------------------------------------------

// Called, instead of returning, by a protected function whose copy of the guard was overwritten:
// its locals, saved registers and return address can't be trusted, so nothing here goes back
// into them. It reads two registers, writes the record and resets (record_and_reset: stores to
// the watchdog's registers), using a few words of
// the same stack: SP itself is still right, the overrun went upwards from a buffer. Both cores
// can get here; the reset is the whole chip's. No canary of its own (it would be checked against
// the guard it is reporting).
void __attribute__((noreturn, no_stack_protector)) __stack_chk_fail(void) {
    uint32_t sp;
    __asm volatile("mov %0, sp" : "=r"(sp));
    // The return address: just after the call, in the epilogue of the function that failed.
    uint32_t at = (uint32_t)(uintptr_t)__builtin_return_address(0) & ~1u;
    trap_if_contained(FAULT_TRAP_STACK, at, sp);
    record_and_reset(KIND_STACK, at, sp, 0);
}

// --- next boot -----------------------------------------------------------------------------------

void fault_boot(void) {
    // Take over the hard fault vector at run time: the vector table is in RAM and shared by
    // both cores. (It began this way because the SD card library's crash.c defined
    // isr_hardfault itself, so the handler couldn't be replaced at link time. SOS no longer
    // builds that file, but this still works for whatever is linked in.)
    ((uint32_t *)m33_hw->vtor)[3] = (uint32_t)(uintptr_t)hardfault_entry;
    ((uint32_t *)m33_hw->vtor)[EXC_NMI] = (uint32_t)(uintptr_t)hardfault_entry;

    uint32_t head = watchdog_hw->scratch[0];
    uint32_t a = watchdog_hw->scratch[1], b = watchdog_hw->scratch[2], c = watchdog_hw->scratch[3];
    watchdog_hw->scratch[1] = watchdog_hw->scratch[2] = 0;      // record_rcp(): a core that says nothing
    have_last = false;
    last_stack = false;
    if ((head & 0xffff0000u) != MAGIC)
        return;
    watchdog_hw->scratch[0] = 0;        // reported once
    unsigned kind = (head >> 8) & 0xff, core = head & 0xff;

    if (kind == KIND_FAULT) {
        const char *what = fault_what_reset(c);
        if (a)
            snprintf(last, sizeof(last), "hard fault on core %u at 0x%08lx, called from 0x%08lx (%s, CFSR 0x%08lx)",
                     core, (unsigned long)a, (unsigned long)b, what, (unsigned long)c);
        else
            snprintf(last, sizeof(last), "hard fault on core %u (%s, CFSR 0x%08lx)", core, what,
                     (unsigned long)c);
    } else if (kind == KIND_STACK) {
        // The address is in the function whose check failed: look it up in build/sos.dis.
        snprintf(last, sizeof(last), "stack smashing detected on core %u, at 0x%08lx (sp 0x%08lx)",
                 core, (unsigned long)a, (unsigned long)b);
        last_stack = true;
    } else if (kind == KIND_RCP) {
        fault_describe_rcp(a, b, last, sizeof(last));
    } else if (kind == KIND_PANIC) {
        // The message is a string in the firmware image: only readable if this is the same build.
        const char *msg = (const char *)(uintptr_t)b;
        bool same = c == (uint32_t)SOS_BUILD_EPOCH && image_string(msg);
        snprintf(last, sizeof(last), "panic on core %u, called from 0x%08lx: %.60s", core,
                 (unsigned long)a, same ? msg : "(message from another build)");
        for (char *p = last; *p; p++)
            if (*p == '\n')
                *p = ' ';
#ifdef SOS_TEST_COMMANDS
    } else if (kind == KIND_TEST) {
        snprintf(last, sizeof(last), b
                 ? "test reset: 'sd fault cut-reboot' fired inside block %lu sent to the card"
                 : "test reset: 'sd fault reboot' fired before card write %lu", (unsigned long)a);
#endif
    } else {
        return;
    }
    have_last = true;
}

const char *fault_last(void) {
    return have_last ? last : NULL;
}

bool fault_last_stack_smash(void) {
    return have_last && last_stack;
}

// --- testing -------------------------------------------------------------------------------------

static int recurse(int n);
// (Both of these among what a task without privilege may read: the tests run in one too.)
CORE1_READS static int (*volatile recurse_p)(int) = recurse;    // through a pointer: not optimized away

static int __attribute__((noinline)) recurse(int n) {
    volatile char pad[64];
    pad[0] = (char)n;
    return recurse_p(n + 1) + pad[0];
}

#ifdef SOS_TEST_COMMANDS
// The overrun: 64 bytes into a 16-byte buffer, through a pointer the compiler can't see the
// origin of (it is read back from a volatile), so it can neither prove the overrun nor drop the
// stores. The function has a local array, so -fstack-protector-strong gives it a canary, which
// sits above buf: the write reaches it on the way to the saved registers. The check at the end
// calls __stack_chk_fail() instead of returning to the corrupted return address. In an image
// built without canaries (SOS_STACK_PROTECTOR=OFF) it returns there instead: a hard fault.
CORE1_READS static volatile unsigned smash_len = 64;

static void __attribute__((noinline)) smash(void) {
    char buf[16];
    char *volatile p = buf;
    for (unsigned i = 0; i < smash_len; i++)
        p[i] = (char)0xa5;              // never the guard's zero low byte
}

void fault_test_canary(void) {
    smash();
}

void fault_test_rcp(void) {
    m33_hw->cpacr |= M33_CPACR_CP7_BITS;
    __dsb();
    __isb();
    rcp_iequal(1, 2);
    busy_wait_at_least_cycles(1000);
}

// The flash as in the middle of an erase (the SDK's flash_range_erase()), without one: after the ROM's
// calls it could still be read, only slowly; in direct mode a read of it is a bus fault.
void __attribute__((noreturn)) __no_inline_not_in_flash_func(fault_test_flash_off)(bool nmi) {
    rom_connect_internal_flash_fn connect =
        (rom_connect_internal_flash_fn)rom_func_lookup_inline(ROM_FUNC_CONNECT_INTERNAL_FLASH);
    rom_flash_exit_xip_fn exit_xip = (rom_flash_exit_xip_fn)rom_func_lookup_inline(ROM_FUNC_FLASH_EXIT_XIP);
    rom_flash_flush_cache_fn flush =
        (rom_flash_flush_cache_fn)rom_func_lookup_inline(ROM_FUNC_FLASH_FLUSH_CACHE);
    m33_hw->cpacr |= M33_CPACR_CP7_BITS;
    __dsb();
    __isb();
    connect();
    exit_xip();
    flush();                            // else what the cache has could still be read
    qmi_hw->direct_csr |= QMI_DIRECT_CSR_EN_BITS;
    while (qmi_hw->direct_csr & QMI_DIRECT_CSR_BUSY_BITS)
        ;
    if (nmi)
        rcp_iequal(1, 2);
    else
        (void)*(const volatile uint32_t *)XIP_BASE;
    for (;;)                            // nothing came of it: the watchdog's, with no record
        ;
}
#endif

void fault_test(const char *how) {
    if (!strcmp(how, "fault"))
        __asm volatile("udf #0");
    else if (!strcmp(how, "stack"))
        recurse_p(0);
    else if (!strcmp(how, "panic"))
        panic("test panic from the 'crash' command");
    else if (!strcmp(how, "hang"))
        for (;;)
            ;
}
