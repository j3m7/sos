// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sd check [force]` on an unmounted card (docs/design/card-jobs.md §8): its ext4 volume read and
// judged on core 1, as a card job (files/card_job.h). It writes nothing. The reading and judging
// are files/fscheck.c's; the result is kept for the `sd-check` health row until the card is
// formatted or taken out.

#ifndef SOS_FILES_SD_CHECK_H
#define SOS_FILES_SD_CHECK_H

#include <stdbool.h>

#include "shell/shell.h"

// From `sd check` (files/sdcard.c), which has checked the user and that the card isn't mounted.
// `force`: check a volume whose journal has changes to replay too.
void sd_check_command(shell_t *sh, bool force);

#endif
