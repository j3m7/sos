// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sd trim [dry]` (docs/design/card-jobs.md §9, docs/design/ext4.md §5.8): the free blocks of
// the unmounted ext4 volume erased with the card's own erase commands, on core 1 as a card job
// (files/card_job.h). EXPERIMENTAL. The reading and erasing are files/trim.h's.

#ifndef SOS_FILES_SD_TRIM_H
#define SOS_FILES_SD_TRIM_H

#include <stdbool.h>

#include "shell/shell.h"

// From `sd trim`: the argument as typed (NULL when absent); `extra`: more were given. The caller
// has checked the shell is root's and no files are held.
void sd_trim_command(shell_t *sh, const char *arg, bool extra);

#endif
