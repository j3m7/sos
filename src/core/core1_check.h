// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

// The `core1` health check (core/health_board.c lists it): its reads of the core 1 runner, in
// core/core1.c.

#ifndef SOS_CORE1_CHECK_H
#define SOS_CORE1_CHECK_H

#include <stdbool.h>

#include "core/health.h"

health_step_t core1_check_step(void **state, bool cancel, health_result_t *out);

#ifdef SOS_TEST_COMMANDS
// `health state-dump` (test builds): the line the check reads.
void core1_check_dump(health_print_fn print, void *arg);
#endif

#endif
