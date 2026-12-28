// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A program's calls on connections (progconn.h, docs/design/program-net.md §2). PROVISIONAL: in test builds
// only, until two programs have used each call; then they are a promise as the others are (native/abi.h).
// No SOS header is needed, since the programs' own library has a copy of this file.

#ifndef SOS_PROGCONN_ABI_H
#define SOS_PROGCONN_ABI_H

#include <stddef.h>
#include <stdint.h>

enum {
    SOS_CALL_CONNECT = 41,              // from, bytes (sos_connect_t): a handle, at once; the opening goes on
    SOS_CALL_START_TLS = 42,            // handle, after SOS_CONN_CLEAR_FIRST: 0; the handshake goes on
    SOS_CALL_CONN_INFO = 43,            // handle, to, bytes (sos_conn_info_t): how many
    SOS_CALL_POLL = 44,                 // list, how many, ms at most: how many are ready, 0 when the time is over
    // 45: a secret into a connection, not there yet.
    SOS_CALL_RANDOM = 46,               // to, bytes: how many, SOS_RANDOM_MAX at most
};

// SOS_CALL_READ, _WRITE and _CLOSE take a connection's handle too, which is never a file's number. The first two
// don't wait: -SOS_EAGAIN is "not now", for SOS_CALL_POLL to wait for. A read of 0 is the server's own, clean
// end; -SOS_EIO is a connection that failed or was cut short, after what had come before (512 bytes of it, when it was a
// write that failed). A write's bytes are
// taken whole and sent later: that they were taken isn't that they arrived. A close waits a moment for them.
// After the server's end nothing can be written: -SOS_EIO.
#define SOS_CONN_FIRST 64               // the lowest handle; nothing else is to be made of the number
#define SOS_CONN_MAX   2                // open at once
#define SOS_RANDOM_MAX 256u

// sos_connect_t.flags: one of them.
#define SOS_CONN_TLS         1u         // TLS from the start
#define SOS_CONN_CLEAR_FIRST 2u         // in the clear until SOS_CALL_START_TLS
#define SOS_CONN_PLAIN       3u         // in the clear for good

#define SOS_CONN_TIMEOUT_MAX 120000u    // ms

typedef struct {
    uint32_t bytes;                     // of this structure. More than the firmware knows must be zero
    uint16_t port;
    uint16_t flags;
    uint32_t timeout_ms;                // lookup, connect and handshake together: 1 to SOS_CONN_TIMEOUT_MAX.
                                        // With SOS_CONN_CLEAR_FIRST what is said before the handshake too
    char host[64];                      // a name or an address, with its zero
} sos_connect_t;

enum {                                  // sos_conn_info_t.state
    SOS_CONN_OPENING = 1,
    SOS_CONN_CLEAR,                     // connected, waiting for SOS_CALL_START_TLS
    SOS_CONN_HANDSHAKE,
    SOS_CONN_READY,
    SOS_CONN_ENDED,                     // by the server, cleanly. There may be bytes to read yet
    SOS_CONN_FAILED,                    // `error` says why. The same
};

#define SOS_CONN_IS_TLS12        1u     // sos_conn_info_t.flags
#define SOS_CONN_DATES_UNCHECKED 2u     // the certificates' dates weren't checked: the clock isn't set
#define SOS_CONN_CERT_KNOWN      4u     // subject and issuer are the server certificate's

// The texts have their zero. They come from outside: one line each, but not made safe for a terminal otherwise.
typedef struct {
    uint32_t bytes;                     // of this structure that the firmware filled
    uint16_t state;
    uint16_t flags;
    char error[128];
    char subject[64];
    char issuer[128];
} sos_conn_info_t;

#define SOS_POLL_READ   1u              // want and got: a read has bytes, the end or an error to give
#define SOS_POLL_WRITE  2u              // a write would be taken, and all before it is on its way
#define SOS_POLL_FAILED 4u              // got only, always told: the connection failed
#define SOS_POLL_MAX    8               // in one call
#define SOS_POLL_FOREVER UINT32_MAX     // ms

typedef struct {
    int32_t handle;
    uint16_t want, got;
} sos_poll_t;

_Static_assert(sizeof(sos_connect_t) == 76 && sizeof(sos_conn_info_t) == 328 && sizeof(sos_poll_t) == 8,
               "a promise to programs");

#endif
