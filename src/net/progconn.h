// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The connections of a program on core 1, on core 0 (docs/design/program-net.md §7): to tls/tls.h what
// files/openfiles.h is to the file layer. Requests and answers have that one's form. Whoever passes a request on
// may have checked it; nothing here relies on that. No pointer comes with one, and no mailbox, core or shell is
// known here. Core 0's main loop only; tested on the host.

#ifndef SOS_NET_PROGCONN_H
#define SOS_NET_PROGCONN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "files/openfiles.h"
#include "net/progconn_abi.h"
#include "tls/tls.h"

#define PROGCONN_AHEAD 512u             // bytes read before they are asked for
#define PROGCONN_CLOSE_US 2000000u      // a close waits this long for the last write to go out
#define PROGCONN_SECRET   256u          // the longest secret and its zero

// The program's user's secret `name` for this server, a C string: 0, or -SOS_E* and `out` zeroed.
typedef int32_t (*progconn_secret_fn)(void *of, const char *name, const char *host, uint16_t port,
                                      char out[PROGCONN_SECRET]);

typedef struct {
    tls_conn_t *c;                      // NULL: free
    uint64_t close_by;                  // a close waits; 0: none
    // SOS_CALL_POLL has to know whether there is something to read, and TLS can say so only by reading.
    uint32_t ahead_at, ahead_len;
    // The program's last write until it is out. TLS wants a write that didn't fit again with the same bytes, which
    // a program can't be relied on for.
    uint32_t out_at, out_len;
    uint8_t *line;                      // it is this and not in `out`: a secret with its text, in SRAM, wiped after
    uint8_t ahead[PROGCONN_AHEAD];
    uint8_t out[SOS_IO_MAX];
    char host[sizeof((sos_connect_t *)0)->host];
    uint16_t port;
    bool secret_sent;
} progconn_one_t;

// One program's. All zero: none open.
typedef struct {
    progconn_secret_fn secret;          // NULL: there are none
    void *secret_of;                    // its first argument
    bool root;                          // the program is root's
    progconn_one_t one[SOS_CONN_MAX];
    enum { PROGCONN_NO_SCREEN, PROGCONN_NO_KEYS, PROGCONN_KEYS } keys;      // the caller's to keep before a serve
    enum { PROGCONN_NO_PIPE, PROGCONN_NO_INPUT, PROGCONN_INPUT } input;     // ... and this
    enum { PROGCONN_NO_LINE, PROGCONN_LINE_RUNS, PROGCONN_LINE_OVER } line;             // ... and this (native/progrun.h)
    bool waiting;                       // SOS_CALL_POLL, until `until`
    uint64_t until;
} progconn_t;

// Whether the request is one of these: 41 to 45, or a read, write or close of such a handle.
bool progconn_takes(const openfiles_req_t *req);

// Serve such a request; as openfiles_serve(), with SOS_IO_MAX bytes at `data`. The requests:
//
//   connect       -                 a sos_connect_t        start_tls   handle
//   conn_info     handle, bytes                            poll        ms         the sos_poll_ts; they are
//   read          handle, bytes                                                   the answer's data too
//   write         handle            the bytes              close       handle
//   secret_send   -                 a sos_secret_send_t
//
// False: not finished, call it again with the same request after the next wake of the network, and no later than
// *due.
bool progconn_serve(progconn_t *p, const openfiles_req_t *req, uint8_t *data, uint64_t now_us,
                    openfiles_ans_t *ans, uint64_t *due);

// Every pass while the program runs: the openings go on, and what was written goes out.
void progconn_tick(progconn_t *p);

// The program is over: its connections are closed, what they hadn't sent is dropped.
void progconn_end(progconn_t *p);

#endif
