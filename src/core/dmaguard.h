// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

// The DMA's part of the memory protection (docs/design/core0-mpu.md §7): the MPU sees only its own
// core's accesses, so a DMA channel with a wrong address is held by the DMA's own MPU and by
// ACCESSCTRL. No channel reaches the interrupt table or the code in RAM, by a read either; nor OTP,
// the cache's stream port or the DMA's own registers. Core 1 doesn't reach OTP.

#ifndef SOS_DMAGUARD_H
#define SOS_DMAGUARD_H

#include <stdbool.h>

// Once, on core 0, before anything uses a DMA channel (the first use fixes its level) and before core
// 1 runs. ACCESSCTRL is then locked for both cores until the chip resets.
void dmaguard_boot(void);
bool dmaguard_holds(void);              // all of it is as dmaguard_boot() left it

#ifdef SOS_TEST_COMMANDS
// A transfer of each kind that must fail, and one that must not: NULL, or the first that went wrong.
const char *dmaguard_test(void);
#endif

#endif
