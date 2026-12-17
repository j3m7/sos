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

#endif
