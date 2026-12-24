// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// core/settings.h's ways to save, for a test with a `static sos_config_t config` of its own: they
// keep to the same rules (tests/test_settings.c has the real ones), with nothing in flash.
// `cant_save` is why nothing can be saved now (NULL: it can), `saves` counts what was.

#ifndef SOS_SETTINGS_STUB_H
#define SOS_SETTINGS_STUB_H

#include <stdint.h>
#include <string.h>

#include "core/settings.h"

static const char *cant_save;
static int saves;

const sos_config_t *settings(void) { return &config; }
const char *settings_may_save(void) { return cant_save; }

const char *settings_change(settings_change_fn fn, void *arg) {
    if (cant_save)
        return cant_save;
    sos_config_t copy = config;
    const char *why = fn(&copy, arg);
    if (why)
        return why;
    config = copy;
    saves++;
    return NULL;
}

const char *settings_take_away(settings_change_fn fn, void *arg, bool *held) {
    const char *why = fn(&config, arg);
    *held = !why && cant_save;
    if (!why && !cant_save)
        saves++;
    return why ? why : cant_save;
}

const char *settings_set_bytes(size_t offset, const void *from, size_t len) {
    if (cant_save)
        return cant_save;
    memcpy((uint8_t *)&config + offset, from, len);
    saves++;
    return NULL;
}

#endif
