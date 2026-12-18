// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_LUA_OPTS_H
#define SOS_LUA_OPTS_H

// The options before a script, shared by the `lua` command (lua_host.c) and cron's Lua tasks
// (cron.c): `-p`, the script's state in the PSRAM pool (docs/design/psram.md §6), and `-m <size>`,
// the most it may allocate for this run (#1137), in either order, each at most once. Pure C, in
// every build (cron reads its table without Lua too): tests/test_lua_opts.c.

#include <stdbool.h>
#include <stdint.h>

// The options as the usage line shows them.
#define LUA_OPTS_USE "[-p] [-m <size>]"

typedef struct {
    bool psram;             // -p
    uint32_t limit;         // -m's bytes; 0: the default for the pool (memlimit.h)
} lua_opts_t;

// A size for -m: a whole number of bytes, or of KB or MB with K or M after it (either case,
// "512K", "2m"), within MEMLIMIT_LUA_MIN to MEMLIMIT_LUA_MAX (16 KB to 8 MB). NULL with *bytes
// set, or why not, in words for after "lua: ".
const char *lua_opts_size(const char *s, uint32_t *bytes);

// Takes the options from argv[*at] on, stopping at the first word that is neither, and moves *at
// past them. NULL with *o filled (zeroed first), or why not, in words for after "lua: ": -m
// without a size or with a bad one, an option given twice.
const char *lua_opts_take(int argc, char *const *argv, int *at, lua_opts_t *o);

// A size as the messages and `lua ps` show it: "128 KB", "2 MB", or bytes when neither is whole.
// Returns `out`.
const char *lua_opts_size_text(uint32_t bytes, char *out, unsigned cap);

#endif
