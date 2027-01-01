// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "script/script_rights.h"

bool script_may_control(const shell_t *sh, uint16_t starter) {
    return shell_is_root(sh) || (sh && sh->io && shell_uid(sh) == starter);
}

uint16_t program_uid(const shell_t *sh) {
    return sh && sh->io ? shell_uid(sh) : SHELL_UID_NOBODY;
}
