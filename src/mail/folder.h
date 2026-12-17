// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A server's folder name as a Maildir++ directory name on the card (docs/design/email-sync.md
// §4). Pure C (with FatFs's case table, ffunicode.c), host-tested and fuzzed; it knows nothing
// of where the account's Maildir is (the caller joins the result to it).
//
// INBOX's children keep INBOX as their first level (".INBOX.Sub"), apart from a top-level "Sub";
// Dovecot's default puts them at ".Sub", so a Maildir reader set up like it shows them under
// "INBOX".
//
//   INBOX (any case)       ""            the Maildir itself
//   Work/2024 (delim '/')  ".Work.2024"  each level a component, joined with '.'
//   Archiv&AOQ-            ".Archivä"    modified UTF-7 decoded to UTF-8
//   a.b, 50%, x:y          ".a%2Eb", ".50%25", ".x%3Ay"
//
// Within a component, '%' itself, '.', the bytes FAT refuses (\ / : * ? " < > |), control bytes,
// and a space at either end become %XX (upper-case hex), so the mapping is reversible and two
// server names never map to one card name byte for byte. The result is checked with
// path_name_check(): a server name can't name anything but one directory inside the Maildir.
//
// FAT compares names without case: "Work" and "work" would be one directory. mail_folder_same()
// says whether two mapped names would meet like that, so the caller can leave both out (and say
// why) rather than mix two folders' mail.

#ifndef SOS_MAIL_FOLDER_H
#define SOS_MAIL_FOLDER_H

#include <stdbool.h>
#include <stddef.h>

#define MAIL_FOLDER_MAX 255         // bytes of a mapped name (FAT's limit is 255 UTF-16 units)

// Map the server's name (n bytes, modified UTF-7, as LIST sent it) with hierarchy delimiter
// `delim` ('\0' for NIL: one level) into out (cap bytes, MAIL_FOLDER_MAX + 1 is enough). NULL and
// out filled, or why it can't be kept on the card (out is then "").
const char *mail_folder_map(const char *name, size_t n, char delim, char *out, size_t cap);

// The name for display: the server's name decoded from modified UTF-7 (UTF-8, someone else's
// bytes: filter before showing). False if it doesn't decode (then out holds the raw name, cut).
bool mail_folder_display(const char *name, size_t n, char *out, size_t cap);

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

// Would the card see the two mapped names as one (the same apart from case)? Folds every
// character with fs_name_fold(), the mounted backend's fold: over FatFs its own ff_wtoupper(),
// so the answer is FatFs's (test_mail_folder_fatfs creates both directories on an exFAT image
// to check).
bool mail_folder_same(const char *a, const char *b);

#endif
