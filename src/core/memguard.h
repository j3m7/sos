// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What SOS's own, privileged code may do with memory (docs/design/core0-mpu.md): nothing is both
// writable and executable, and the image, the code in RAM and the vector table are read-only. A
// mistake is a hard fault, with its record (core/fault.h). A task without privilege has a table of
// its own (core/core1_user.h).
//
// The SDK's functions that change an interrupt's or exception's handler are wrapped at link time
// (-Wl,--wrap, CMakeLists.txt): they alone may write the vectors and the shared handlers' chains.
// A shared handler must not remove itself while it runs: the SDK then changes its chain later,
// outside the wrap, which is a fault.

#ifndef SOS_MEMGUARD_H
#define SOS_MEMGUARD_H

#include <stdbool.h>
#include <stdint.h>

#include "core/core1_regions.h"

// The places, from the linker's symbols.
typedef struct {
    uint32_t image_start, image_end;    // in flash; the end is rounded up here
    uint32_t vectors_start, vectors_end;
    uint32_t code_start, code_end;      // the code in RAM
    uint32_t ram_start, ram_end;        // SRAM, core 0's stack with it
} memguard_places_t;

// The table (§3 there). False if the places don't fit one: don't use it.
bool memguard_plan(core1_regions_t *t, const memguard_places_t *p);

void memguard_boot(void);               // core 0, once, after fault_boot(): from here on it holds
void memguard_load(void);               // the same table on the calling core: core 1, once core 0 has it
bool memguard_holds(void);              // the calling core's MPU has the table and is on

#ifdef SOS_TEST_COMMANDS
extern const char *const memguard_tests[];      // what memguard_test() knows; ends with NULL
// Do what the table forbids. Returns only if nothing stopped it (true), or if it couldn't be tried,
// or `what` isn't known (false).
bool memguard_test(const char *what);
// Two shared handlers for an interrupt nothing uses, added, run and removed again. True if each ran as
// it should.
bool memguard_test_handlers(void);
void memguard_test_off(void);           // the calling core's MPU off until the next boot
#endif

#endif
