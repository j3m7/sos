// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The clock of tests/test_httpd_tcp.c.
#ifndef SOS_STUB_HTTPD_TIME_H
#define SOS_STUB_HTTPD_TIME_H
#include <stdint.h>
extern uint64_t fake_now;
static inline uint64_t time_us_64(void) {
    return fake_now;
}
#endif
