// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Between host.c and conn.c: see there.

#ifndef SOS_HTTP_CONN_H
#define SOS_HTTP_CONN_H

#include <stdint.h>

int sos(int number, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d);      // a call as it is
void conn_wait(uint32_t ms);            // until the connection has something to do, or that long

#endif
