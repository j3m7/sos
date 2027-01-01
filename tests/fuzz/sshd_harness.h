// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// pico-sshd's real server.c, with real wolfSSH behind it and the fake lwIP under it
// (fake_lwip.h), set up as src/ssh/sshd.c sets it up: 3 sessions, 4096/8192-byte buffers, a fixed
// Ed25519 host key, 6 auth tries, fixed randomness (docs/design/sshd-server-fuzz.md). The ssh,
// sftp and sshd_tcp fuzz targets all drive it with scripts of TCP events (fuzz_sshd_tcp.c's
// header has the format).
//
// sh_end() checks, beyond ASan/UBSan/LSan and the fake's rules, that the server comes to rest with
// nothing arriving, that every slot is given back once the clients hang up and the timeouts
// pass, and that taking the server down leaves no pcb or pbuf behind; it aborts otherwise.

#ifndef SOS_FUZZ_SSHD_HARNESS_H
#define SOS_FUZZ_SSHD_HARNESS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fake_lwip.h"

// Start states (wolfSSH_new() wrapped): fresh; keyed (key exchange skipped, user auth in the
// clear); logged in (channels and SFTP in the clear). In the last two, data events are records
// of [u16 length][SSH message], framed as plaintext packets.
enum { SH_FRESH, SH_KEYED, SH_LOGGED_IN, SH_START_N };

// How far a session got: none; a key accepted and its signature verified, but no session;
// logged in to a shell; to SFTP.
enum { SH_NONE, SH_AUTH, SH_LOGIN, SH_SFTP };

void sh_begin(int start);                       // a fresh server, listening
void sh_event(const uint8_t **d, size_t *n);    // one event of a script, consumed from *d
void sh_end(void);                              // the checks, then the server taken down
int sh_reached(void);                           // SH_NONE..SH_SFTP, since sh_begin()
fake_conn_t *sh_conn(unsigned i);               // the script's connection i (0..3), or NULL
// For lifecycle tests (tests/test_sshd_lifecycle.c): one service pass (interrupt point, server,
// application); and the server taken down as it is, connections open, with no checks, as
// sshd_stop() does (#485). sh_end() must not follow sh_destroy().
void sh_pass(void);
extern bool sh_reads_nothing;            // the shell's command leaves its input alone; sh_begin() clears it
void sh_destroy(void);
// `ssh host <command>` isn't ended by the application, for a test that writes for it. sh_begin(): off.
void sh_command_stays(bool stays);
struct ssh_server_t *sh_server(void);           // the server sh_begin() started
// The stack room server.c sees (core/stackmon.h's stackmon_room()): SIZE_MAX (plenty) until a
// test sets less; sh_begin() puts it back.
void sh_stack_room(size_t room);

#endif
