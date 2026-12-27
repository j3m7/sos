// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The BOOTSEL button, read while the firmware runs.

#ifndef SOS_BOOTSEL_H
#define SOS_BOOTSEL_H

#include <stdbool.h>

// Is it held right now? It stops interrupts and floats the flash's chip select for a few
// microseconds, so nothing may be executing from flash meanwhile: fine from the main loop on one
// core; not with code running from flash on the other core.
bool bootsel_held(void);

#endif
