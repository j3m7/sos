// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The mail jobs' transport over TLS, and what a job's next step waits for
// (docs/design/wake-on-event.md §3.7, #1263). The state machines under the jobs (session.h,
// smtp.h, sync.h) mix network waits with card work, so the transport keeps the score of each
// step: a step that moved bytes is stepped again at once, and one that asked, got nothing and
// moved nothing waits for the network. One mail job runs at a time (mail_lock_take()): one score.

#ifndef SOS_MAIL_MAIL_NET_H
#define SOS_MAIL_MAIL_NET_H

#include <stdbool.h>

#include "mail/session.h"
#include "shell/shell.h"
#include "tls/tls.h"

// tls_read() and tls_write() on c, with the score kept.
mail_io_t mail_net_io(tls_conn_t *c);

// At the start of a job's step.
void mail_net_step(void);

// At the end of a step that goes on. `awaited`: the server owes an answer, or room for what is
// being sent. The job then waits for the network if the step moved no bytes and its last read
// found none; else it is ready: more may have come, or there is card work to do.
void mail_net_next(shell_t *sh, bool awaited);

// At the end of a step in which the connection was still opening: every stage of it wakes the
// loop (tls.c), its timeout doesn't. Ready at once if bytes moved in the clear (STARTTLS): more
// may be there, or the handshake has just begun.
void mail_net_wait(shell_t *sh);

// Bytes moved past mail_net_io(), in the clear before STARTTLS (smtp_conn.c).
void mail_net_moved(void);

#endif
