// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Message file names in the Maildir (docs/design/email-sync.md §4, P2): "<uid>.<uidvalidity>.sos"
// plus Maildir's info part ":2,<flags>", in ASCII order (D draft, F flagged, R replied, S seen,
// T trashed). The flags are the message's as `mail list` shows them: the server's as last seen
// with a local change not yet sent applied (mail_rec_name_flags(), state.h). A flag change
// renames the file. The state file stays the truth: it is saved first, and a name left behind (a
// cut, a rename that failed, a Maildir client's rename) is found all the same (mail_rec_file(),
// change.h) and put right by the next complete sync. The UID in the name finds a message's file
// without scanning the directory. Pure C, host-tested.

#ifndef SOS_MAIL_MAILDIR_H
#define SOS_MAIL_MAILDIR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MAIL_FILE_NAME_MAX 40           // "4294967295.4294967295.sos:2,DFRST"

// The file name for message uid of a folder whose UIDVALIDITY is uv, with IMAP_FLAG_* flags.
// Its length, or 0 if uid or uv is 0 or it doesn't fit.
size_t mail_maildir_name(uint32_t uid, uint32_t uv, unsigned flags, char *out, size_t cap);

// A message's path in its folder's Maildir: "<maildir>/cur/<name>", the name as above. False if
// the name can't be made or the path doesn't fit.
bool mail_maildir_path(const char *maildir, uint32_t uid, uint32_t uv, unsigned flags, char *out,
                       size_t cap);

// A file name back to its UID and UIDVALIDITY (the flags aren't needed: the state has them).
// False if it isn't a name mail_maildir_name() makes.
bool mail_maildir_parse(const char *name, uint32_t *uid, uint32_t *uv);

// Whether `name` is a message file's name as SOS made them before #1230, with ";2," for ":2,".
// Such a file is an older SOS's mail: nothing here reads, renames or removes it (state.h,
// mail_fstate_refused(); the sync's look at a folder with no state).
bool mail_maildir_old(const char *name);

#endif
