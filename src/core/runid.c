// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "core/runid.h"

static uint32_t last = RUNID_FIRST - 1;

uint32_t runid_next(void) {
    return ++last;
}
