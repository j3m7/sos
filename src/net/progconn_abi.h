// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A program's calls on connections (progconn.h, docs/design/program-net.md §2). The numbers and structures
// are a promise, as the others are (native/abi.h): a structure begins with its size and grows only at its end,
// and then the size it has today must still be taken.
// No SOS header is needed, since the programs' own library has a copy of this file.

#ifndef SOS_PROGCONN_ABI_H
#define SOS_PROGCONN_ABI_H

#include <stddef.h>
#include <stdint.h>

enum {
    SOS_CALL_CONNECT = 41,              // from, bytes (sos_connect_t): a handle, at once; the opening goes on
    SOS_CALL_START_TLS = 42,            // handle, 0, 0, after SOS_CONN_CLEAR_FIRST: 0; the handshake goes on
    SOS_CALL_CONN_INFO = 43,            // handle, to, bytes (sos_conn_info_t): how many
    SOS_CALL_POLL = 44,                 // list, how many, ms at most: how many are ready, 0 when the time is over
    SOS_CALL_SECRET_SEND = 45,          // from, bytes (sos_secret_send_t): 0 once taken, and sent as a write is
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
#define SOS_CONN_CERT_KNOWN      4u     // subject, issuer and cert_not_after are the server certificate's
#define SOS_CONN_UNTRUSTED       8u     // it failed for want of a trusted root: approving untrusted_issuer's may help

// The texts have their zero. They come from outside: one line each, but not made safe for a terminal otherwise.
typedef struct {
    uint32_t bytes;                     // of this structure that the firmware filled
    uint16_t state;
    uint16_t flags;
    char error[128];
    char subject[64];
    char issuer[128];
    // From here on since 2027-01: an older firmware fills 328 bytes.
    int64_t cert_not_after;             // since 1970, UTC; 0: not known
    uint32_t handshake_ms;
    uint32_t zero;
    char untrusted_issuer[128];         // empty if it couldn't be read
} sos_conn_info_t;

// One of the user's secrets (`secret add`) into a connection, with text of the program's around it. The program isn't
// given it. Once for a connection, over TLS, to a server the secret is for. -SOS_EAGAIN: a write is still on its
// way or the handshake isn't over (or the certificate's dates weren't checked, which no program's connection gets
// to: while the clock isn't set it fails). -SOS_EACCES: a connection without TLS, or another server. -SOS_EBUSY: this connection had
// one. -SOS_ENOENT: no such secret. -SOS_EIO: the connection is over, or the secret can't be read any more.
#define SOS_SECRET_RAW    1u            // sos_secret_send_t.form
#define SOS_SECRET_BASE64 2u            // the three together, encoded
#define SOS_SECRET_TEXT   512u

typedef struct {
    uint32_t bytes;                     // of this structure. More than the firmware knows must be zero
    int32_t handle;
    uint32_t form;
    char name[32];                      // with its zero
    uint16_t before, after;             // bytes of each in `text`, one behind the other
    uint8_t text[SOS_SECRET_TEXT];
} sos_secret_send_t;

#define SOS_POLL_READ   1u              // want and got: a read has bytes, the end or an error to give
#define SOS_POLL_WRITE  2u              // a write would be taken, and all before it is on its way
#define SOS_POLL_FAILED 4u              // got only, always told: the connection failed
#define SOS_POLL_MAX    8               // in one call
#define SOS_POLL_FOREVER UINT32_MAX     // ms
#define SOS_POLL_KEYS   (-1)            // a handle, with SOS_POLL_READ alone: the open screen has keys to give
                                        // (SOS_CALL_SCREEN_KEY). Without a screen -SOS_EBADF
#define SOS_POLL_INPUT  0               // the same, for the pipe that comes into the program: a read of file 0 has bytes, the end or
                                        // an error to give, and doesn't wait. Without a pipe -SOS_EBADF. Once it has ended, always
#define SOS_POLL_LINE   96              // the same, for the command line that the program runs (SOS_CALL_RUN): it is over. Without one -SOS_EBADF

typedef struct {
    int32_t handle;
    uint16_t want, got;
} sos_poll_t;

_Static_assert(sizeof(sos_connect_t) == 76 && offsetof(sos_conn_info_t, cert_not_after) == 328 && sizeof(sos_conn_info_t) == 472 && sizeof(sos_poll_t) == 8 &&
               sizeof(sos_secret_send_t) == 560,
               "a promise to programs");

#endif
