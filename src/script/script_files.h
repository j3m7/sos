// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The files a script keeps open (LR_FILES), on core 0: files/openfiles.h's calls, for any language. `*files`
// is the script's: NULL until its first call and once the last file is closed at its end. It must not move while a
// file is open. Core 0 only,
// tested on the host.

#ifndef SOS_SCRIPT_FILES_H
#define SOS_SCRIPT_FILES_H

#include <stdbool.h>
#include <stdint.h>

#include "files/openfiles.h"

// One call, as `who`, with `data` as openfiles_serve() has it. False: not finished, again on a later pass.
// ans->value < 0: *why says so in words. `changes`, unless NULL, is told of each path before a call changes it.
bool script_files_serve(openfiles_t **files, const fs_cred_t *who, const openfiles_req_t *req,
                        uint8_t *data, openfiles_ans_t *ans, const char **why, openfiles_told_t *changes, void *of);

// The script is over: close one of what it left open. False: nothing is, and the record is gone.
// *why: the close that failed, in words; else NULL.
bool script_files_close_one(openfiles_t **files, const char **why);

#endif
