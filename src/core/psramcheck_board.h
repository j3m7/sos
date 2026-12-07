// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_PSRAMCHECK_BOARD_H
#define SOS_PSRAMCHECK_BOARD_H

#include <stdbool.h>

#include "core/health.h"

// The `psram` (boot) and `psram-march` (health full) checks, Plus 2 W only (core/psramcheck.h).
health_step_t psramcheck_boot_step(void **state, bool cancel, health_result_t *out);
health_step_t psramcheck_march_step(void **state, bool cancel, health_result_t *out);

#endif
