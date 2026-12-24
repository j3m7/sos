// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Lua as script_host.c runs it (script/script_lang.h), and the `lua` command.

#ifndef SOS_LUA_LANG_H
#define SOS_LUA_LANG_H

#include "script/script_lang.h"
#include "shell/shell.h"

extern const script_lang_t lua_lang;

// `lua [<file> | -b <file> | -e <code>]`: script_host_command() (script/script_host.h) for Lua. A table's
// `runv` handler (shell.h).
void lua_command(shell_t *sh, int argc, char **argv);

#endif
