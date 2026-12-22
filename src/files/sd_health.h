// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sd health [--unstick] [<hex arg>]` (EXPERIMENTAL): a card's vendor health block, read with CMD56
// (GEN_CMD) from the unmounted card, as a card job (files/card_job.h) in a Raw-mode hold. Read
// only: the argument's bit 0 must be 1, and the driver never sends CMD56 with it clear. The
// dump and decoders are files/cardhealth.h's. `--unstick` is a risky last resort for a card that
// answers and sends no data: it is sent one block with a wrong CRC16 (files/vendor_read.h).

#ifndef SOS_FILES_SD_HEALTH_H
#define SOS_FILES_SD_HEALTH_H

#include <stdbool.h>

#include "shell/shell.h"

// From `sd health`: the words after it, `n` of them (at most 3 are read: a fourth is for the usage
// message). The caller has checked the shell is root's and no files are held.
void sd_health_command(shell_t *sh, const char *const *words, unsigned n);

#endif
