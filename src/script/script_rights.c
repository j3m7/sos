// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "script/script_rights.h"

#if SOS_HAVE_FILES
#include "cron/cron.h"
#endif

bool script_started_by_schedule_or_boot(const shell_t *sh) {
    if (!sh)
        return true;
#if SOS_HAVE_FILES
    // The runner is whoever's entry it runs: only root's schedule is the one that may.
    return cron_is_runner(sh) && shell_is_root(sh);
#else
    return false;
#endif
}

bool script_may_control(const shell_t *sh, uint16_t starter) {
    return shell_is_root(sh) || (sh && sh->io && shell_uid(sh) == starter);
}

uint16_t script_uid_of(uint16_t uid) {
    return shell_user_is_root(uid) ? SHELL_UID_NOBODY : uid;
}

uint16_t script_uid(const shell_t *sh) {
    if (!sh || !sh->io)
        return SHELL_UID_NOBODY;
    return script_uid_of(shell_uid(sh));
}

uint16_t program_uid(const shell_t *sh) {
    return sh && sh->io ? shell_uid(sh) : SHELL_UID_NOBODY;
}

uint16_t script_gate_uid(const shell_t *sh, uint16_t bg_uid) {
    if (sh)
        return sh->io ? shell_uid(sh) : SHELL_UID_NOBODY;
    return bg_uid == SHELL_UID_NOBODY ? SHELL_UID_ROOT : bg_uid;
}
