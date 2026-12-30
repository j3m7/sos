// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The frame a program's call leaves: see core1_box.h. Pure, tested on the host.

#include "core/core1_box.h"
#include "core/core1_statics.h"

// EXC_RETURN of a Secure program on the process stack in thread mode; bit 4 alone may differ: clear when
// the frame holds floating point registers.
#define EXC_PROGRAM  0xfffffffdu
#define EXC_NO_FP    (1u << 4)

uint32_t CORE1_FAST(box_frame)(core1_span_t within, uint32_t psp, uint32_t exc_return) {
    if ((exc_return | EXC_NO_FP) != EXC_PROGRAM || psp % 8)
        return 0;
    uint32_t size = exc_return & EXC_NO_FP ? BOX_FRAME_BASIC : BOX_FRAME_FP;
    return psp >= within.start && psp <= within.end && size <= within.end - psp ? size : 0;
}
