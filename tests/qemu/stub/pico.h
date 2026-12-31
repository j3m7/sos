#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef unsigned int uint;
#ifndef _u
#define _u(x) x##u
#endif
#define static_assert _Static_assert
#define __force_inline inline __attribute__((always_inline))
#define __packed_aligned __attribute__((packed, aligned(4)))
static inline uint get_core_num(void) { return *(volatile uint32_t *)0xd0000000u; }
void tight_loop_contents(void);         // where the chip waits for its reset: machine.c
void panic(const char *fmt, ...) __attribute__((noreturn));
#if defined CASE && CASE >= 4            // test_nmi.c: it takes the code's memory away
#define __not_in_flash_func(f) __attribute__((section(".ramfunc." #f))) f
#else
#define __not_in_flash_func(f) f
#endif
#define __no_inline_not_in_flash_func(f) f
