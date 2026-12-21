// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sd bench [<MB>] [erase] [whole]` (docs/design/card-jobs.md §10): a raw benchmark of the
// unmounted card on core 1, as a card job (files/card_job.h). EXPERIMENTAL. The patterns, timing
// and results are files/bench.h's; the free map is files/trim.h's.

#ifndef SOS_FILES_SD_BENCH_H
#define SOS_FILES_SD_BENCH_H

#include "shell/shell.h"

// From `sd bench`: the words after it, n of them (at most 4 are kept). The caller has checked the
// shell is root's and no files are held.
void sd_bench_command(shell_t *sh, const char *const *words, unsigned n);

#endif
