// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
#ifndef MACHINE_H
#define MACHINE_H
#include <stdbool.h>
#include <stdint.h>
#define REG(a) (*(volatile uint32_t *)(a))
void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void code_shut(bool yes);                // the memory of all code but .ramfunc: a read of it is a bus fault
void leave(int code) __attribute__((noreturn));
void reset(void);
void agent(void);                       // SysTick's handler: the test's
void was_reset(void);                   // the chip was reset: the test's, else that is a failure
int tests(void);                        // how many failed
#endif
