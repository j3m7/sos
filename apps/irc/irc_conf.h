// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Where the irc program connects and as whom, and the file `irc setup` keeps it in: irc.conf in the user's home. Pure C,
// host-tested (tests/test_irc_conf.c) and fuzzed (tests/fuzz/fuzz_irc_conf.c).
//
// The file is lines in this order, each in its one spelling, so a file that reads is one this code could have written:
//
//   v=1
//   host=irc.example.org
//   port=6697
//   tls=yes
//   nick=sosboard
//   user=                      the account's name; empty for none
//   secret=                    the name of the stored secret (`secret add`) with its password; empty: "irc"
//
// There is no password in it. The client that was in the firmware until 2026-12-29 had one there, sealed, in hex: it is longer than
// a secret's name can be. No program can open it, so such a file reads as one without a secret.

#ifndef IRC_CONF_H
#define IRC_CONF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "irc_msg.h"
#include "irc_session.h"

#define IRC_HOST_MAX   63               // sos_connect_t.host
#define IRC_SECRET_MAX 31               // sos_secret_send_t.name
#define IRC_SECRET     "irc"            // its name when none is given
#define IRC_PORT_TLS   6697
#define IRC_PORT_PLAIN 6667
#define IRC_CONF_FILE_MAX 640           // a file's bytes; the longest there is, an old one's too, stays under it

typedef struct {
    char host[IRC_HOST_MAX + 1];
    uint16_t port;
    bool plain;                         // no TLS
    char nick[IRC_NICK_MAX + 1];
    char user[IRC_USER_MAX + 1];        // the account to log in to; "" for none
    char secret[IRC_SECRET_MAX + 1];    // the stored secret's name; "" in the file is IRC_SECRET
} irc_conf_t;

// "server", "server:port": into c's host and port (without one, the usual port, by c->plain). NULL, or what is wrong with it.
const char *irc_conf_server(irc_conf_t *c, const char *text);
// The nickname, the account's name and the secret's, checked and put in. NULL, or what is wrong.
const char *irc_conf_nick(irc_conf_t *c, const char *text);
const char *irc_conf_user(irc_conf_t *c, const char *text);
const char *irc_conf_secret(irc_conf_t *c, const char *text);

// The file's text (IRC_CONF_FILE_MAX bytes of room do). Its length; 0 if it doesn't fit.
size_t irc_conf_write(const irc_conf_t *c, char *out, size_t cap);
// The file's n bytes into *c, whole or zeroed. NULL, or what is wrong. *old, unless NULL: it had a sealed password, left out.
const char *irc_conf_parse(const char *text, size_t n, irc_conf_t *c, bool *old);

#endif
