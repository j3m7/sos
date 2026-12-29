// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/net/dnsd.c: what clients of the board's own network send to port 53. The input is one message.

#include "fuzz.h"

#include <stdlib.h>
#include <string.h>

#include "net/dnsd.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static dhcpd_t d;
    dhcpd_start(&d, 0xc0a80401u, 24, 10, "sos");
    d.lease[0].state = DHCPD_BOUND;
    d.lease[0].until_s = 1000;
    memcpy(d.lease[0].name, "a", 2);
    uint8_t *m = malloc(size ? size : 1), *out = malloc(DNSD_ANSWER);   // their own sizes: a step past is seen
    if (!m || !out)
        abort();
    if (size)
        memcpy(m, data, size);
    size_t n = dnsd_answer(&d, 1, m, size, out);
    if (n > DNSD_ANSWER || (n && (n < 12 || memcmp(m, out, 2) || !(out[2] & 0x80))) ||
        (size >= 12 && !(m[2] & 0x80)) != (n != 0))
        abort();
    dnsd_lookup(&d, 1, (const char *)m, size, true);
    dnsd_lookup(&d, 1, (const char *)m, size, false);
    free(m);
    free(out);
    return 0;
}
