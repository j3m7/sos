// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// For the tests of the SSH client (src/ssh/sshc.c): tls_open_plain()'s calls over a socket, the
// clock, and two servers to talk to: OpenSSH's sshd, started on a loopback port with keys and
// settings of its own in a new directory, and wolfSSH's, in this process over a socket pair, for
// what an ordinary user's sshd can't show (a password).

#ifndef SOS_SSHC_RIG_H
#define SOS_SSHC_RIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "ssh/sshc.h"

extern uint64_t rig_skip_us;            // added to the clock
extern size_t rig_heap_free;            // what heap_free() and heap_largest_free() say
extern size_t rig_write_max;            // the most a tls_write() takes (0: whatever the socket does)
extern bool rig_write_stuck;            // tls_write() takes nothing
extern size_t rig_read_total;           // bytes tls_read() gave
extern unsigned rig_open;               // connections open now
extern FILE *rig_record;                // what the server sends is written here too
void rig_use_fd(int fd);                // the next connection is this one, not a new TCP one

// --- sshd ---
extern char rig_dir[256];               // its directory: host_ed25519, host_ecdsa (.pub), authorized_keys
// Start it, with `extra` lines in its settings. False: no sshd here (the test is skipped). It is
// stopped, and its directory removed, by rig_sshd_stop() or at exit.
bool rig_sshd_start(const char *extra);
void rig_sshd_stop(void);
extern uint16_t rig_port;
const char *rig_user(void);             // who can log in to it
void rig_authorize(const uint8_t pub[SSHC_KEY_LEN]);
size_t rig_host_blob(const char *name, uint8_t *out, size_t cap);   // from <name>.pub

// --- wolfSSH's server ---
typedef struct {
    const char *password;               // NULL: doesn't take one
    const uint8_t *key;                 // the blob it takes (SSHC_BLOB_LEN bytes); NULL: no keys
    bool both;                          // wants the key and then the password
} rig_login_t;
// Starts one and gives it to the next connection.
void rig_server_start(const rig_login_t *l);
void rig_server_step(void);             // let it work; harmless when none runs
void rig_server_stop(void);
struct WOLFSSH *rig_server(void);       // the session itself, for what a test does with it
void rig_server_close_channel(void);    // without the end of its output first
void rig_server_exit(uint32_t status);   // of the command
void rig_server_new_key(void);          // another host key from the next exchange of keys on
extern bool rig_server_bad_signature;   // the next one's proof of its key is wrong
extern unsigned rig_server_errors;      // error output it sends once logged in to (<= 3000 bytes)
extern unsigned rig_passwords, rig_logins;      // passwords it was sent, logins it took
extern uint8_t rig_server_blob[SSHC_BLOB_LEN];  // its host key
extern char rig_server_user[80];                // the name it was sent, "" before that

#endif
