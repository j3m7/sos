// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The program's one connection to a mail server, for account.c (IMAP) and send.c (SMTP): the calls of net/progconn_abi.h as the
// sessions of proto/ want them. The password is the user's secret, which core 0 sends: the program never has it.

#ifndef MAIL_APP_CONN_H
#define MAIL_APP_CONN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "proto/session.h"

// For whoever asked. While it waits for the server it calls `wait`, if there is one: with `keys` also as soon as the open screen has
// a key, and says so: `key`. True from it stops the work at the next point where that loses nothing, up to a few messages later.
typedef struct {
    void (*say)(void *arg, const char *line);   // what was done, safe for a terminal, without its newline
    bool (*wait)(void *arg, bool key);
    bool keys;
    void *arg;
} account_ui_t;

extern char conn_why[256];              // it failed for this; "" if it didn't
extern bool conn_stopped;               // the person has had enough
extern const mail_io_t conn_io;         // for a session

void conn_begin(const account_ui_t *ui);        // forgets both; the next ones are for `ui`
// Until TLS is ready. With `starttls` it begins in the clear, as mail/starttls.h has it. False: conn_why.
bool conn_open(const char *host, uint16_t port, bool starttls);
void conn_close(void);                  // of none too
// The secret in base64: "\0user\0secret", or alone with NULL. 1: it is taken; 0: not now; below 0: conn_why. Once for a connection.
int conn_secret(const char *name, const char *user);
void conn_wait(bool sending);           // until the server has said something, or can be told something; 1 s at most
void conn_reason(void);                 // conn_why from the connection itself, if that is what failed and nothing is there yet

uint32_t conn_now(void);                // ms
uint64_t conn_now_us(void);
bool conn_random(void *to, size_t n);

#endif
