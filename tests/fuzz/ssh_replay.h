// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Replaying a client's bytes into the fuzz targets' SSH server (ssh_server.h), without wolfSSH's
// headers: they bring FatFs's DIR (wolfSSH's FatFs port), which <dirent.h> users can't have.

#ifndef SOS_FUZZ_SSH_REPLAY_H
#define SOS_FUZZ_SSH_REPLAY_H

#include <stddef.h>
#include <stdint.h>

// How far a connection got.
typedef enum {
    SSH_SERVED_NONE,        // the server accepted no key
    SSH_SERVED_AUTH,        // a key was accepted (signature verified), but no session followed
                            // (the client asked only for what is refused: exec, say)
    SSH_SERVED_LOGIN,       // logged in to a shell
    SSH_SERVED_SFTP,        // logged in to the SFTP subsystem
} ssh_served_t;

// Once per process: wolfSSH, the host key, the server's context.
void ssh_server_init(void);

// One connection whose client sent exactly `data`; what the server sends is dropped.
ssh_served_t ssh_server_replay(const uint8_t *data, size_t size);

// One connection that starts logged in (ssh_conn_t.logged_in): `data` is the messages a client
// sends after login, each a big-endian 16-bit length and that many bytes of message (its type
// byte first); each is sent as an SSH packet in the clear. A short last one is dropped.
ssh_served_t ssh_server_replay_logged_in(const uint8_t *data, size_t size);

#endif
