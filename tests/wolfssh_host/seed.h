// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// wolfssh_host's RNG seed (seed.c): restart its fixed sequence, at `start` (0: the default), so
// a test or a fuzz input begins from the same state every time. RNGs seeded after this draw the
// same bytes again.

#ifndef SOS_WOLFSSH_HOST_SEED_H
#define SOS_WOLFSSH_HOST_SEED_H

#include <stdint.h>

void wolfssh_host_seed_reset(uint64_t start);
int wolfssh_host_seed(unsigned char *output, unsigned int sz);

#endif
