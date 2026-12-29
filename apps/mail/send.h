// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Sending a draft (docs/design/email-send.md): it is read and made into the message that goes out, the person is shown what
// that is, and after a yes it goes. The message stays in memory in between, so what goes out is what was shown, whatever happens
// to the files meanwhile. One at a time.
//
//   /var/mail/<uid>/_drafts/<account>/<name>         the draft (mail/draft.h says what is in it)
//   ...<name>.re                                     the message it answers (drafts.h), which is marked so once it was sent
//   ...<name>.maybe                                  it may have been sent: made before it goes, and gone once the answer is known
//   /var/mail/<uid>/_out/<account>/<id>.eml          sent, but its copy isn't in the server's Sent yet

#ifndef MAIL_APP_SEND_H
#define MAIL_APP_SEND_H

#include <stdbool.h>
#include <stddef.h>

#include "conn.h"

typedef enum {
    SEND_NOT,                           // nobody got it; the draft is as it was
    SEND_DONE,                          // the server has it. What is still wrong was said
    SEND_MAYBE,                         // it went, and no answer came: the draft stays, marked
} send_result_t;

// Reads the draft and makes the message. False: send_error(). True: then send_drop(), or send_go().
bool send_make(const char *home, const char *account, const char *draft);
void send_show(const account_ui_t *ui); // everything that goes out, for the person's yes
bool send_maybe_sent(void);              // the draft may have been sent already
void send_to(char *out, size_t cap);     // whom it goes to and about what, in a few words
send_result_t send_go(const account_ui_t *ui);
void send_drop(void);
const char *send_error(void);           // safe for a terminal

// Logs in to the server that sends, and out. For an account that has one.
bool send_check(const char *home, const char *account, const account_ui_t *ui);

#endif
