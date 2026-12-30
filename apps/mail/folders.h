// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// An account's folders as the last sync's list of the server has them (mail/folderlist.h), for the reader to open one or to move
// mail to it: INBOX, then those with mail here, then the others, by name. Folders that hold only folders are left out, and
// so are those on the card that the server hasn't any more.

#ifndef MAIL_APP_FOLDERS_H
#define MAIL_APP_FOLDERS_H

#include "box.h"
#include "proto/folder.h"
#include "proto/folderlist.h"

#define FOLDERS_MAX (MAIL_FLIST_MAX + 1)

typedef struct {
    int16_t item;                       // in the list; below 0: INBOX without one
    bool inbox, synced;                 // there is a state of it
    bool counted;
    uint16_t unread, total;
} folder_row_t;

typedef struct {
    const char *home, *account;
    bool have_list, more;               // more: the server has folders that the list hasn't
    unsigned n;
    folder_row_t row[FOLDERS_MAX];
    mail_flist_item_t item[MAIL_FLIST_MAX];
    char text[MAIL_FLIST_FILE_MAX + 1];
} folders_t;                            // about 16 KB

// A folder's place on the card, with the room for its strings. It is copied by folders_place() again, never by =.
typedef struct {
    box_place_t at;
    char folder[STORE_NAME_MAX + 1], maildir[STORE_PATH], state[STORE_PATH], requests[STORE_PATH];
} folder_place_t;

void folders_none(folders_t *f, const char *home, const char *account);         // only INBOX, without a look at the card
// False: errno; there is INBOX all the same. A list that isn't there, or is no list, is none.
bool folders_load(folders_t *f, const char *home, const char *account);
void folders_shown(const folders_t *f, unsigned i, char *out, size_t cap);     // not made safe for a terminal
unsigned folders_find(const folders_t *f, const char *folder);  // the row of the server's name; f->n: none
// NULL, or why it can't be on the card.
const char *folders_place(const folders_t *f, unsigned i, folder_place_t *to);
// Counts one more of those that are here. False: all are.
bool folders_count(folders_t *f);
void folders_text(const folders_t *f, unsigned i, char *out, size_t cap);       // a list's row

#endif
