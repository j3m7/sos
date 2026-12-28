// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The users' secrets for servers (docs/design/program-net.md §3): a password or a token with a name and the
// servers it may be sent to. A program asks for it to be sent (net/progconn.h) and isn't given it.
//
// Each is a file of root's, /var/conf/secrets/<uid>/<name>, in directories that are root's alone:
//
//   SOS sealed secret 1
//   server <host>:<port>                one to SECRET_SERVERS_MAX of them
//   sealed <hex of the nonce, the sealed bytes and the tag>
//
// Sealed with AES-256-GCM (core/seal.h) under a key of this board and its owner (mail/mailkey.h), with the
// format's line, the uid, the name and the servers as associated data: a file that was changed, renamed or given to
// another user doesn't open, and after `config reset` none does. In test builds only while the calls are provisional.

#ifndef SOS_SECRETS_H
#define SOS_SECRETS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "shell/shell.h"

#define SECRET_NAME_MAX    31           // a-z, 0-9 and '-'
#define SECRET_HOST_MAX    63
#define SECRET_SERVERS_MAX 4
#define SECRET_LEN_MAX     255          // bytes, no control character among them
#define SECRET_COUNT_MAX   32           // of one user

typedef enum {
    SECRET_OK,
    SECRET_NONE,                        // no secret of that name
    SECRET_OTHER_SERVER,                // it isn't for this one
    SECRET_SHUT,                        // it doesn't open: changed, or from before a `config reset`
    SECRET_NO_MEMORY,
    SECRET_FAILED,                      // the card, or a file that is none of these
} secret_result_t;

// uid's secret `name`, for `host` and `port`, into out as a C string. out is zeroed unless SECRET_OK; the caller
// wipes it.
secret_result_t secrets_open(uint16_t uid, const char *name, const char *host, uint16_t port,
                             char out[SECRET_LEN_MAX + 1]);

extern const shell_cmd_t secret_commands[];

#endif
