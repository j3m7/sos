// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// tests/unz_late.c: a stand-in for src/files/unz.c that says "not yet". Weak, so that a test can ask
// whether it is linked.
#ifndef SOS_TEST_UNZ_LATE_H
#define SOS_TEST_UNZ_LATE_H
#include <stdbool.h>
#include <stdint.h>

// A test's shell_job_wait_event() calls it, if it is linked: what the job said it waits for.
__attribute__((weak)) void unz_late_waits(uint32_t classes);

// The decoders make nothing for this many calls.
__attribute__((weak)) void unz_late_stuck(unsigned calls);
// The decoder that is fed `feeds` calls from now is lost, as a service that was ended (0: none).
__attribute__((weak)) void unz_late_lose(unsigned feeds);
#endif
