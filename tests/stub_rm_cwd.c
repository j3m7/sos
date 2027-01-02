// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What src/files/rm_cwd.c asks of the rest of the system, for the programs that link the file
// commands without the shell core or scripts: no other shell, no script.

#include <stddef.h>

#if SOS_HAVE_NATIVE
#include "make/make.h"
#endif
#include "shell/script.h"
#include "shell/shell.h"

shell_t *shell_nth(unsigned i) {
    (void)i;
    return NULL;
}

const char *script_cwd_nth(unsigned i, const shell_t **s) {
    (void)i;
    (void)s;
    return NULL;
}

#if SOS_HAVE_NATIVE
const char *make_cwd_nth(unsigned i, const shell_t **s) {
    (void)i;
    (void)s;
    return NULL;
}
#endif
