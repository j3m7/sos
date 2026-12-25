// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A server's folder name as a Maildir++ directory name on the card (docs/design/email-sync.md
// §4). Pure C, host-tested and fuzzed; it knows nothing of where the account's Maildir is (the
// caller joins the result to it).
//
// INBOX's children keep INBOX as their first level (".INBOX.Sub"), apart from a top-level "Sub";
// Dovecot's default puts them at ".Sub", so a Maildir reader set up like it shows them under
// "INBOX".
//
//   INBOX (any case)       ""            the Maildir itself
//   Work/2024 (delim '/')  ".Work.2024"  each level a component, joined with '.'
//   Archiv&AOQ-            ".Archivä"    modified UTF-7 decoded to UTF-8
//   a.b, 50%, x:y          ".a%2Eb", ".50%25", ".x:y"
//
// Within a component, '%' itself, '.', '/' and control bytes become %XX (upper-case hex): what
// Maildir++ and the path need, and no more (the card is ext4, where any other byte is a name's
// own). So the mapping is reversible and two server names never map to one card name byte for
// byte. The result is checked with path_remote_name_check(): a server name can't name anything
// but one directory inside the Maildir.

#ifndef SOS_MAIL_FOLDER_H
#define SOS_MAIL_FOLDER_H

#include <stdbool.h>
#include <stddef.h>

#define MAIL_FOLDER_MAX 255         // bytes of a mapped name (ext4's limit for a name)

// Map the server's name (n bytes, modified UTF-7, as LIST sent it) with hierarchy delimiter
// `delim` ('\0' for NIL: one level) into out (cap bytes, MAIL_FOLDER_MAX + 1 is enough). NULL and
// out filled, or why it can't be kept on the card (out is then "").
const char *mail_folder_map(const char *name, size_t n, char delim, char *out, size_t cap);

// The name for display: the server's name decoded from modified UTF-7 (UTF-8, someone else's
// bytes: filter before showing). False if it doesn't decode (then out holds the raw name, cut).
bool mail_folder_display(const char *name, size_t n, char *out, size_t cap);

// The way back, for a folder the card has and no LIST names: a mapped name as UTF-8 for display,
// its levels joined with '/' ("" is INBOX). False, with out "", if it isn't one mail_folder_map()
// makes (no '.' first, an empty level, a bad %XX) or doesn't fit.
bool mail_folder_unmap(const char *mapped, char *out, size_t cap);

// One folder of a LIST answer, as kept by the caller: its name (`len` bytes, not necessarily
// NUL-terminated: LIST's names may sit packed in one buffer), and its IMAP_LIST_* attributes.
typedef struct {
    const char *name;
    size_t len;
    unsigned attrs;
} mail_list_entry_t;

// What a sync pushes to (email-sync.md §6a), chosen from this LIST only. *trash: the index of the
// folder LIST marks \Trash (one that holds mail; *trash_marked true), else of one named exactly
// "Trash" or "[Gmail]/Trash" (*trash_marked false: deletes go there, but nothing there is ever
// deleted for good), else -1. targets[i]: the index of the folder named exactly wanted[i] (a
// NUL-terminated name from the targets file), or -1. A name holding CR, LF or NUL is never
// chosen, nor is a folder that holds only folders.
void mail_folder_pick(const mail_list_entry_t *list, unsigned n, const char *const *wanted,
                      unsigned nwanted, int *trash, bool *trash_marked, int *targets);

#endif
