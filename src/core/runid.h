// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The number of whatever runs, for `ps` (docs/design/ps-kill.md §3): one count for the whole board. It never comes
// round, so no number is given twice before the next boot. Core 0 only.

#ifndef SOS_RUNID_H
#define SOS_RUNID_H

#include <stdint.h>

#define RUNID_FIRST 100u                // below: a shell's jobs, %1 to %3

uint32_t runid_next(void);

#endif
