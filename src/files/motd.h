// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The message of the day: root's text file, shown to whoever logs in to a shell.

#ifndef SOS_MOTD_H
#define SOS_MOTD_H

#include "shell/shell.h"

#define MOTD_PATH "/var/conf/motd"
#define MOTD_MAX  1024                  // bytes shown: a login reads no more of the card than this

// Print MOTD_PATH on `sh`, read as its user. Nothing when there is no card, no file, an empty
// one or one the user may not read: a login never fails over it, and a card that has failed holds
// it up for about a second (sdcard_short_wait_begin()), more only over a write it had not
// finished. A longer file is cut after its last whole line, and a line says so.
void motd_show(shell_t *sh);

#endif
