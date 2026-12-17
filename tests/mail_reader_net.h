// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The fake IMAP server behind TLS for tests/test_mail_reader.c (mail_reader_net.c).

#ifndef SOS_TESTS_MAIL_READER_NET_H
#define SOS_TESTS_MAIL_READER_NET_H

#include <stdbool.h>

#include "mail_fake_server.h"
#include "smtp_fake_server.h"

#define READER_IMAP_PORT 993
#define READER_SMTP_PORT 465

extern fake_imap_t reader_imap;             // what the account's server holds
extern unsigned reader_imap_opens;          // connections opened since the test cleared it
// TLS reads that get data in one pass of the main loop (0: no limit), so a sync takes many passes
// as on a network; reader_net_step() starts a pass.
extern unsigned reader_reads_per_step;
void reader_net_step(void);
extern bool reader_net_open_fails;          // tls_open() returns NULL (no memory, no room)
extern size_t reader_net_write_max;         // most bytes a tls_write() takes (0: all): short writes
extern bool reader_net_down;                // the connection fails before TLS is up

// The account's SMTP server: its knobs are the test's (a refusal, a closed connection), set again
// after reader_smtp_reset(); a connection takes them and starts the server's state anew.
extern fake_smtp_t reader_smtp;
extern unsigned reader_smtp_opens;
extern bool reader_smtp_down;               // the connection to it fails before TLS is up
void reader_smtp_reset(void);
// Messages the server took, over every connection since the reset (reader_smtp.messages is the
// last connection's only).
unsigned reader_smtp_messages(void);

#endif
