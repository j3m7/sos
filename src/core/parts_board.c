// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "core/parts.h"
#include "pico.h"

_Noreturn void parts_broken(void) {
    panic("the list of shared code is damaged");
}
