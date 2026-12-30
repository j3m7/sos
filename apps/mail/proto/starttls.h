// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Asking an SMTP server for TLS on a connection that began in the clear (RFC 3207,
// docs/design/email.md §10): its greeting, EHLO, STARTTLS, its agreement. Pure C over a
// transport the caller gives (on the board tls_clear_read() and tls_clear_write()), host-tested
// and fuzzed.
//
// Kept apart from smtp.c on purpose. This is all that ever runs without TLS, and it is never told
// the account: it has no password, user name or address that could go out, and nothing it
// learned from the server reaches the session that follows (smtp_start_greeted() starts from
// zero and asks again).
//
// There is no way on without TLS: a server that doesn't offer STARTTLS, or answers it with
// anything but 220, ends it (someone on the way can take the offer out of the answer). So do bytes
// that came in the same read as an answer, behind it. That matters after the last answer, where they
// would otherwise wait to be read as if TLS had carried them; ones that come later than that read are
// refused by tls_start_tls(). An earlier answer sent too soon isn't always noticed, and does no harm.
//
// No clock here: the connection's own deadline covers this part (tls_open_ex()'s timeout).

#ifndef SOS_MAIL_STARTTLS_H
#define SOS_MAIL_STARTTLS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "proto/session.h"               // mail_io_t
#include "proto/smtp_reply.h"

typedef enum {
    STARTTLS_GREETING,      // waiting for the 220
    STARTTLS_EHLO,          // EHLO sent
    STARTTLS_ASKED,         // STARTTLS sent
    STARTTLS_GO,            // the server agreed: begin the handshake, now
    STARTTLS_FAILED,        // see starttls_error(); close the connection
} starttls_state_t;

typedef struct {
    smtp_reply_t r;
    mail_io_t io;
    starttls_state_t st;
    unsigned ehlo_lines;
    bool offered;                       // EHLO's answer had STARTTLS
    char out[32];                       // the command going out
    size_t out_len, out_pos;
    char error[SMTP_TEXT_MAX + 1 + 96];
} starttls_t;

void starttls_start(starttls_t *s, const mail_io_t *io);

// What can be done now, without waiting. Once GO or FAILED it does nothing more.
starttls_state_t starttls_step(starttls_t *s);

// Why it failed, printable ASCII, or "".
const char *starttls_error(const starttls_t *s);

#endif
