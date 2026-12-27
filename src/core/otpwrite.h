// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The one place where this firmware programs one-time-programmable (OTP) memory. EVERY WRITE IS
// PERMANENT.
//
// It can do so in key mode only: in every other boot the chip refuses, as each page is locked against
// the firmware from the start (core/otplock.h). And only between otpwrite_open() and
// otpwrite_close(), where the operation's own fence allows it: a bug in its steps can't reach other rows.

#ifndef SOS_OTPWRITE_H
#define SOS_OTPWRITE_H

#include <stdbool.h>
#include <stdint.h>

#include "core/keyburn.h"

// May this row be brought from `old` to `bits`, both raw? For a row written with error correction,
// `bits` is all of them: only a fence that lets go of the whole row allows that.
typedef bool (*otpwrite_fence_t)(unsigned row, uint32_t old, uint32_t bits);

// The glitch detector is off in between: a reset by it would cut a write short.
void otpwrite_open(otpwrite_fence_t fence);
void otpwrite_close(void);

bool otpwrite_raw(unsigned row, uint32_t bits);
bool otpwrite_ecc(unsigned row, uint16_t value);

// These with core/otpread.h's readers, and the watchdog fed before each write.
extern const keyburn_ops_t otpwrite_ops;

#endif
