// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// One archive job at a time, across all shells (docs/design/archives.md §5.2): fetch, and later
// gunzip, zcat, gzip and tar, each need tens of KB of heap for as long as they run, so while one
// runs the others are refused rather than two of them starving the heap together. Pure C (no
// SDK), host tested; main loop only.
//
// The slot has an owner, the shell's line (shell_job_owner(): an identity given when the line
// starts, which moves with it between foreground and background, docs/design/jobs.md §3.6): the
// commands of one pipeline (`fetch <url> - | tar x`, docs/design/binary-pipes.md §2) share it, and
// it is freed when the last of them ends.
// The owner is an opaque token (a count cast to a pointer): compared, never dereferenced.
//
//     const char *other = bigjob_try_begin("fetch", shell_job_owner(sh));
//     if (other) {
//         shell_bigjob_busy(sh, "", other);
//         return;
//     }
//     j->big = shell_job_owner(sh);   // kept in the job
//     ...                       // bigjob_end(j->big) when it ends, however it ends

#ifndef SOS_BIGJOB_H
#define SOS_BIGJOB_H

#include <stdbool.h>

// The message for a refused command, with the running one's name, when another shell holds the
// slot (shell_bigjob_busy() says which job when this shell does).
#define BIGJOB_BUSY_FMT "busy: %s is running in another shell\n"

// Start the job `name` (a string that outlives the job: the command's name as a literal) for
// `owner` (its line). Returns NULL if it may run: the slot was free, or `owner` holds it already
// (another command of the same line). Else the name the holder gave first.
const char *bigjob_try_begin(const char *name, const void *owner);

// One of `owner`'s jobs that bigjob_try_begin() admitted has ended: the slot is freed with the
// last. Harmless when `owner` holds nothing.
void bigjob_end(const void *owner);

// The job running, or NULL.
const char *bigjob_running(void);

// Its owner, or NULL when none runs.
const void *bigjob_holder(void);

#endif
