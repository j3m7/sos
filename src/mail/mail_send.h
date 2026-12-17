// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// mail compose, mail drafts, mail send, mail reply (docs/design/email-send.md §1): board glue over outbox.h,
// smtp.h and the editor. Dispatched from mail_cmd.c.

#ifndef SOS_MAIL_SEND_H
#define SOS_MAIL_SEND_H

#include <stdbool.h>
#include <stdint.h>

#include "mail/outbox.h"
#include "shell/shell.h"

#define MAIL_DRAFT_NAME_MAX 32

// The most time the message's file is read for one transfer (#941): over SMTP, from its opening
// before MAIL FROM to its last byte; over IMAP APPEND, the copy to Sent, the same again. The file
// holds the card meanwhile (`sd unmount` waits), and each accepted write resets the servers'
// silence limits, so without it the server's reading pace alone set the time. The largest message
// is a 256 KB body (DRAFT_BODY_MAX) in quoted-printable, at most about 3.1 times that: about
// 830 KB with its header. The board uploads at 250-300 KB/s (files.md), so it takes seconds;
// 10 minutes is enough at 1.4 KB/s, 70 times slower than that. Once the last byte is read the
// file is closed (outbox_source_reading()), so the limit never falls after the final dot: a
// message it stops is not sent, and a copy it stops isn't in Sent.
#define MAIL_SEND_TIME_LIMIT_MS (10u * 60 * 1000)
#define MAIL_SEND_LIMIT_WHY     "the server took the message too slowly (the send's time limit)"

// A draft's name: 1-32 of a-z, 0-9, '-' and '_' (never a path, never "x.maybe").
bool mail_draft_name_ok(const char *name);

// What the mail reader (docs/design/mail-reader.md §4) runs of the commands below, the same code
// as the commands': it never names a message by its number, shows its own words and asks its
// own question. The entries that start a job (reply, send) are run under shell_capture_call()
// (shell.h); the direct one returns a reason and prints nothing.

void mail_compose_cmd(shell_t *sh, const char *account, const char *draft);
// `mail compose` without the words and the editor: the draft `draft` (a new draft-<k> if NULL) of
// the account made if it isn't there, its path into `path`. NULL, or why not. Takes no lock and
// starts no job: for a key handler, the reader opens its own editor on the path.
const char *mail_compose_make(shell_t *sh, const char *account, const char *draft,
                              char path[OUTBOX_PATH_MAX]);
void mail_drafts_cmd(shell_t *sh, const char *account);

// `mail send`: a job builds the message (the draft as it goes out, the .eml in _out), then it is
// `ready` to be asked about. The command's own `ready` (NULL) shows the message and asks "Send?
// Type yes:". The reader passes its own, which must not ask or print through `sh`: it keeps what
// it needs of `r` (the sequence number, and what to show: `env` is valid only inside the call)
// and asks after the capture ends. The lock is the build's, released when the build ends: a
// question open for as long as the user takes holds nothing but its own block. Not answered
// ("later", "edit", the session ending) it is dropped with mail_send_drop(), which removes the
// built .eml and leaves the draft.
typedef struct {
    uint32_t seq;                       // names this question (answer and drop)
    const outbox_env_t *env;            // the message as it goes out: recipients, subject, preview
    const char *smtp;                   // the server it goes through, and its port
    unsigned smtp_port;
} mail_send_ready_t;
typedef void (*mail_send_ready_fn)(shell_t *sh, const mail_send_ready_t *r, void *arg);
void mail_send_make(shell_t *sh, const char *account, const char *draft, mail_send_ready_fn ready,
                    void *arg);
void mail_send_cmd(shell_t *sh, const char *account, const char *draft);
// The answer "yes" to question `seq`: what the command does on "yes": the checks (the card, the
// account unchanged, the room, the lock) and the send as a job. Run under shell_capture_call():
// a question that was replaced or dropped meanwhile is a failure of the call, said in the output
// ("not sent: another send replaced this question").
void mail_send_answer(shell_t *sh, uint32_t seq);
// The question `seq` is given up: its built .eml goes (the draft stays). Nothing if it isn't the
// one waiting. Prints nothing: for the reader's "later", "edit" and a session that ends.
void mail_send_drop(uint32_t seq);

// mail reply [-a] <account> <n> [<folder>]: a draft answering message n of `mail list` (-a: and
// everyone it went to), with its text quoted, opened in the editor (email-send.md §8).
void mail_reply_cmd(shell_t *sh, const char *account, const char *number, const char *folder,
                    bool all);
// The same for the message with UID `uid` of `folder` (NULL: INBOX; as for mail_sync_run()), made
// with `done` told the draft's path in the job's last step instead of the editor opened:
// `done` starts no job (the reader's editor is a view, opened after the capture). The text the
// command prints (the draft's name, what was left out) goes to the capture. Admitted before the
// lock is taken: "not enough free memory to reply (<N> KB needed, <F> KB free; closing an SSH
// session may help)". Under shell_capture_call() the render hands over to the quote step.
typedef void (*mail_reply_done_fn)(shell_t *sh, const char *draft_path, void *arg);
void mail_reply_make(shell_t *sh, const char *account, const char *folder, uint32_t uid, bool all,
                     mail_reply_done_fn done, void *arg);

#endif
