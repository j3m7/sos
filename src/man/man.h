// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_MAN_H
#define SOS_MAN_H

#include <stddef.h>
#include <stdint.h>

#include "fs/fs.h"
#include "shell/shell.h"

// `man [<topic>]`: the manual pages on the SD card (/sys/man/<topic>.txt, from the repository's man/
// directory: `man install` downloads them from GitHub, tools/man-install.sh copies them over
// SFTP). Without a topic, lists the pages; with one, shows it in the pager (edit/edit.h).
void man_command(shell_t *sh, char *args);

// Tab after `man` (a shell_values_fn, shell.h): `install` and the topics of the pages on the
// card.
void man_tab_topics(shell_t *sh, shell_value_fn fn, void *arg);

// Writes a chunk of the archive's kept copy (/sys/man.tgz, #979): the download, or --from's file
// as it is read: fs_write(). Weak, so a host test can make it fail partway through an archive.
fs_err_t man_kept_write(fs_file_t *f, const void *buf, size_t n, size_t *wrote);

// Reads a chunk of the archive, in both passes: fs_read(). Weak, so a host test can make a read
// fail.
fs_err_t man_src_read(fs_file_t *f, void *buf, size_t n, size_t *got);

// The SHA-256 (32 bytes) a download must have: man/pages.tar.gz at the firmware's own commit,
// embedded at build time (cmake/bundle_hashes.cmake, #991). Weak, so a host test can serve
// archives of its own.
const uint8_t *man_archive_sha256(void);

#endif
