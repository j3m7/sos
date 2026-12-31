// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_CORE1_CLEAR_H
#define SOS_CORE1_CLEAR_H

#include <stddef.h>

// Zero n bytes at `at`, which a task without privilege gets next: it could read what their last user left. In PSRAM they are
// written past the cache, about three times as fast as through it (docs/design/psram.md, M1). Both are multiples of
// CORE1_MEM_ALIGN, and nobody else uses these bytes meanwhile.
void core1_clear(void *at, size_t n);

#ifdef SOS_BOX_TEST
// Test builds: before it clears, fill the bytes with a pattern through the cache, whose last 16 KB then aren't in the chip yet;
// and one that leaves out both drops, to show that the test sees it.
typedef enum { CLEAR_AS_IT_IS, CLEAR_AFTER_A_FILL, CLEAR_WITHOUT_THE_DROP } core1_clear_test_t;
extern core1_clear_test_t core1_clear_test;
#endif

#endif
