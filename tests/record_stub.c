// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// For the host programs that link files.c (and so the record of changes, src/shell/record.c) but
// check nothing in the log: log_msg() keeps nothing. Programs that read the record define their
// own log_msg().

#include "core/log.h"

void log_msg(int priority, const char *fmt, ...) {
    (void)priority;
    (void)fmt;
}
