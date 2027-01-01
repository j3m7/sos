// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// SOS's own full-screen list, pager and editor in a program: src/edit/list.h, pager.h and editor.h say what each
// does and which keys it has. They are the firmware's source, compiled into the program; this shows them on the
// program's screen and gives them keys. A program that uses it is built with $(sdk/view/files.sh) and -I<sos>/src, and
// doesn't use the library's screen.h, whose names are others there.
//
// page.h has the loop of a list and a page of text, line.h a typed line and a status row. libscreen.h offers all of it as a
// shared library: a new program uses that.
//
//     static list_t list;
//     list_init(&list, "fruit", source, "");
//     if (view_open() < 0) { perror("screen"); return 1; }
//     for (int did; (did = list_next(&list, -1)) != VIEW_FAILED && did != LIST_QUIT;)
//         if (did == LIST_OPEN) ...                   // what list_key() says; the rest is done
//     view_close();
//
// The pager and the editor have their keys from view_key(): tests/views.c shows it. One over another (a message over the
// list) is another screen given to view_key(): it is drawn whole when it changes. The first key for each is KEY_RESIZED,
// and again after a new size. A row of more than 4,087 bytes (some 400 columns of characters with marks) is cut. Ctrl-C is
// a key (0x03): in the three it stops a search or copies, and leaves the pager. The program decides what else it does, or
// takes view_ctrl_c_ends().

#ifndef SOS_VIEW_H
#define SOS_VIEW_H

#include <stdint.h>

#include "edit/screen.h"
#include "shell/keys.h"

#define VIEW_FAILED (-2)                // errno says why

int view_open(void);                    // below 0: errno, as screen_open() of the library's screen.h
int view_close(void);
int view_rows(void);
int view_cols(void);
uint64_t view_now_us(void);
// Shows `s`, then waits for a key: `ms` at most, below 0 for ever. A byte or a KEY_* of keys.h, a character past ASCII
// as its bytes one after another; KEYS_NONE when the time is over; or VIEW_FAILED. While keys are there already, as in a
// paste, it shows `s` once for 64 of them; it never waits before `s` is shown.
int view_key(screen_t *s, int ms);
// The same while a search runs in `s`, without waiting: only what stops that, and the other keys stay for view_key(). Ctrl-C
// and Ctrl-G come at once, and what was typed before them is dropped; q, Q, Ctrl-Q and Ctrl-X when they are next; KEY_RESIZED.
// 256 keys can wait: of more than that the last are lost, but a stop among them isn't.
int view_key_stop(screen_t *s);

// From now on Ctrl-C makes view_key() fail, at once and every time after, whatever keys wait before it (256): each loop leaves
// as for a screen that is gone. view_interrupted() then says that it was that. The list, the pager and the editor then name
// Ctrl-G as the key that stops a search, and Ctrl-C otherwise.
void view_ctrl_c_ends(void);
bool view_interrupted(void);
// While text is typed: the keys before a Ctrl-C are given first, so that a last save has them.
void view_ctrl_c_in_turn(bool on);

#endif
