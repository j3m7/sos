// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Where the IRC client connects and as whom, and the file `irc setup` keeps it in. Pure C,
// host-tested (tests/test_irc_conf.c) and fuzzed (tests/fuzz/fuzz_irc_conf.c).
//
// The file is lines in this order, each in its one spelling, so a file that reads is one this
// code could have written:
//
//   v=1
//   host=irc.example.org
//   port=6697
//   tls=yes
//   nick=sosboard
//   user=                      the account's name; empty for none
//   secret=                    the sealed password in hex (irc_secret.h); empty for none

#ifndef SOS_IRC_CONF_H
#define SOS_IRC_CONF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/sealer.h"
#include "irc/irc_msg.h"
#include "irc/irc_session.h"

#define IRC_HOST_MAX   128
#define IRC_PORT_TLS   6697
#define IRC_PORT_PLAIN 6667
#define IRC_SEALED_MAX (IRC_PASS_MAX + SEALER_OVERHEAD)
#define IRC_CONF_FILE_MAX 640           // a file's bytes; the longest there is stays under it

typedef struct {
    char host[IRC_HOST_MAX + 1];
    uint16_t port;
    bool plain;                         // no TLS
    char nick[IRC_NICK_MAX + 1];
    char user[IRC_USER_MAX + 1];        // the account to log in to; "" for none
    uint16_t owner;                     // whose settings: their uid. Not in the file.
    uint8_t sealed[IRC_SEALED_MAX];     // the password, sealed for these settings
    size_t sealed_len;                  // 0: none kept
} irc_conf_t;

// "server", "server:port": into c's host and port (without one, the usual port, by c->plain).
// NULL, or what is wrong with it.
const char *irc_conf_server(irc_conf_t *c, const char *text);
// The nickname and the account's name, checked and put in. NULL, or what is wrong.
const char *irc_conf_nick(irc_conf_t *c, const char *text);
const char *irc_conf_user(irc_conf_t *c, const char *text);

// The file's text (IRC_CONF_FILE_MAX bytes of room do). Its length; 0 if it doesn't fit.
size_t irc_conf_write(const irc_conf_t *c, char *out, size_t cap);
// The file's n bytes into *c (whole or zeroed; owner as given). NULL, or what is wrong.
const char *irc_conf_parse(uint16_t owner, const char *text, size_t n, irc_conf_t *c);

#endif
