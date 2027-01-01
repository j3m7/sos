// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Tab at the Python prompt: the names that could finish what is typed. Runs between lines.

#ifndef SOS_PYTHON_PY_COMPLETE_H
#define SOS_PYTHON_PY_COMPLETE_H

#include <stddef.h>

// Characters of what Tab completes: names joined by '.'.
#define PY_COMPLETE_CHARS "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_."

// The names that could finish `token` ("js", "json.du", "a.b."), each written whole into `out` with a NUL after
// it, `cap` bytes at most; those that don't fit are left out. Returns the bytes written. Nothing typed offers
// nothing, and a name that starts with '_' is offered only once its '_' is typed.
//
// Only dictionaries are looked at: no property, __getattr__ or other code of the script's runs, and what a module
// answers by code isn't found (sys.path). Nothing is allocated and nothing raises. Names that aren't plain ASCII
// identifiers are left out.
size_t py_complete(const char *token, char *out, size_t cap);

#endif
