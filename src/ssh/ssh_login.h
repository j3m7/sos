// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_SSH_LOGIN_H
#define SOS_SSH_LOGIN_H

// Who may log in over SSH (docs/design/users.md §5): the login name selects the user, and the key
// must be listed for that user. The decision alone, in pure C over the configuration, so the
// host tests run every case; sshd.c asks it at the offer and again where the signature has been
// verified.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/config.h"

#define SSH_LOGIN_KEY_MAX 128       // pico-sshd's SSH_AUTH_KEY_MAX: what a session's record holds

typedef enum {
    SSH_LOGIN_OK,
    SSH_LOGIN_NO_USER,              // the name is empty, too long, or no user's
    SSH_LOGIN_KEY_NOT_LISTED,       // a user, but this key isn't listed for it
    SSH_LOGIN_KEY_TOO_LONG,         // more than a session's record holds: it can't be recorded
} ssh_login_result_t;

// May a client that gave `name` (name_len bytes: wolfSSH gives a length and no terminator) log in
// with `key`? On SSH_LOGIN_OK *uid (if not NULL) is the user. The name is compared whole: a
// prefix or an extension of a user's isn't that user, and a NUL inside it ends nothing.
ssh_login_result_t ssh_login_check(const sos_config_t *cfg, const uint8_t *name, size_t name_len,
                                   const uint8_t *key, size_t key_len, uint16_t *uid);

// Why a login is refused, for the auth log ("no such user", "key not listed for that user", ...).
const char *ssh_login_why(ssh_login_result_t r);

// Is a login made as `uid` with `key` still allowed: a key (key_len > 0) that is still listed for
// that user? What keeps a session, shell or SFTP, alive (docs/design/users.md §5.3).
bool ssh_login_valid(const sos_config_t *cfg, uint16_t uid, const uint8_t *key, size_t key_len);

// May a session of this key use `sudo` now: is it listed for root, or marked "may sudo"
// (docs/design/sudo.md §4.1)?
bool ssh_login_may_sudo(const sos_config_t *cfg, const uint8_t *key, size_t key_len);

// What a login that is otherwise valid may still be refused for, decided once the user is known
// (docs/design/permissions.md §8 and §11).
typedef enum {
    SSH_ADMIT_OK,
    SSH_ADMIT_LAST_FOR_ROOT,        // the last session is kept for root
    SSH_ADMIT_SHELL_FOR_ROOT,       // the last of the shells' places is kept for root
    SSH_ADMIT_SHELLS_FULL,          // the shells' places are all taken
    SSH_ADMIT_SFTP_FULL,            // SFTP's places are all taken
    SSH_ADMIT_NO_CRED,              // no credential record for this user, and no room for one
} ssh_admit_t;

// May a login be admitted? `root`: the user holds root's credential (FS_CRED_ROOT, never uid 0
// written out). `has_cred`: the user has a credential record of their own (files_cred_own()).
// `ordinary_held`: the sessions other ordinary (non-root) users hold, shell or SFTP, a detached
// shell holding none (it has no slot). Ordinary users hold at most max_sessions - 1 of the
// max_sessions; root alone takes the last, and root's own sessions do not count against the
// users: three of root's are fine, the users' limit stays 2 whoever else is logged in.
ssh_admit_t ssh_login_admit(bool root, bool has_cred, unsigned ordinary_held, unsigned max_sessions);

// The same over a board's slots: `ordinary[k]` says slot k holds a session of an ordinary user
// (n slots; sshd.c fills it from the sessions logged in or past the key check). `self` is the
// slot being admitted and is not counted; a `self` >= n means no slot yet (the login is still
// being verified). The one place the count is made, so the tests run what the board runs.
ssh_admit_t ssh_login_admit_slots(const bool *ordinary, unsigned n, unsigned self, bool root,
                                  bool has_cred);

// The board's places (ssh/ssh_limits.h): sessions in all, and how many of them may be shells and how
// many SFTP. Where either kind takes any place, both are `sessions`.
typedef struct {
    unsigned sessions, shells, sftp;
} ssh_limits_t;

// A slot, as the rule about the kinds sees it. A login says which kind it is only after it has been
// admitted: until then it is SSH_SLOT_OTHER, as a free slot is.
typedef enum { SSH_SLOT_OTHER, SSH_SLOT_SHELL, SSH_SLOT_SFTP } ssh_slot_kind_t;

// May the session in slot `self`, whose login ssh_login_admit_slots() let through, be a shell, or
// SFTP? At most `shells` and `sftp` of them, root's included, and ordinary users hold at most
// shells - 1 shells, so root always finds a place for one. `kind[k]` and `ordinary[k]`: slot k's
// session (lim->sessions slots); `self` isn't counted. With no places of their own for the kinds
// this refuses nothing that ssh_login_admit_slots() lets through.
ssh_admit_t ssh_login_admit_kind(const ssh_slot_kind_t *kind, const bool *ordinary,
                                 const ssh_limits_t *lim, unsigned self, bool root, bool sftp);

// The auth log's words for a refusal, and what the user is told (a sentence, no newline).
const char *ssh_admit_why(ssh_admit_t r);
const char *ssh_admit_tell(ssh_admit_t r);

#endif
