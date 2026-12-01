// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `logger`'s line into the log (core/logger.h).

#include "core/logger.h"

#include <string.h>

#include "core/log.h"

static log_quota_t quota;               // one for every shell

bool logger_line(int level, const char *io, const char *name, const char *msg) {
    if (!log_quota_take(&quota, LOGGER_PER_SEC))
        return false;
    unsigned refused = log_quota_dropped(&quota);
    if (refused)
        log_msg(SOS_LOG_USER | SOS_LOG_NOTICE,
                "logger: %u message%s refused (more than %d a second)", refused,
                refused == 1 ? "" : "s", LOGGER_PER_SEC);
    if (name && strcmp(name, io))
        log_msg(SOS_LOG_USER | level, "logger (%s %s): %s", io, name, msg);
    else
        log_msg(SOS_LOG_USER | level, "logger (%s): %s", io, msg);
    return true;
}
