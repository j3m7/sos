// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Writing, on the open screen: the editor on a draft's file, and the list of drafts. Ctrl-C ends the program from
// here too, after a last save. Ctrl-\ or a lost board ends it without one, so the draft is saved as it is written: a second
// after the last key, and every ten while keys come.
// What another program wrote meanwhile is only replaced by Ctrl-S.

#ifndef MAIL_APP_COMPOSE_H
#define MAIL_APP_COMPOSE_H

#include <stdbool.h>

#include "drafts.h"

typedef enum {
    COMPOSE_LEFT,                       // the draft is on the card as it was left
    COMPOSE_DROPPED,                    // it couldn't be saved, and the person left all the same: an older text is on the card
    COMPOSE_CHANGED,                    // another program wrote it meanwhile: what is on the card isn't what was in the editor
    COMPOSE_UNTOUCHED,                  // nothing was changed in it
    COMPOSE_REFUSED,                    // it can't be edited: *why
    COMPOSE_FAILED,                     // the screen: errno
} compose_t;

compose_t compose_edit(const char *path, const char *name, const char *note, const char **why);

// The drafts, with a new one first. 1: `name` was chosen; 2: a new one; 0: none; below 0: the screen, errno.
int compose_choose(const char *home, const char *account, char name[DRAFTS_NAME]);

#endif
