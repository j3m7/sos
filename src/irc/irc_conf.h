// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Where the IRC client connects and as whom. Pure C, host-tested (tests/test_irc_conf.c).

#ifndef SOS_IRC_CONF_H
#define SOS_IRC_CONF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "irc/irc_msg.h"
#include "irc/irc_session.h"

#define IRC_HOST_MAX   128
#define IRC_PORT_TLS   6697
#define IRC_PORT_PLAIN 6667

typedef struct {
    char host[IRC_HOST_MAX + 1];
    uint16_t port;
    bool plain;                         // no TLS
    char nick[IRC_NICK_MAX + 1];
    char user[IRC_USER_MAX + 1];        // the account to log in to; "" for none
} irc_conf_t;

// "server", "server:port": into c's host and port (without one, the usual port, by c->plain).
// NULL, or what is wrong with it.
const char *irc_conf_server(irc_conf_t *c, const char *text);
// The nickname and the account's name, checked and put in. NULL, or what is wrong.
const char *irc_conf_nick(irc_conf_t *c, const char *text);
const char *irc_conf_user(irc_conf_t *c, const char *text);

#endif
