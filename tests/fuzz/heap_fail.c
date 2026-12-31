// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See heap_fail.h.

#include "heap_fail.h"

#include <malloc.h>
#include <stdlib.h>

static unsigned left;
static bool failed;

void heap_fail_nth(unsigned n) {
    left = n;
    failed = false;
}

bool heap_failed(void) {
    return failed;
}

static bool fails(void) {
    if (!left || --left)
        return false;
    failed = true;
    return true;
}

static void *may_malloc(size_t n) {
    return fails() ? NULL : malloc(n);
}

static void *may_calloc(size_t n, size_t size) {
    return fails() ? NULL : calloc(n, size);
}

static void *may_realloc(void *p, size_t n) {
    return fails() ? NULL : realloc(p, n);
}

#define malloc may_malloc
#define calloc may_calloc
#define realloc may_realloc
#include "../../src/core/heaptag.c"
