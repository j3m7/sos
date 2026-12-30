// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_SSHD_H
#define SOS_SSHD_H

#include <stdbool.h>
#include <stdint.h>

#include "shell/shell.h"

// A shell session's buffers, allocated at its login and held for its life (#1459).
// Input, decrypted but not read by the shell yet: more of it waits in wolfSSH's channel buffer
// (SOS_SSH_WND_INITIAL), and the client's window makes the rest wait there.
// Output, not handed to wolfSSH yet. Input is held back while less than half of it is free, but one
// command may then print more than that half at once (`help`: 7.5 KB), and what finds no room for
// half a second is dropped. So this one is large enough for `help` on a link that stands still for
// a moment (tests/test_sshd_write_wait.c); with 4 KB or 6 KB its end was lost.
#define SSHD_SHELL_IN_BUF  1024
#define SSHD_SHELL_OUT_BUF 8192

// Start the SSH server on port 22 with the given host key (DER), accepting up to
// SOS_SSH_MAX_SESSIONS concurrent sessions. Each session gets its own shell instance; sessions
// are not part of the global stdio console. A shell whose connection drops while it has
// something worth keeping is detached instead of ended (ssh/detach.h). Server messages go to the
// system log. Only public-key login is accepted, and the login name selects the user: it must be
// root or a user of the settings, with the key listed for it (ssh/ssh_login.h).
// Does nothing if already running.
bool sshd_start(const uint8_t *hostkey, uint32_t hostkey_len);

bool sshd_running(void);

// Stop serving: every session is ended and the listener closed. sshd_start() starts it again,
// with whatever host key it is then given. For when the host key in use must not be used any
// more (the board's owner secret was destroyed).
void sshd_stop(void);

// Before a restart (core/restart.h), outside every shell's step, again and again: tells each session's
// client `why` and starts closing it, as `logout` does, a login that has just finished included, and
// serves the connections. True while a session is still to close. Shells stay until sshd_poll().
bool sshd_end_all(const char *why);

// The host key's fingerprint ("SHA256:..."), once started.
const char *sshd_host_fingerprint(void);

// "SHA256:<base64>" fingerprint of an SSH wire-format public key, as ssh-keygen -l shows it.
void sshd_fingerprint(const uint8_t *blob, uint32_t len, char *out, size_t out_len);

// Serve the SSH session's shell: starts a fresh shell for each new login and processes its
// input. Never blocks; call regularly from the main loop.
void sshd_poll(void);

// Print host key fingerprint, server statistics and the active sessions to the given shell
// (the caller's own session is marked with '*'), then the detached shells (what they run is
// shown to the console and to the key that owns them).
void sshd_status(shell_t *sh);

// `attach [d<n> | <n>]` (docs/design/ssh-detach.md): with no argument, list the detached shells
// of the caller's login key and its other sessions that have something to keep; d<n> attaches a
// detached shell, <n> takes over session n. The caller's shell is replaced once its pass has
// returned (sshd_poll). SSH sessions only.
void sshd_attach(shell_t *sh, const char *arg);
// Tab's values for `attach`: those labels, with the command each one runs.
void sshd_attach_values(shell_t *sh, shell_value_fn fn, void *arg);
// `logout <n> | d<n>`: root ends SSH session n (a shell's or SFTP's) or detached shell d<n>, by the
// numbers sshd_status() lists. It ends at the next sshd_poll(), its jobs with it, never detached.
void sshd_logout(shell_t *sh, const char *arg);
// For `who`: one line per detached shell, by name.
void sshd_who_detached(shell_t *sh);
// The number it gives a detached shell (1 for "d1"); 0: it is none.
unsigned sshd_detached_number(const shell_t *sh);

// What `ssh` shows, as values (for Lua's sos.ssh.status()). False if the server isn't running.
typedef struct {
    const char *fingerprint;    // "SHA256:..."
    const char *key_type;       // "ssh-ed25519"
    unsigned sessions, max_sessions;
    uint32_t refused_busy, refused_penalty, dropped_stale, logins;
    unsigned detached;          // detached shells (ssh/detach.h)
} sshd_info_t;
bool sshd_info(sshd_info_t *info);

// Session `i` (0 .. max_sessions - 1), if one is open there: who and from where, its state, and
// for how long. False for a free slot.
typedef struct {
    char login[40];             // room for pico-sshd's 32 characters
    char address[48];           // "192.168.1.79:50362"
    const char *state;
    bool sftp;
    uint32_t seconds;
} sshd_session_info_t;
bool sshd_session(unsigned i, sshd_session_info_t *info);

// The connection behind this shell: the client's address, the one of ours it came to (both as
// numbers, 10.0.0.1 is 0x0a000001), and when it was accepted. False: the shell isn't on one now.
bool sshd_client(const shell_t *sh, uint32_t *from, uint32_t *to, uint64_t *since_us);

#endif
