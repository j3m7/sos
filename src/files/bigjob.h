// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// One archive job at a time, across all shells (docs/design/archives.md §5.2): fetch, and later
// gunzip, zcat, gzip and tar, each need tens of KB of heap for as long as they run, so while one
// runs the others are refused rather than two of them starving the heap together. Pure C (no
// SDK), host tested; main loop only.
//
// The slot has an owner, the shell's job (shell_job_owner(): a background job's entry, else the
// shell, docs/design/jobs.md §3.6): the commands of one pipeline (`fetch <url> - | tar x`,
// docs/design/binary-pipes.md §2) share it, and it is freed when the last of them ends.
//
//     const char *other = bigjob_try_begin("fetch", shell_job_owner(sh));
//     ...                       // keep that owner in the job (j->big = shell_job_owner(sh)):
//                               // Ctrl-Z, `bg` and `fg` move the job between shell and entry
//     if (other) {
//         shell_printf(sh, BIGJOB_BUSY_FMT, other);
//         return;
//     }
//     ...                       // bigjob_end(j->big) when it ends, however it ends

#ifndef SOS_BIGJOB_H
#define SOS_BIGJOB_H

#include <stdbool.h>

// The message for a refused command, with the running one's name.
#define BIGJOB_BUSY_FMT "busy: %s is running in another shell\n"

// Start the job `name` (a string that outlives the job: the command's name as a literal) for
// `owner` (its shell). Returns NULL if it may run: the slot was free, or `owner` holds it already
// (another command of the same line). Else the name the holder gave first.
const char *bigjob_try_begin(const char *name, const void *owner);

// One of `owner`'s jobs that bigjob_try_begin() admitted has ended: the slot is freed with the
// last. Harmless when `owner` holds nothing.
void bigjob_end(const void *owner);

// The job running, or NULL.
const char *bigjob_running(void);

#endif
