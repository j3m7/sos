// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Message file names in the Maildir (docs/design/email-sync.md §4, P2): "<uid>.<uidvalidity>.sos"
// plus the info part ";2,<flags>" (Maildir++ with ';' for ':', which the file layer refuses, as
// FAT did). The flags are those the server had when the message was downloaded, in ASCII order (D
// draft, F flagged, R replied, S seen, T trashed); the name never changes afterwards (P2: renaming
// cost ~350 ms on FAT; the state file holds the flags since). The UID in the name finds a
// message's file without scanning the directory. Pure C, host-tested.

#ifndef SOS_MAIL_MAILDIR_H
#define SOS_MAIL_MAILDIR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MAIL_FILE_NAME_MAX 40           // "4294967295.4294967295.sos;2,DFRST"

// The file name for message uid of a folder whose UIDVALIDITY is uv, with IMAP_FLAG_* flags.
// Its length, or 0 if uid or uv is 0 or it doesn't fit.
size_t mail_maildir_name(uint32_t uid, uint32_t uv, unsigned flags, char *out, size_t cap);

// A message's path in its folder's Maildir: "<maildir>/cur/<name>", the name as above with the
// flags in the record's name_flags. False if the name can't be made or the path doesn't fit.
bool mail_maildir_path(const char *maildir, uint32_t uid, uint32_t uv, unsigned flags, char *out,
                       size_t cap);

// A file name back to its UID and UIDVALIDITY (the flags aren't needed: the state has them).
// False if it isn't a name mail_maildir_name() makes.
bool mail_maildir_parse(const char *name, uint32_t *uid, uint32_t *uv);

// The flags (IMAP_FLAG_*) in the info part of a name mail_maildir_parse() accepts; 0 for any
// other name.
unsigned mail_maildir_flags(const char *name);

#endif
