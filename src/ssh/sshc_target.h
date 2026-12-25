// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Where an outgoing SSH connection goes, as people type it (docs/design/ssh-client.md §3):
// "[<user>@]<host>", and scp's "[<user>@]<host>:<path>". Pure C, host tested.

#ifndef SOS_SSHC_TARGET_H
#define SOS_SSHC_TARGET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SSHC_HOST_MAX 63            // tls_open_plain()'s
#define SSHC_USER_MAX 64
#define SSHC_PORT     22

typedef struct {
    char host[SSHC_HOST_MAX + 1];   // lower case
    char user[SSHC_USER_MAX + 1];   // "": none given
    uint16_t port;
} sshc_target_t;

// "[<user>@]<host>", n bytes of it. Sets host and user, and not port. NULL, or what's wrong.
const char *sshc_target_parse(const char *s, size_t n, sshc_target_t *t);

// A login name as given with -l, or the shell's own: NULL, or what's wrong.
const char *sshc_user_check(const char *user, size_t n);

// scp's operand: does it name another machine, a ':' before any '/'? *path is then what follows
// the ':', and *n the bytes before it, for sshc_target_parse().
bool sshc_is_remote(const char *arg, size_t *n, const char **path);

// 1 to 65535. False if it isn't.
bool sshc_port_parse(const char *s, uint16_t *port);

#endif
