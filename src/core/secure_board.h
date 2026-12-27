// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `secure` on this board (core/secureburn.h has the steps, core/keyops_board.h what key mode asks for).

#ifndef SOS_SECURE_BOARD_H
#define SOS_SECURE_BOARD_H

#include <stdbool.h>
#include <stdint.h>

#include "core/keymode.h"
#include "core/rootburn.h"

// Does this board have secure boot on already, so that `secure` only adds what is missing?
bool secure_board_on_already(void);

// Why it can't be run on this board as it is now, or NULL. Writes nothing. The signature over
// the whole image is checked in key mode only: it takes a second or two.
const char *secure_board_refused(void);

// Every step, and whether it is done: a line each.
void secure_board_plan(void (*line)(void *arg, const char *step, const char *state), void *arg);

// The root secret's pages, read and written through core/otpwrite.h: `shred` uses them too.
extern const rootburn_ops_t secure_board_root_ops;

const keymode_op_t *secure_board_op(void);
uint64_t secure_board_pages(void);      // the OTP pages it writes, a bit each

#endif
