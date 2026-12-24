// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The settings the shell's prompt reads (shell_prompt()): the default hostname, "sos". For a test
// with the real shell_core.c and no settings of its own. A shell without a user has "sos> ".

#ifndef SOS_STUB_HOSTNAME_H
#define SOS_STUB_HOSTNAME_H

#include "core/settings.h"

static sos_config_t stub_settings = {.hostname = CONFIG_DEFAULT_HOSTNAME};

const sos_config_t *settings(void) { return &stub_settings; }

#endif
