// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/net/wg_proto.c: what anyone can send to the tunnel's UDP port. The first byte picks how
// far the handshake is, and whether the packet is sealed or MACed properly, so that the code
// behind those checks is reached too.

#include "fuzz.h"
#include "../wg_peer.h"
#include "net/wg_proto.h"

static bool counting_random(void *ctx, uint8_t *out, size_t len) {
    memset(out, ++*(uint8_t *)ctx, len);
    return true;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static wg_t waiting, up;                // made once: a handshake is slow
    static wg_peer_t peer;
    static uint8_t seed;
    static bool ready;
    uint8_t m[2048], *inner;
    size_t inner_len;
    if (!ready) {
        uint8_t priv[32];
        memset(priv, 0x11, sizeof(priv));
        wgp_init(&peer, 0x22, NULL);
        if (!wg_init(&waiting, priv, peer.pub, NULL, 0, counting_random, &seed, 0) ||
            !wg_start(&waiting, 0, 1800000000, 0) || wg_step(&waiting, 0) != WG_STEP_MORE ||
            wg_step(&waiting, 0) != WG_STEP_SEND || !wgp_initiation(&peer, waiting.message))
            abort();
        up = waiting;
        wgp_response(&peer, m, 7, 0x33);
        if (wg_receive(&up, m, 92, 0, &inner, &inner_len) != WG_RX_RESPONSE ||
            wg_step(&up, 0) != WG_STEP_MORE || wg_step(&up, 0) != WG_STEP_UP)
            abort();
        ready = true;
    }
    uint8_t how = fuzz_byte(&data, &size);
    wg_t w = how & 1 ? up : waiting;
    uint64_t now = (uint64_t)fuzz_byte(&data, &size) * 1000;
    if (size > sizeof(m) - 32)
        size = sizeof(m) - 32;
    size_t n = size;
    memcpy(m, data, size);
    if (how & 2) {                          // from the peer itself, with this counter
        uint64_t counter = fuzz_byte(&data, &size);
        n = wgp_data(&peer, m, how & 4 ? UINT64_MAX - counter : counter, data, size);
    } else if ((how & 4) && n >= 76) {      // a response with a good first MAC
        uint8_t key[32];
        m[0] = 2;
        m[1] = m[2] = m[3] = 0;
        memcpy(m + 8, w.message + 4, 4);
        wgp_label(key, "mac1----", w.pub);
        wgp_mac(m + 60, key, 32, m, 60);
    }
    // In a block of its own size, so that a read past the end is seen.
    uint8_t *exact = malloc(n ? n : 1);
    if (!exact)
        return 0;
    memcpy(exact, m, n);
    uint32_t index[WG_INDEXES];
    unsigned indexes = wg_indexes(&w, index);
    bool expected = n >= WG_HEAD_LEN && wg_expected(exact, n, index, indexes);
    for (int again = 0; again < 2; again++) {
        wg_rx_t r = wg_receive(&w, exact, n, now, &inner, &inner_len);
        if (r == WG_RX_DATA && (inner != exact + WG_DATA_HEADER || inner_len + 32 != n || again))
            abort();                        // the second time is a replay, or no longer sealed
        if (r != WG_RX_DROP && !expected)
            abort();                        // the first look refuses nothing that is good
        if (r == WG_RX_RESPONSE)
            while (wg_step(&w, now) == WG_STEP_MORE) {
            }
    }
    wg_due(&w, now);
    free(exact);
    return 0;
}
