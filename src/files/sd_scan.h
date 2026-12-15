// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sd scan [<from> [<count>]]` (docs/design/card-jobs.md §6): the card read raw on core 1, as a
// card job (files/card_job.h), reporting the sectors that failed, needed the driver's retries,
// or read slowly (files/scan.h).

#ifndef SOS_FILES_SD_SCAN_H
#define SOS_FILES_SD_SCAN_H

#include <stdbool.h>

#include "shell/shell.h"

// From `sd scan`: the arguments as typed (NULL when absent); `extra`: more were given. The
// caller has checked the shell is the console and no files are held.
void sd_scan_command(shell_t *sh, const char *from, const char *count, bool extra);

#endif
