// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/net/dhcpd.c: what clients of the board's own network send to port 67. The input is a row of
// messages: which client, how much time went by, the options' length, the message's type, ciaddr's last
// byte, and the options themselves. Whatever they say, no two clients have one address or one name.

#include "fuzz.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "net/dhcpd.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static dhcpd_t d;
    uint32_t self = 0xc0a80401u, now = 1;
    uint8_t prefix = (uint8_t)(24 + fuzz_byte(&data, &size) % 5);
    dhcpd_start(&d, self, prefix, 1 + fuzz_byte(&data, &size) % 16u, "sos", "a2345678.b2345678.c2345678.lan");
    while (size) {
        uint8_t mac[6] = {2, 0, 0, 0, 0, (uint8_t)(fuzz_byte(&data, &size) % 20)};
        now += fuzz_byte(&data, &size) * 8u;
        size_t n = fuzz_byte(&data, &size), all;
        uint8_t type = fuzz_byte(&data, &size), last = fuzz_byte(&data, &size);
        if (n > size)
            n = size;
        if (type == 200) {                  // the chip's list
            uint8_t macs[2][6] = {{2, 0, 0, 0, 0, last}, {2, 0, 0, 0, 0, 1}};
            dhcpd_clients(&d, now, (const uint8_t (*)[6])macs, 2);
        }
        all = 243 + n;
        uint8_t *m = calloc(1, all), out[DHCPD_ANSWER];     // its own size: a read past it is seen
        if (!m)
            abort();
        m[0] = 1, m[1] = 1, m[2] = 6;
        if (last)
            m[12] = 192, m[13] = 168, m[14] = 4, m[15] = last;
        memcpy(m + 28, mac, 6);
        memcpy(m + 236, "\x63\x82\x53\x63", 4);
        m[240] = 53, m[241] = 1, m[242] = type;
        if (n)
            memcpy(m + 243, data, n);
        data += n, size -= n;
        const dhcpd_lease_t *who;
        dhcpd_what_t w = dhcpd_message(&d, now, m, all, mac, out, &who);
        if ((w == DHCPD_NEW || w == DHCPD_ANSWERED) && (out[0] != 2 || memcmp(out + 28, mac, 6)))
            abort();
        free(m);
        for (unsigned i = 0; i < DHCPD_LEASES; i++) {
            const dhcpd_lease_t *a = &d.lease[i];
            if (a->state == DHCPD_FREE ? a->name[0] != 0
                                       : !a->address || a->address == self || (a->address ^ self) >> (32 - prefix))
                abort();
            for (unsigned k = 0; k < i; k++) {
                const dhcpd_lease_t *b = &d.lease[k];
                bool both = a->state != DHCPD_FREE && b->state != DHCPD_FREE;
                if ((a->address && a->address == b->address) || (a->name[0] && !strcasecmp(a->name, b->name)) ||
                    (both && a->state != DHCPD_DECLINED && b->state != DHCPD_DECLINED && !memcmp(a->mac, b->mac, 6)))
                    abort();
            }
        }
    }
    return 0;
}
