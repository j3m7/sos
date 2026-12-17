// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A card in memory for the targets that run wolfSSH's SFTP server over SOS's file functions
// (#296): the file layer's backend in memory (src/fs/fs_mem.c, an ext4 card as SOS's ext4
// backend shows it), behind an oracle. Every backend call that takes a path and would change
// the card (an open with any flag but read, mkdir, remove, rename, replace, and the calls that
// set a time, a mode or an owner) aborts if the card would take its path as a protected one
// (/sys, /var itself, /var/conf; docs/design/fs-layout.md §3), before it acts and whatever it
// returns: the path read as ext4 reads it (ext4_model.h) and, while FatFs is still built, as
// FatFs would (fat_model.h). A close that carries a time isn't judged: it has a handle and no
// path, and the open that gave the handle was judged if it could write. A rename of a
// directory into itself, where FatFs and this card both read it so, aborts: FatFs would lose
// the tree (#492). A file closed under the fake lwIP's lock aborts (#525).

#ifndef SOS_FUZZ_MEMCARD_H
#define SOS_FUZZ_MEMCARD_H

#include <stdint.h>

// Back to the starting card, all files and directories closed: /sys/log/syslog,
// /var/conf/tls/roots.pem, /var/mail/work, /home/notes.txt, /up.txt, every entry dated
// 2026-11-28 12:00 UTC, as is every file written later. Then fs_init() with the oracle's backend.
void memcard_reset(void);

// The date and time a file's stat gives, as FatFs's fdate and ftime, read as the FatFs backend
// reads them (fs_fat.c's fat_seconds(): a date of 0 is no time at all, whatever the time),
// in place of 2026-11-28 12:00. It aborts for a path that isn't a file on the card.
void memcard_set_date(const char *path, uint16_t fdate, uint16_t ftime);

// The backend's readdir calls (each reads an entry or the end), since the program started.
extern unsigned memcard_readdirs;

#endif
