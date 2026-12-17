// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The mail reader (docs/design/mail-reader.md, #967): `mail` and `mail open <account>
// [<folder>]`, a full-screen list of the messages a folder has on the card, newest first, over the
// full-screen host (src/edit/README.md). It opens a folder, reads a message in the pager, marks a
// message seen, unread, flagged, deleted or undeleted (the change is pushed at the next sync,
// mail/change.h), syncs the folder shown (`$`), moves a message to another folder (`s`), and
// answers, answers to all or writes a message (`r`, `g`, `m`: the editor on a draft, then the
// send question). It adds no mail logic of its own: the rows are mailbox.h's, a message is
// rendered by the render `mail read` runs (mime_view.h), the sync, the move, the reply and the
// send are `mail sync`, `mail move`, `mail reply` and `mail send`'s own code (mail_cmd.h,
// mail_send.h), under shell_capture_call(), and a change is change.h's. It holds
// nothing at rest (no file, no mail lock), so an idle reader never blocks `sd unmount` or another
// shell's mail command.

#ifndef SOS_MAIL_READER_H
#define SOS_MAIL_READER_H

#include "shell/shell.h"

// `mail open <account> [<folder>]`: the folder as `mail list` names it (NULL: INBOX). `mail` with
// no arguments passes NULL for the account: the only account's INBOX, or a list of the accounts
// to choose from. Refuses, in words, in the background, in a line with stages, with no card, with
// no account and when the memory is short. A folder that has never been synced opens empty, and
// `$` makes it. It starts the reader and returns: the keys that follow are the reader's, as a raw-mode job's,
// and the shell's next prompt comes when it closes.
void mail_reader_run(shell_t *sh, const char *account, const char *folder);

#endif
