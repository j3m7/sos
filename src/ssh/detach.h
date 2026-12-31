// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_DETACH_H
#define SOS_DETACH_H

// Detached SSH shells (docs/design/ssh-detach.md): a shell whose connection dropped while it had
// something worth keeping goes on running here, writing into a ring, until a new login with the
// same user with the same key attaches to it. No pico-sdk or wolfSSH in here: sshd.c does the session side, and
// tests/test_ssh_detach.c drives this on the host. Time is passed in, in microseconds.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "shell/shell.h"

#ifndef SOS_SSH_MAX_DETACHED
#define SOS_SSH_MAX_DETACHED 2      // detached shells at once
#endif
#define SSH_DETACH_RING 4096        // output kept per detached shell (the newest)
#define SSH_DETACH_KEEP_US (30ull * 60 * 1000000)  // an idle detached shell is freed after this
#define SSH_DETACH_BUDGET 2048      // output per pass for a detached shell (as for a session)
#define SSH_KEY_BLOB_MAX 128        // pico-sshd's SSH_AUTH_KEY_MAX

// An SSH session's shell, attached (slot >= 0) or detached (slot < 0). Allocated by sshd.c under
// HEAP_SHELL, zeroed. Never moved while allocated: Lua, chat and the pipe keep &sh.
typedef struct {
    shell_t sh;                     // first
    uint8_t key[SSH_KEY_BLOB_MAX];  // the login key (SSH wire format): only it may attach...
    uint16_t key_len;
    uint16_t uid;                   // ...and only as this user (the login name), docs/design/users.md §5.4
    char who[48];                   // the user with its slot ("alice/2"), for listings and the log
    char from[48];                  // the address of the last connection, "192.168.1.79"
    int slot;                       // the session slot serving it; -1 = detached
    uint64_t detached_us;           // when it was detached
    uint64_t idle_us;               // detached and idle (no job, nothing typed ahead) since; 0 = not
    char *ring;                     // detached output, SSH_DETACH_RING bytes; NULL while attached
    size_t ring_start, ring_len;    // oldest byte, bytes held
    size_t ring_dropped;            // bytes overwritten since detaching
    char dropped_last;              // the newest of them ('\n': the ring starts on a whole line)
    uint32_t pass_output;           // output this pass, while detached (SSH_DETACH_BUDGET)
    bool exec;                      // runs one command (`ssh board <command>`): never kept, nor taken over
    bool logged_out;                // ran `exit`/`logout` while detached: freed on the next pass
    bool ended;                     // root ended it (`logout <n>`): freed on the next pass, attached or not
} ssh_shell_t;

// How sshd frees a shell (shell_end(), chat, Lua, the heap), and why, for the log. Set once
// before anything is detached; detach_poll() and detach_shell() call it.
typedef void (*ssh_shell_free_fn)(ssh_shell_t *s, const char *reason);
void detach_set_free(ssh_shell_free_fn fn);

// Who a detached shell is, for the record of changes (shell_io_t.identity): sshd.c says, as it does
// for a shell with a session.
void detach_set_identity(void (*fn)(const shell_t *sh, char *out, size_t len));

// Whether this login is s's: the same user and the same key. A key listed for two users
// attaches to neither's shells but its own user's (docs/design/users.md §5.4).
bool detach_login_matches(const ssh_shell_t *s, uint16_t uid, const uint8_t *key, size_t len);

// The shell is worth keeping when its connection drops (design §2): a job runs (a full-screen
// program included), input typed ahead waits, or a question is open.
bool detach_wanted(const ssh_shell_t *s);

// Detach s, an attached shell whose connection is gone (the caller has unregistered it from chat
// and no longer polls it from its slot): give it a free entry, freeing the oldest idle detached
// shell when all are taken, allocate its ring and point it at the detached channel. False, with s
// untouched and *why set ("no room": every entry holds a shell that is still busy; "out of
// memory"; "not set up": detach_set_free() was never called), when it can't be detached: the
// caller ends it as before.
bool detach_shell(ssh_shell_t *s, uint64_t now, const char **why);

// Detached shell n (0 .. SOS_SSH_MAX_DETACHED - 1), labelled d<n+1> in listings; NULL if free.
ssh_shell_t *detach_get(unsigned n);
unsigned detach_count(void);

// Attach detached s to a new channel on `slot`: take it out of the detached table, rebind it
// (shell_rebind(): its job, question, typed-ahead input and history stay), say what it is, replay
// the ring from its first whole line (with a note of what was dropped), free the ring and redraw
// the input line. A full-screen program instead gets KEY_ATTACHED and redraws itself; its ring
// is dropped unread. The caller frees the slot's previous shell first and registers s with chat
// after.
void detach_attach(ssh_shell_t *s, const shell_io_t *io, void *ctx, int slot, uint64_t now);

// Once a pass: step each detached shell (its output budget reset first), then free those that
// ran logout, those whose key `listed` no longer accepts for their user (the key was deleted, or
// taken off that user, or the user was), and those idle for SSH_DETACH_KEEP_US.
void detach_poll(uint64_t now, bool (*listed)(uint16_t uid, const uint8_t *key, size_t len),
                 bool (*may_sudo)(const uint8_t *key, size_t len));

// Free every detached shell (sshd_stop()).
void detach_free_all(const char *reason);

// What a shell is doing, for listings: "running", "idle", "question open".
const char *detach_state(const ssh_shell_t *s);

// The channel detached shells write to (exposed for tests).
extern const shell_io_t detach_io;

#endif
