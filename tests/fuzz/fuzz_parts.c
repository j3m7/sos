// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The list of shared parts (src/core/parts.c) over long orders of starts, ends and kills: each byte is one step of one
// program (tests/parts_model.h). The first byte says how near its serial numbers are to beginning again.

#include <stdlib.h>

#define PARTS_MAX 6u                    // more programs than there are today
#define MODEL_MUST(holds) do { if (!(holds)) abort(); } while (0)
#include "../parts_model.h"

#include "fuzz.h"

_Noreturn void parts_broken(void) { abort(); }

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    model_reset();
    last_serial = 0u - fuzz_byte(&data, &size);
    while (size) {
        uint8_t b = fuzz_byte(&data, &size);
        model_step(b % USERS, b / USERS % CHOICES);
        model_holds();
    }
    for (unsigned u = 0; u < USERS; u++)
        if (users[u].state != AWAY)
            model_step(u, 0);
    model_holds();
    if (parts_at(0))
        abort();
    return 0;
}
