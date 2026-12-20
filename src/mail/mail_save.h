// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `mail save <account> <n> <part> [-f] [<folder>]` (docs/design/email-mime.md §7, email phase
// 3c): part <part> of message <n> (IMAP numbering, as `mail read` lists them) decoded from its
// transfer encoding (the bytes as sent, no charset conversion) into
// /var/mail/_saved/<account>/<name>, through the staging helper (files/stage.h). The name comes
// from the part (mime_save_name(): one safe path component, never a path from the message); an
// existing file gets a numbered name (report-2.pdf ... -99) unless -f replaces it. A stepped job
// holding the mail lock; Ctrl-C leaves nothing behind. Any shell.

#ifndef SOS_MAIL_SAVE_H
#define SOS_MAIL_SAVE_H

#include <stdbool.h>
#include <stddef.h>

#include "fs/fs.h"
#include "shell/shell.h"

#define MAIL_SAVE_STEP_BYTES 4096

void mail_save_cmd(shell_t *sh, const char *account, const char *number, const char *part,
                   bool force, const char *folder);

// The job alone, for a message file already found (the caller holds the mail lock and hands it
// over: it is released when the job ends, on every path). `who`: the account's owner's credential,
// for every call. `dir` is the directory to write into (made if missing). False if it couldn't
// start (said why, lock released).
bool mail_save_start(shell_t *sh, const fs_cred_t *who, const char *msg_path, const char *part,
                     bool force, const char *dir);

// `name` with "-<k>" before its extension ("report.pdf", 2 -> "report-2.pdf"; "notes" ->
// "notes-2"; a leading-dot-free extension of up to 10 bytes counts), the stem cut on a UTF-8
// boundary so the result fits out (cap bytes). Pure: host-tested.
void mail_save_numbered(const char *name, unsigned k, char *out, size_t cap);

#endif
