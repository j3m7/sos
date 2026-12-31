// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// An outgoing SSH connection (docs/design/ssh-client.md): wolfSSH's client over tls_open_plain()'s
// TCP. No shell in it: its user polls it, and answers when it asks. Main loop only, never waits.
//
//     sshc_t *c = sshc_open(&opts, &err);
//     each pass: switch (sshc_poll(c))
//         SSHC_HOSTKEY    the server has proved it holds sshc_host_key(): look it up, ask, and
//                         sshc_host_key_accept(), or close. Nothing is read or sent meanwhile,
//                         and the user's name hasn't been sent yet.
//         SSHC_PASSWORD   the server wants a password: sshc_password().
//         SSHC_READY      the channel is open: sshc_read(), sshc_write().
//         SSHC_CLOSED     it is over in order, and all of it was read.
//         SSHC_FAILED     sshc_error().
//     sshc_close(c), however it ends.

#ifndef SOS_SSHC_H
#define SOS_SSHC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ssh/sshc_key.h"
#include "ssh/sshc_target.h"

typedef enum {
    SSHC_CONNECTING,
    SSHC_HOSTKEY,
    SSHC_PASSWORD,
    SSHC_READY,
    SSHC_CLOSED,
    SSHC_FAILED,
} sshc_state_t;

typedef enum {
    SSHC_EXEC,              // run `command`
    SSHC_SFTP,              // the "sftp" subsystem
    SSHC_SHELL,             // the user's shell, on a terminal
} sshc_what_t;

#define SSHC_PASSWORD_TRIES 3
#define SSHC_PASSWORD_MAX   128
#define SSHC_COMMAND_MAX    255
// What a session takes at its peak, a transfer: wolfSSH's session, its channel's window and packet
// buffers, the TCP receive buffer and the command's own.
#define SSHC_HEAP_NEEDED    (100 * 1024)
// Its largest single block: the channel's 16 KB window.
#define SSHC_BLOCK_NEEDED   (18 * 1024)

typedef struct {
    const sshc_target_t *to;
    const char *user;               // the login name; copied, as the rest
    bool root;                      // who asks is root: the connection is TLS_ROOT
    const char *algos;              // host key types to offer (known_algos())
    sshc_what_t what;
    const char *command;            // SSHC_EXEC
    const char *term;               // SSHC_SHELL: the terminal's type (a literal) and size
    unsigned cols, rows;
    const uint8_t *pub;             // the user's public key (SSHC_KEY_LEN bytes), or NULL: none
    // The private half of it, asked for as the server wants its signature: NULL, or why not. Kept
    // only until the request is signed.
    const char *(*seed)(void *arg, uint8_t seed[SSHC_KEY_LEN]);
    void *seed_arg;
    bool no_password;               // nobody to ask: a server that wants one is an error
} sshc_opts_t;

typedef struct sshc sshc_t;

// NULL if a session may start with `heap_free` bytes free, `heap_largest` in one block, and
// `reserve` to be left (heap_reserve()); else why not. sshc_open() asks it too.
const char *sshc_admit(size_t heap_free, size_t heap_largest, size_t reserve);

// NULL if it can't start, with why in *err.
sshc_t *sshc_open(const sshc_opts_t *o, const char **err);
sshc_state_t sshc_poll(sshc_t *c);
// More came than one poll takes: poll again without waiting for the network.
bool sshc_more(const sshc_t *c);
// When it must be polled at the latest (its deadline); 0: no limit.
uint64_t sshc_deadline_us(const sshc_t *c);
void sshc_close(sshc_t *c);         // NULL is fine

const uint8_t *sshc_host_key(const sshc_t *c, size_t *len);
void sshc_host_key_accept(sshc_t *c);
// The password (copied, wiped once sent), and which try it is, from 1.
void sshc_password(sshc_t *c, const char *pw);
unsigned sshc_password_try(const sshc_t *c);

// Up to `len` bytes the server sent: the count, 0 for none now. *err_out: they are its error
// output. After the end, 0 (sshc_poll() says so).
size_t sshc_read(sshc_t *c, void *buf, size_t len, bool *err_out);
// Goes on without anyone to read: what comes is kept as far as the server may send, and
// sshc_poll() finds out when the session ends (what wasn't read by then is lost).
void sshc_pump(sshc_t *c);
// Since when the session has been quiet: nothing of its data came or went. 0: the server has filled
// the window and waits for sshc_read(), so something there still has output.
uint64_t sshc_quiet_us(const sshc_t *c);
size_t sshc_read_err(sshc_t *c, void *buf, size_t len);     // only the error output that is here
// How many of them it took, 0 for none now.
size_t sshc_write(sshc_t *c, const void *buf, size_t len);
void sshc_eof(sshc_t *c);           // no more input for the command (after the last write)

// The terminal's new size, sent once it may be (not while new keys are agreed). `redraw`: with
// another size before it, so that a program there draws again though it is the same.
void sshc_resize(sshc_t *c, unsigned cols, unsigned rows, bool redraw);

// The command's exit status; -1 when the server gave none.
int sshc_exit_status(const sshc_t *c);
// How the login went, once SSHC_READY: "key", "password" or "none".
const char *sshc_login(const sshc_t *c);
const char *sshc_error(const sshc_t *c);

#endif
