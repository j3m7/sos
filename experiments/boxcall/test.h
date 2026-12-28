// What a platform gives the tests (qemu.c, board.c).
#ifndef TEST_H
#define TEST_H
#include <stdint.h>
#include "core/core1_regions.h"
extern volatile uint32_t ticks;         // SysTick's interrupts
#define TICK_US 100u
core1_span_t plat_code(void);           // code and constants
void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void systick_c(void);
int tests(void);                        // how many failed
#endif
