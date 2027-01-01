// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Who may start a native program (docs/design/native.md): who passes the gate /sys/bin/native may start any; everybody with a
// name may start one that root installed, by its name. One answer for the start itself (native/run_host.c) and for `which`,
// `help` and Tab (files/byname_fs.c).

#ifndef SOS_MAYSTART_H
#define SOS_MAYSTART_H

#include <stdbool.h>

#include "fs/fs.h"

// May `who` start the program in the open file `f`, which `who` was able to open with FS_O_EXEC: that question comes first and isn't
// asked here. `path` is its name as path_resolve() makes it. `by_name`: it was started by its name or its path as the first word of a line,
// not as `native <file>`. Then it may also be one that is installed: /var/bin/<name>, root's alone (rootalone.h), on a card of this
// configuration. A shell with no user gets through the gate only. `f` NULL: the gate alone is asked.
// False: *why is the gate's (stage_gate_allows()), FS_OK for a gate that is read and closed.
bool native_may_start(const fs_cred_t *who, bool by_name, const fs_file_t *f, const char *path, fs_err_t *why);

#endif
