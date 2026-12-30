// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A small SMTP submission server for host tests of apps/mail/proto/smtp.c (docs/design/email-send.md
// §5.1): greeting, EHLO (with SIZE and AUTH PLAIN/LOGIN as configured), AUTH, MAIL, RCPT, DATA
// (the message un-dot-stuffed into `data`), RSET, QUIT, behind a mail_io_t. Knobs make it refuse,
// go quiet or close at chosen points, and hand bytes over in small pieces.

#ifndef SOS_TESTS_SMTP_FAKE_SERVER_H
#define SOS_TESTS_SMTP_FAKE_SERVER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "proto/session.h"

enum {
    FAKE_SMTP_PLAIN = 1u << 0,
    FAKE_SMTP_LOGIN = 1u << 1,
};

typedef struct {
    // Knobs (fake_smtp_init() sets the defaults shown).
    unsigned auth;              // mechanisms offered: PLAIN | LOGIN
    uint32_t size;              // SIZE advertised (0: no SIZE line)
    bool refuse_literal;        // 501 to an EHLO with an address literal
    int refuse_rcpt;            // the RCPT (0-based) answered 550; -1: none
    bool refuse_mail;           // 550 to MAIL FROM
    unsigned data_code;         // the answer to DATA (354)
    unsigned dot_code;          // the answer to the final dot (250)
    bool close_after_dot;       // the connection closes instead of answering the dot
    bool silent_after_dot;      // no answer to the dot, ever
    bool talk_in_data;          // a 554 in the middle of the message
    size_t chunk;               // bytes per read (0: all there is)
    size_t wchunk;              // bytes per write accepted (0: all)
    const char *user, *password;
    // What happened.
    char log[8192];             // the client's command lines, each ending in "\n" (AUTH's
    size_t log_len;             // credentials shown as they came)
    char data[65536];           // the last message as received (after un-dot-stuffing)
    size_t data_len;
    unsigned messages;          // final dots seen
    bool closed;
    // Inner state.
    char line[1024];
    size_t line_len;
    bool in_data;
    unsigned rcpts;
    int login_step;             // AUTH LOGIN: 1 user expected, 2 password
    bool login_user_ok;
    char out[8192];
    size_t out_len, out_pos;
} fake_smtp_t;

void fake_smtp_init(fake_smtp_t *f);    // the greeting is queued
mail_io_t fake_smtp_io(fake_smtp_t *f);

#endif
