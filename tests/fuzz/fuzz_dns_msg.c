// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/net/dns_msg.c: what comes back from port 53. The first two bytes are the query's id, so that a
// message can have the right one; the name asked for is always the same.

#include "fuzz.h"

#include <stdlib.h>
#include <string.h>

#include "net/dns_msg.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 2)
        return 0;
    uint8_t *m = malloc(size);              // its own size, so that a read past it is seen
    if (!m)
        abort();
    memcpy(m, data, size);
    uint32_t a = 0;
    if (dns_msg_answer(m, size, (uint16_t)(m[0] << 8 | m[1]), "a.example", &a) == DNS_MSG_FOUND &&
        (!(a >> 24) || a >> 24 == 127 || a >> 24 > 223))
        abort();
    free(m);
    return 0;
}
