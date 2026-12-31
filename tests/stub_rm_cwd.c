// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What src/files/rm_cwd.c asks of the rest of the system, for the programs that link the file
// commands without the shell core, scripts or Lua: no other shell, no script, no Lua script.

#include <stddef.h>

#if SOS_HAVE_NATIVE
#include "make/make.h"
#endif
#include "shell/script.h"
#include "shell/shell.h"
#if SOS_HAVE_LUA
#include "script/script_host.h"
#endif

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

#if SOS_HAVE_LUA
const char *script_host_cwd(unsigned i, const shell_t **s) {
    (void)i;
    *s = NULL;
    return NULL;
}
#endif
