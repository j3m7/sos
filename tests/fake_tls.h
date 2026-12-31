// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// tls/tls.h for tests of what is over it: connections that are in the state the test puts them in, give the bytes
// it puts there and keep what is written. As TLS does, it wants a write that didn't fit again with the same bytes.

#ifndef FAKE_TLS_H
#define FAKE_TLS_H

#include "tls/tls.h"

struct tls_conn {
    bool open, plain, clear_first;
    char host[80];
    uint16_t port;
    uint32_t timeout_ms;
    tls_state_t state;
    unsigned steps;                     // how often it was advanced
    unsigned opens_in;                  // it is TLS_READY after so many; 0: the test says when
    char in[8192];                      // to be read; after the last of it, `then`
    size_t in_at, in_len;
    tls_state_t then;                   // TLS_READY: nothing yet
    char sent[16384];
    size_t sent_len;
    bool gone;                          // a write fails it, with what is left to read
    size_t room;                        // bytes it takes until the test gives more
    char again[4096];                   // a write that didn't fit
    size_t again_len;
    unsigned broken;                    // it wasn't the same the next time
    const char *error;
    tls_stats_t stats;
};

extern tls_conn_t fake_tls[3];
extern unsigned fake_tls_opened, fake_tls_closed;
extern tls_use_t fake_tls_use;          // whose the last one is
extern bool fake_tls_none;              // no memory for one
void fake_tls_reset(void);
void fake_tls_gives(tls_conn_t *c, const char *s);
extern size_t fake_wiped;              // bytes, by keyprov_wipe(), which is here too
void fake_tls_fails(tls_conn_t *c, const char *why);

#endif
