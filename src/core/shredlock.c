// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See shredlock.h.

#include "core/shredlock.h"

#include <stddef.h>

#define UNREADABLE 0xffffffffu

// `count` of the copies must have it: what the chip asks for, and for the debug port more, as a copy can be
// lost later. (With 3 of the last one's the board is dead already.) All are written.
typedef struct { unsigned row, copies, count; uint32_t bits; const char *text; } lock_t;
static const lock_t locks[] = {
    { 0x48, 3, 2, 7u << 17, "turning the boot loader off didn't take" },    // BOOT_FLAGS0.DISABLE_BOOTSEL_*
    { 0x40, 8, 6, 1u << 2, "turning the debug port off didn't take" },      // CRIT1.DEBUG_DISABLE
    { KEYBURN_FLAGS_ROW, KEYBURN_FLAGS_COPIES, 2, 0xfu << 8, "revoking the boot keys didn't take" },
    { 0x40, 8, 3, 1u << 0, "turning secure boot on didn't take" },          // CRIT1.SECURE_BOOT_ENABLE
};
#define LOCKS (sizeof(locks) / sizeof(locks[0]))

// Each bit has a vote of its own.
static bool set(const keyburn_ops_t *ops, const lock_t *l) {
    for (uint32_t bit = 1; bit <= l->bits; bit <<= 1) {
        unsigned have = 0;
        for (unsigned i = 0; i < l->copies && (l->bits & bit); i++) {
            uint32_t v = ops->raw(ops->ctx, l->row + i);
            have += v != UNREADABLE && (v & bit);
        }
        if ((l->bits & bit) && have < l->count)
            return false;
    }
    return true;
}

const char *shredlock_run(const keyburn_ops_t *ops) {
    for (unsigned n = 0; n < LOCKS; n++) {
        const lock_t *l = &locks[n];
        for (unsigned i = 0; i < l->copies; i++) {
            uint32_t v = ops->raw(ops->ctx, l->row + i);
            if (v == UNREADABLE || (v & l->bits) == l->bits)
                continue;
            if (ops->tick)
                ops->tick(ops->ctx);
            (void)ops->write_raw(ops->ctx, l->row + i, v | l->bits);
        }
        if (!set(ops, l))
            return l->text;
    }
    return NULL;
}

bool shredlock_dead(const keyburn_ops_t *ops) {
    return set(ops, &locks[2]) && set(ops, &locks[3]);
}

bool shredlock_allowed(unsigned row, uint32_t old, uint32_t bits) {
    uint32_t may = 0;
    for (unsigned n = 0; n < LOCKS; n++)
        if (row >= locks[n].row && row < locks[n].row + locks[n].copies)
            may |= locks[n].bits;
    return old != UNREADABLE && may && !(bits & ~old & ~may);
}
