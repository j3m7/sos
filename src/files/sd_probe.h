// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sd probe [full]` (docs/design/card-jobs.md §7): the capacity test that finds a counterfeit
// card, run on core 1 as a card job (files/card_job.h) after a `yes`. The writing, reading and
// judging are files/probe.h's.

#ifndef SOS_FILES_SD_PROBE_H
#define SOS_FILES_SD_PROBE_H

#include <stdbool.h>

#include "shell/shell.h"

// From `sd probe`: the argument as typed (NULL when absent); `extra`: more were given. The
// caller has checked the shell is the console and no files are held.
void sd_probe_command(shell_t *sh, const char *arg, bool extra);

#endif
