// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The tunable memory limits of a test build: see memlimit.h. In RAM only: nothing here is ever
// written to flash or to the card.

#ifndef SOS_TEST_COMMANDS
#error "memlimit.c is a test tool and belongs only in test builds (-DSOS_TEST_COMMANDS=ON)"
#endif

#include "core/memlimit.h"

#include <string.h>

static const memlimit_info_t info[MEMLIMIT_COUNT] = {
    [MEMLIMIT_LUA] = {"lua", "bytes", MEMLIMIT_LUA_DEFAULT, MEMLIMIT_LUA_MIN, MEMLIMIT_LUA_MAX},
    [MEMLIMIT_LUA_PSRAM] = {"lua-psram", "bytes", MEMLIMIT_LUA_PSRAM_DEFAULT, MEMLIMIT_LUA_MIN,
                            MEMLIMIT_LUA_MAX},
    [MEMLIMIT_TAR_PATHS] = {"tar", "paths", MEMLIMIT_TAR_PATHS_DEFAULT, MEMLIMIT_TAR_PATHS_MIN,
                            MEMLIMIT_TAR_PATHS_MAX},
    [MEMLIMIT_GZIP_WINDOW] = {"gzip-window", "bytes", MEMLIMIT_GZIP_WINDOW_DEFAULT,
                              MEMLIMIT_GZIP_WINDOW_MIN, MEMLIMIT_GZIP_WINDOW_MAX},
    [MEMLIMIT_GZIP_MEM] = {"gzip-mem", "level", MEMLIMIT_GZIP_MEM_DEFAULT, MEMLIMIT_GZIP_MEM_MIN,
                           MEMLIMIT_GZIP_MEM_MAX},
    [MEMLIMIT_EXT4_CACHE] = {"ext4-cache", "blocks", MEMLIMIT_EXT4_CACHE_DEFAULT,
                             MEMLIMIT_EXT4_CACHE_MIN, MEMLIMIT_EXT4_CACHE_MAX},
    [MEMLIMIT_EXT4_BUDGET] = {"ext4-budget", "bytes", MEMLIMIT_EXT4_BUDGET_DEFAULT,
                              MEMLIMIT_EXT4_BUDGET_MIN, MEMLIMIT_EXT4_BUDGET_MAX},
    [MEMLIMIT_EDIT_TEXT] = {"edit", "bytes", MEMLIMIT_EDIT_TEXT_DEFAULT, MEMLIMIT_EDIT_TEXT_MIN,
                            MEMLIMIT_EDIT_TEXT_MAX},
};

static uint32_t now[MEMLIMIT_COUNT];        // 0: the default

uint32_t memlimit_get(memlimit_t id) {
    if ((unsigned)id >= MEMLIMIT_COUNT)
        return 0;
    return now[id] ? now[id] : info[id].def;
}

const memlimit_info_t *memlimit_info(memlimit_t id) {
    return (unsigned)id < MEMLIMIT_COUNT ? &info[id] : NULL;
}

bool memlimit_set(const char *name, uint32_t value, memlimit_t *id, const char **why) {
    for (unsigned i = 0; i < MEMLIMIT_COUNT; i++) {
        if (strcmp(name, info[i].name))
            continue;
        if (value < info[i].min || value > info[i].max) {
            *why = "out of range";
            return false;
        }
        if (i == MEMLIMIT_TAR_PATHS && value % MEMLIMIT_TAR_PATHS_STEP) {
            *why = "not a multiple of 512";
            return false;
        }
        if (i == MEMLIMIT_GZIP_WINDOW && (value & (value - 1))) {
            *why = "not a power of two";
            return false;
        }
        now[i] = value == info[i].def ? 0 : value;
        if (id)
            *id = (memlimit_t)i;
        return true;
    }
    *why = "no such limit";
    return false;
}

memlimit_parse_t memlimit_parse(const char *s, uint32_t *out) {
    size_t len = s ? strlen(s) : 0, digits = s ? strspn(s, "0123456789") : 0;
    uint32_t unit = 1;
    if (digits && digits + 1 == len && (s[digits] == 'K' || s[digits] == 'k'))
        unit = 1024;
    else if (digits && digits + 1 == len && (s[digits] == 'M' || s[digits] == 'm'))
        unit = 1024 * 1024;
    else if (!digits || digits != len)
        return MEMLIMIT_NOT_A_NUMBER;
    while (digits > 1 && *s == '0') {           // leading zeros don't count toward the length
        s++;
        digits--;
    }
    if (digits > 7)                             // past 9,999,999: past every range
        return MEMLIMIT_TOO_LARGE;
    uint32_t v = 0;
    for (size_t i = 0; i < digits; i++)
        v = v * 10 + (uint32_t)(s[i] - '0');
    if (v > MEMLIMIT_LUA_MAX / unit)            // the largest of the ranges
        return MEMLIMIT_TOO_LARGE;
    *out = v * unit;
    return MEMLIMIT_PARSED;
}

bool memlimit_changed(memlimit_t id) {
    return (unsigned)id < MEMLIMIT_COUNT && now[id] != 0;
}

void memlimit_reset(void) {
    memset(now, 0, sizeof(now));
}
