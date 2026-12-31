// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// For tests of its callers: without a cache.
#include "core/core1_clear.h"

#include <string.h>

void core1_clear(void *at, size_t n) {
    memset(at, 0, n);
}
