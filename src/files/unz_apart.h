// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The decoder as a service on core 1, for files/unz.c: unz.h's functions for a decoder that unz_init_apart() has started.
// Plus 2 W only.

#ifndef SOS_UNZ_APART_H
#define SOS_UNZ_APART_H

#include "core/core1_user.h"
#include "files/unz.h"

#ifdef CORE1_USER
#define UNZ_IS_APART(u) ((u)->apart != NULL)
#else
#define UNZ_IS_APART(u) false
#endif

#define UNZ_KILLED "stopped ('kill')"
#define UNZ_CUT "stopped: core 1 had to be reset"
#define UNZ_PIECE_US 1000000u           // of core 1's time, for one answer: more is no decoding (4 KB take 1 to 2 ms)

unz_result_t unz_apart_feed(unz_t *u, const uint8_t **in, size_t *in_len, uint8_t *out, size_t out_cap, size_t *out_len);
bool unz_apart_pending(const unz_t *u);
bool unz_apart_finish(unz_t *u);
void unz_apart_end(unz_t *u);

#endif
