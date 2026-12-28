// EXPERIMENT: QEMU's mps3-an524: start, SysTick, output by semihosting.
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "boxcall.h"
#include "test.h"

#define REG(a) (*(volatile uint32_t *)(a))
extern uint32_t _sdata[], _edata[], _sidata[], _sbss[], _ebss[], _stack_top[];
extern char _code_start[], _code_end[];

static uint32_t semi(uint32_t op, const void *arg) {
    register uint32_t r0 __asm("r0") = op;
    register const void *r1 __asm("r1") = arg;
    __asm volatile("bkpt 0xab" : "+r"(r0) : "r"(r1) : "memory");
    return r0;
}
void say(const char *fmt, ...) {
    static char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    semi(4, line);
}
static void __attribute__((noreturn)) leave(int code) {
    uint32_t block[2] = {0x20026, (uint32_t)code};
    semi(0x20, block);
    for (;;)
        ;
}
void boxcall_fatal(const char *what, uint32_t exc, uint32_t cfsr) {
    say("FATAL: a %s that isn't the box's, exc_return %08lx cfsr %08lx\n", what, (unsigned long)exc, (unsigned long)cfsr);
    leave(2);
}
core1_span_t plat_code(void) {
    return (core1_span_t){(uint32_t)(uintptr_t)_code_start, (uint32_t)(uintptr_t)_code_end};
}
void *_sbrk(int n) { (void)n; return (void *)-1; }
void exception_set_exclusive_handler(int num, void (*h)(void)) {
    ((uint32_t *)REG(0xe000ed08))[16 + num] = (uint32_t)(uintptr_t)h;
}
void (*exception_get_vtable_handler(int num))(void) {
    return (void (*)(void))(uintptr_t)((uint32_t *)REG(0xe000ed08))[16 + num];
}
static void hang(void) {
    uint32_t n, lr = (uint32_t)(uintptr_t)__builtin_return_address(0);
    __asm volatile("mrs %0, ipsr" : "=r"(n));
    say("exception %lu nobody expected, lr %08lx cfsr %08lx hfsr %08lx bfar %08lx sfsr %08lx\n", (unsigned long)n, (unsigned long)lr,
        (unsigned long)REG(0xe000ed28), (unsigned long)REG(0xe000ed2c), (unsigned long)REG(0xe000ed38), (unsigned long)REG(0xe000ede4));
    leave(3);
}
static uint32_t __attribute__((aligned(512))) vectors[128];

static void __attribute__((used)) start_c(void) {
    if (REG(0x5001f000) == 0) {         // CPU 0 has no floating point unit here: CPU 1 does it all
        REG(0x50021118) = 0;            // CPUWAIT: it starts, from the same vectors
        for (;;)
            __asm volatile("wfi");
    }
    memcpy(_sdata, _sidata, (size_t)((char *)_edata - (char *)_sdata));
    memset(_sbss, 0, (size_t)((char *)_ebss - (char *)_sbss));
    for (unsigned i = 0; i < 128; i++)
        vectors[i] = (uint32_t)(uintptr_t)hang;
    vectors[15] = (uint32_t)(uintptr_t)systick_c;
    REG(0xe000ed08) = (uint32_t)(uintptr_t)vectors;
    REG(0xe000ed88) |= 0xfu << 20;      // floating point
    __asm volatile("dsb\n isb");
    REG(0xd0000000) = 1;                // DDR here, the core's number on the RP2350: core1_box.c wants 1
    REG(0xe000e014) = 32000000 / 1000000 * TICK_US - 1;
    REG(0xe000e018) = 0;
    REG(0xe000e010) = 7;
    int bad = tests();
    leave(bad ? 1 : 0);
}
void __attribute__((naked)) reset(void) {
    __asm volatile("ldr r0, =_stack_top\n msr msp, r0\n b start_c\n .ltorg");
}
__attribute__((section(".vectors"), used)) static void *const first[] = {_stack_top, reset, hang, hang};
