// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The SMTP connection up to the login, for `mail add`, `mail check` and `mail send`: opened as the
// account says, TLS from the start or asked for in the clear (mail/starttls.h, docs/design/email.md
// §10). It is ready only once TLS is, either way; the password isn't unsealed before that.

#ifndef SOS_MAIL_SMTP_CONN_H
#define SOS_MAIL_SMTP_CONN_H

#include <stdbool.h>
#include <stdint.h>

#include "mail/account.h"
#include "mail/smtp.h"
#include "mail/starttls.h"
#include "tls/tls.h"

// Connect to a->smtp. NULL: out of memory.
tls_conn_t *smtp_conn_open(const mail_account_t *a, uint32_t timeout_ms);

// tls_poll(), and the part in the clear while the connection is there: call it instead of
// tls_poll() until it gives TLS_READY, TLS_FAILED or TLS_CLOSED. *clear (NULL at first) is this
// function's, on the heap while the part in the clear lasts; smtp_conn_drop() frees it for a caller
// that gives up in the middle. A failure is in tls_error(), as any other of the connection's.
tls_state_t smtp_conn_poll(tls_conn_t *c, starttls_t **clear);
void smtp_conn_drop(starttls_t **clear);

// smtp_start(), or smtp_start_greeted() after an upgrade: the server greets once.
bool smtp_conn_login(const mail_account_t *a, smtp_t *s, const mail_io_t *io, const char *password,
                     size_t len, const char *domain, uint32_t now_ms);

#endif
