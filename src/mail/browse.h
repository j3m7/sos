// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// An account's folders as the mail reader's browser lists them (docs/design/mail-reader-2.md §3):
// the server's, from the list the last sync saved (folderlist.h), and beside them every folder
// with a state file on the card, whether that list has it or not. Over the file layer as the
// account's owner, host-built (tests/test_mail_reader.c). It takes no lock and holds no handle
// between calls; the caller checks the card before each one that reads it (browse_open(),
// browse_count()).
//
// INBOX comes first, then the folders on the card, then the others, by name (ASCII case ignored).
// Folders that hold only folders are left out.

#ifndef SOS_MAIL_BROWSE_H
#define SOS_MAIL_BROWSE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fs/fs.h"
#include "mail/mail_read.h"
#include "mail/mailpath.h"

// Rows at most: the saved list's and as many again of the card's own.
#define BROWSE_MAX (2 * MAIL_FLIST_MAX)

typedef struct browse browse_t;

// The bytes browse_open() takes from SRAM, the free memory to leave (heap_reserve()) included.
size_t browse_open_need(void);
// The account's folders, nothing counted yet; NULL with the reason in *why (no memory, or the
// saved list is there and can't be read). A list that isn't there
// or isn't valid is none: the card's folders and INBOX are listed all the same.
browse_t *browse_open(const mail_ref_t *ref, const char **why);
void browse_close(browse_t *b);                     // NULL is fine

size_t browse_rows(const browse_t *b);
// There are more folders on the card than the rows, or the room for their names, hold.
bool browse_cut(const browse_t *b);
// Row i's folder: its name for every command ("" for INBOX): the server's where the list has it,
// else the card's as shown (its card name if that doesn't fit); and its card name.
void browse_folder(const browse_t *b, size_t i, char *name, size_t cap, char *mapped,
                   size_t mapped_cap);
// ... its name as shown, and whether the list has it (INBOX is always known).
void browse_shown(const browse_t *b, size_t i, char *out, size_t cap);
bool browse_listed(const browse_t *b, size_t i);
// Whether there is a saved list at all, and row i's name as that list has it, the one a move is sent
// to (INBOX without a list too): false for a folder it hasn't, or a name longer than `cap`.
bool browse_have_list(const browse_t *b);
bool browse_server_name(const browse_t *b, size_t i, char *out, size_t cap);
// The row whose card name is `mapped`; 0 if there is none.
size_t browse_find(const browse_t *b, const char *mapped);

// Count one folder's messages on the card, from its state file, the first not counted yet. True
// if it counted one (its row changed): call it again.
bool browse_count(browse_t *b);
// A row as text: unread and total on the card (or "not synced"), the name, its use.
void browse_text(const browse_t *b, size_t i, char *out, size_t cap, size_t cols);
bool browse_unread(const browse_t *b, size_t i);    // it is known to have unread messages

#endif
