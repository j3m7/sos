// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// For tests of the network code over the real filter (src/net/fw_in.c), which is closed until it is
// given rules: open, without a rule, as on a board that never saved any.

#ifndef TESTS_FW_OPEN_H
#define TESTS_FW_OPEN_H

#include "net/fw_in.h"

static inline void fw_open(void) {
    const fw_set_t open = {.open = {[FW_WIFI] = true, [FW_WG] = true}, .ssh_port = 22, .http_port = 80};
    fw_in_use(&open);
}

#endif
