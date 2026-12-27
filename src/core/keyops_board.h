// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What key mode does on this board (core/keymode.h): `bootkey add`, `bootkey revoke` and `secure`.
//
// THIS IS CODE THAT PROGRAMS ONE-TIME-PROGRAMMABLE MEMORY, in the everyday firmware. What keeps it
// from doing so in a normal boot is the chip: every page is locked against it from the start
// (core/otplock.h), but for the pages keyops_pages() names, in a boot for that command only. In
// such a boot every write goes through one function that allows the command's own rows and bits.

#ifndef SOS_KEYOPS_BOARD_H
#define SOS_KEYOPS_BOARD_H

#include <stdint.h>

#include "core/keymode.h"

// Why the command can't be run on this board as it is now, or NULL. For the shell, before the
// restart, and asked again in key mode.
const char *keyops_refused(keymode_req_t req);

// The operation; NULL if this firmware has none for it.
const keymode_op_t *keyops_find(keymode_req_t req);

// The OTP pages it writes, a bit each.
uint64_t keyops_pages(keymode_req_t req);

#endif
