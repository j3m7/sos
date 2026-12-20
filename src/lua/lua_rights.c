// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "lua/lua_rights.h"

#if SOS_HAVE_FILES
#include "cron/cron.h"
#endif

bool lua_started_by_schedule_or_boot(const shell_t *sh) {
    if (!sh)
        return true;
#if SOS_HAVE_FILES
    return cron_is_runner(sh);
#else
    return false;
#endif
}

bool lua_may_control(const shell_t *sh, uint16_t starter) {
    return shell_is_root(sh) || (sh && sh->io && sh->uid == starter);
}

uint16_t lua_script_uid(const shell_t *sh) {
    if (!sh || !sh->io || shell_user_is_root(sh->uid))
        return SHELL_UID_NOBODY;
    return sh->uid;
}
