// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/heaptag.c for a fuzz target, with every request able to fail: link heap_fail.c in place of
// it. Only what is asked for through heaptag.h fails: a target's own malloc() doesn't.

#ifndef SOS_FUZZ_HEAP_FAIL_H
#define SOS_FUZZ_HEAP_FAIL_H

#include <stdbool.h>

// The nth request from here on fails, once (1: the next). 0: none does.
void heap_fail_nth(unsigned n);

// Has a request failed since heap_fail_nth() was last called?
bool heap_failed(void);

#endif
