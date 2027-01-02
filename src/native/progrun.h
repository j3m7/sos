// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The command line that a native program runs, on core 0 (docs/design/program-lines.md; native/abi.h SOS_CALL_RUN). The
// shell on which the program has its full screen runs it, as it once ran `watch`'s, and keeps the output; or, for one without a screen
// (SOS_RUN_THROUGH), the shell whose job the program is, as a script's line. Core 0's main loop
// only, as everything of a shell is: the program may be on either core.

// Why `a && b &`
#ifndef SOS_PROGRUN_H
#define SOS_PROGRUN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/log.h"
#include "native/abi.h"
#include "shell/shell.h"

#define PROGRUN_BY 160                   // as much of who started it as the log's line can have
#define PROGRUN_LOGGED 4                // root's lines that are known to be in the log

// One program's, from its first line until it is freed.
typedef struct progrun {
    bool open;                          // the handle is the program's
    bool through;                       // the line, or the last one, is SOS_RUN_THROUGH's
    bool ran_through;                   // one of that kind has begun: what it leaves half done is the program's to clean up
    bool in_step;                       // the caller's: this is a step of the program's job. A line that goes through is touched only then
    bool stepping;                      // its shell is in it: an end that comes now waits for the step's
    bool ending;
    bool gone;                          // freed meanwhile: as the step returns
    shell_t *sh;                        // while the line runs: whose it is. Else NULL
    uint16_t state, flags;              // as in sos_run_info_t
    char *text;                         // its output once it is over (HEAP_EDIT)
    size_t keep, len, at;
    char line[SHELL_LINE_MAX + 1];      // SOS's own copy: the shell's words point into it while it runs
    char why[sizeof((sos_run_info_t *)0)->why];
    char logged[PROGRUN_LOGGED][SHELL_LINE_MAX + 1];
    unsigned next_logged;
    log_spare_t spare;
    shell_through_t line_of;            // one that goes through
    char by[PROGRUN_BY];                // the caller's: who started it, for the log, once its shell has gone
    struct progrun *next;               // the caller's: of those whose program has gone before the line's job could end it
    const void *job;                    // ... and that job
} progrun_t;

// The request's `len` bytes at `data`, in the step of the shell's job that the program's screen is: the handle, or an error.
// `name`: the program's, for the log; `cwd`: where it was started, for a line that goes through.
int32_t progrun_start(progrun_t *r, shell_t *sh, const char *name, const char *cwd, const uint8_t *data, uint32_t len);
// Does the request want its line's output to go through?
bool progrun_wants_through(const uint8_t *data, uint32_t len);
// Once in every such step. True: it is over since this one.
bool progrun_step(progrun_t *r);
// The answers to the program's requests; `data` has SOS_IO_MAX bytes, *out how many of them count.
int32_t progrun_info(const progrun_t *r, uint32_t room, uint8_t *data, uint32_t *out);
int32_t progrun_read(progrun_t *r, uint32_t room, uint8_t *data, uint32_t *out);
// The line ends here if it still runs, whoever wants that: the program by its close, its screen that goes, or its end. Its output
// goes too. Nothing when it has ended. NULL is ignored.
void progrun_end(progrun_t *r);
// The same of a line that goes through, and the program may still ask: it was stopped. In its job's step.
void progrun_stopped(progrun_t *r);
// The same, and its memory (HEAP_NATIVE).
void progrun_free(progrun_t *r);

#endif
