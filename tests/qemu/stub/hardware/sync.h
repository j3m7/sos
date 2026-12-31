#pragma once
#include "pico.h"
static inline void __dsb(void) { __asm volatile("dsb" : : : "memory"); }
static inline void __dmb(void) { __asm volatile("dmb" : : : "memory"); }
static inline void __isb(void) { __asm volatile("isb" : : : "memory"); }
static inline void __sev(void) { __asm volatile("sev"); }
#if defined CASE && CASE == 2
void __wfe(void);                       // test_nmi.c: what a contained fault's handler waits in
#else
static inline void __wfe(void) { __asm volatile("wfe"); }
#endif
static inline uint32_t save_and_disable_interrupts(void) {
    uint32_t s;
    __asm volatile("mrs %0, primask\n cpsid i" : "=r"(s) : : "memory");
    return s;
}
static inline void restore_interrupts(uint32_t s) { __asm volatile("msr primask, %0" : : "r"(s) : "memory"); }
