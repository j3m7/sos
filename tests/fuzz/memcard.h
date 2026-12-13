// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A card in memory behind FatFs's functions, for the targets that run wolfSSH's SFTP server
// over SOS's file functions (#296): files and directories, FatFs's results and its lock rules
// (FF_FS_LOCK), paths read as FatFs reads them on exFAT (fat_model.h). Its oracle: every call
// that would change the card aborts if FatFs would take its path as a protected one (/sys,
// /var itself, /var/conf; docs/design/fs-layout.md §3), before it acts and whatever it returns.
// And an f_rename() of a directory into itself aborts: FatFs would lose the tree (#492).

#ifndef SOS_FUZZ_MEMCARD_H
#define SOS_FUZZ_MEMCARD_H

#include <stdint.h>

// Back to the starting card, all files and directories closed: /sys/log/syslog,
// /var/conf/tls/roots.pem, /var/mail/work,
// /home/notes.txt, /up.txt.
void memcard_reset(void);

// The date and time f_stat() and f_readdir() give for an existing entry (FatFs's fdate and
// ftime; 0 and 0: exFAT's "none yet"), in place of 2026-11-28 12:00. It aborts for a path the
// card doesn't hold. memcard_reset() puts every entry back to the default.
void memcard_set_date(const char *path, uint16_t fdate, uint16_t ftime);

// f_readdir() calls that read an entry or the end (not a rewind), since the program started.
extern unsigned memcard_readdirs;

#endif
