// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The gap: what of the program's memory isn't cleared yet, behind its data and before its stack (SOS_HEAP_ASKS). What another
// one left is still in it.

#include "sos.h"

// From *at on, up to less than 32 bytes before the stack's lowest address, which is the answer. 0: this SOS clears all at once.
static inline unsigned gap(unsigned *at) {
    unsigned heap[2];
    int is = sos_call(SOS_CALL_HEAP, (int)heap, 0, 0, (int)SOS_HEAP_ASKS);
    *at = (unsigned)is;
    return is > 0 && *at < heap[1] ? heap[1] : 0;
}
