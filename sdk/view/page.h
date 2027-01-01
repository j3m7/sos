// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The loop around a list, and a page of fixed text (page.c). libscreen.h offers them to programs; mail has them built in.

#ifndef SOS_VIEW_PAGE_H
#define SOS_VIEW_PAGE_H

#include <stddef.h>

#include "edit/list.h"

#define LIST_IDLE (-1)
// Shows the list and does one thing: takes a key, a new size, or a step of a search. What is left for the program: an action
// of list_key(), LIST_NONE for none; LIST_IDLE when no key came within `ms` (below 0: for ever) and nothing else was to do;
// VIEW_FAILED, and errno says why. Keys typed while a search runs wait for its end (view_key_stop()).
int list_next(list_t *l, int ms);

// A page of `n` rows of text, until it is left with q, Left, Enter, h or ?. 0, or VIEW_FAILED. One at a time.
int ui_page(const char *title, const char *const *row, size_t n);

#endif
