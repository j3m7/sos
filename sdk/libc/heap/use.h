// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// How much memory the program uses, for SOS to show (`ps`, `time`). sbrk() says where this is, once; SOS only reads it.

#ifndef SOS_HEAP_USE_H
#define SOS_HEAP_USE_H

#include <stdint.h>

// In sos.c, beside sbrk(). The first two are malloc()'s, with each block's own word, and lie in one line of the cache.
struct __sos_use {
    uint32_t now, most;         // bytes of the blocks in use, and the most there have been
    uint32_t to;                // how far sbrk() has gone, an address; 0: it hasn't been called
} __attribute__((aligned(8)));
extern __attribute__((visibility("hidden"))) struct __sos_use __sos_use;

#endif
