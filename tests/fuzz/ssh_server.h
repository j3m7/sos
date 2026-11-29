// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// An SSH server as the board runs one, for the SSH fuzz targets and for recording what real
// clients send (#296): wolfSSH built with the firmware's settings (tests/wolfssh_host), set up
// the way pico-sshd sets it up (src/ssh/pico-sshd/server.c): the same banner and version string,
// public-key login only with at most 6 tries, a shell allowed, exec refused, and the "sftp"
// subsystem only on the first channel while logging in; after login, the same worker and
// wolfSSH_SFTP_read() loops. The callbacks are copies of pico-sshd's behaviour, not its code
// (server.c needs lwIP); #296 phase 4 is a harness for server.c itself.
//
// Everything a connection draws from the RNG is fixed: the host key is made from one seed and
// each connection starts from another (tests/wolfssh_host/seed.h). So the bytes a client sent,
// recorded (tests/fuzz/ssh_record.c), replay here to the same point: the server makes the same
// key-exchange values, the client's signature over the session still verifies, and the
// session goes on as it did.
//
// Trusted user keys: tests/fuzz/keys/user-INSECURE-{ed25519,ecdsa} (public in the repository on
// purpose: they open nothing but this harness).

#ifndef SOS_FUZZ_SSH_SERVER_H
#define SOS_FUZZ_SSH_SERVER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssh/ssh.h>

#include "ssh_replay.h"

typedef struct {
    // The connection's input and output, as wolfSSH's I/O callbacks: bytes, or
    // WS_CBIO_ERR_WANT_READ (nothing now) / WS_CBIO_ERR_CONN_CLOSE (the client is gone).
    WS_CallbackIORecv recv;
    WS_CallbackIOSend send;
    void *io_ctx;
    // Called with what a shell session's channel delivers (may be NULL).
    void (*shell_data)(void *io_ctx, const uint8_t *data, size_t len);
    // Stop when a call wants input and recv has none (fuzzing: the input is all there is);
    // otherwise recv blocks and only a closed connection ends the session (recording).
    bool stop_when_idle;
    // Start where a client has just logged in, with the keys still "none": recv gives the
    // packets after login in the clear (channel open, requests, data). wolfSSH's transport
    // reads them as it reads the first packets of any connection, before NEWKEYS.
    bool logged_in;
} ssh_conn_t;

// Serve one connection from start to end, on a fresh card (memcard.h).
ssh_served_t ssh_server_serve(const ssh_conn_t *conn);

#endif
