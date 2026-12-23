// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The fake lwIP's pbuf (tests/fuzz/fake_lwip.c, docs/design/sshd-server-fuzz.md §2): what
// pico-sshd's server.c uses of lwIP's, for the sshd_tcp fuzz target.
#pragma once

#include <stdint.h>

typedef uint8_t u8_t;
typedef uint16_t u16_t;
typedef uint32_t u32_t;

struct pbuf {
    struct pbuf *next;
    void *payload;
    u16_t tot_len;                      // this pbuf and the rest of the chain
    u16_t len;                          // this pbuf
    u16_t ref;                          // references (lwIP's: chains count once per pbuf)
};

// Drop one reference to each pbuf of the chain that no other pbuf still holds, as lwIP's
// pbuf_free(): returns the number of pbufs freed.
u8_t pbuf_free(struct pbuf *p);
// Append t to h: h's chain takes over t's reference (lwIP's pbuf_cat).
void pbuf_cat(struct pbuf *h, struct pbuf *t);
u16_t pbuf_clen(const struct pbuf *p);
