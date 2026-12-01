// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// sos_version and sos_describe for tests that link shell_core.c (its greeting prints them). The
// firmware's are generated at build time by cmake/version.cmake.

#include "core/version.h"

const char *const sos_version = "0123456789ab";
const char *const sos_describe = "0123456789ab";
