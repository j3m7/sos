// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Python as core 0 sees it: its description for script/script_host.c, and the `python` command
// (docs/design/micropython.md §7).

#ifndef SOS_PYTHON_PY_LANG_H
#define SOS_PYTHON_PY_LANG_H

#include "script/script_lang.h"

struct shell;

extern const script_lang_t py_lang;
extern const core1_kind_t py_kind;              // py_core1.c

// `python [<file> [<arg>...] | -b <file> [<arg>...] | -e <code>]`: script_host_command() for Python.
void python_command(struct shell *sh, int argc, char **argv);

#endif
