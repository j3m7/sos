// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A card in memory for the targets that run wolfSSH's SFTP server over SOS's file functions
// (#296): the file layer's backend in memory (src/fs/fs_mem.c, an ext4 card as SOS's ext4
// backend shows it), behind an oracle. Every backend call that takes a path and would change
// the card (an open that makes the file or may write it, mkdir, remove, rename, replace, and the calls that
// set a time, a mode or an owner) aborts if the card would take its path as a protected one
// (/sys, /var itself, /var/conf; docs/design/fs-layout.md §3), before it acts and whatever it
// returns: the path read as ext4 reads it (ext4_model.h). A close that carries a time isn't
// judged: it has a handle and no path, and the open that gave the handle was judged if it could
// write. A rename of a directory into itself aborts: a file system that doesn't check would
// lose the tree (#492). A file closed under the fake lwIP's lock aborts (#525).

#ifndef SOS_FUZZ_MEMCARD_H
#define SOS_FUZZ_MEMCARD_H

#include <stdint.h>

// The home of a session that isn't root (uid 65534), and all it may write: the top, /home and the
// rest are root's at 0755, as on a real card.
#define MEMCARD_HOME "/home/me"

// Back to the starting card, all files and directories closed: /sys/log/syslog,
// /var/conf/tls/roots.pem, /var/mail/work, /home/notes.txt, /home/me/up.txt, /up.txt, every entry
// dated 2026-11-28 12:00 UTC, as is every file written later. Then fs_init() with the oracle's
// backend.
void memcard_reset(void);

// The time a file's stat gives (UTC seconds), in place of 2026-11-28 12:00. It aborts for a path
// that isn't a file on the card.
void memcard_set_mtime(const char *path, int64_t t);

// The backend's readdir calls (each reads an entry or the end), since the program started.
extern unsigned memcard_readdirs;

#endif
