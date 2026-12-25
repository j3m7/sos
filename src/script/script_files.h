// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The files a script keeps open (LR_FILES), on core 0: files/openfiles.h's calls, for any language. The
// record is there from the first call until the last file is closed at the script's end. Core 0 only,
// tested on the host.

#ifndef SOS_SCRIPT_FILES_H
#define SOS_SCRIPT_FILES_H

#include <stdbool.h>
#include <stdint.h>

#include "files/openfiles.h"

// One call, as `who`, with `data` as openfiles_serve() has it. False: not finished, again on a later pass.
// ans->value < 0: *why says so in words.
bool script_files_serve(const fs_cred_t *who, const openfiles_req_t *req, uint8_t *data,
                        openfiles_ans_t *ans, const char **why);

// The script is over: close one of what it left open. False: nothing is, and the record is gone.
// *why: the close that failed, in words; else NULL.
bool script_files_close_one(const char **why);

// Anything of the last script's still there?
bool script_files_left(void);

#endif
