// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The boards a SOS image can be for, from its update record ("<board>/<carrier>/<level>", without its
// mark; core/slot.h), on any board: what to call them, and the largest image each takes
// (docs/design/signing.md §6). `update install` goes by its own slots (core/updrules.h). Pure;
// tests/test_updboard.c compares the sizes with the slots' and the stores' own.

#ifndef SOS_UPDBOARD_H
#define SOS_UPDBOARD_H

#include <stdint.h>

#define UPDBOARD_MOST 0x400000u         // the largest of all

// `record` NULL: an image without one, for a Pico 2 W without slots or from before there were any.
// 0: a board this firmware doesn't know.
uint32_t updboard_limit(const char *record);

// "a Pico Plus 2 W with an Adalogger". A static text; NULL where updboard_limit() says 0, and for an
// image without a record.
const char *updboard_name(const char *record);

#endif
