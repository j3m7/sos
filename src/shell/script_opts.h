// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_SCRIPT_OPTS_H
#define SOS_SCRIPT_OPTS_H

// The options before a script, shared by the `lua` command (script_host.c) and cron's Lua tasks
// (cron.c): `-p` or `-s`, the script's state in the PSRAM pool or in SRAM (docs/design/lua-arena.md
// §5.2; neither: PSRAM on a board that has it), `-m <size>`, the most it may allocate for this
// run (#1137), and `-f`, no start with a stack in PSRAM (script_mem.h), in any order, each at most once. Pure C, in every build (cron reads its table
// without Lua too): tests/test_script_opts.c.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The options as the usage line shows them.
#define SCRIPT_OPTS_USE "[-p | -s] [-m <size>] [-f]"

typedef struct {
    bool psram;             // -p: PSRAM, or refused where there is none
    bool sram;              // -s: SRAM; accepted, and no change, on a board with no PSRAM
    bool fast;              // -f: its stack in SRAM, or refused; always so on a board with no PSRAM
    uint32_t limit;         // -m's bytes; 0: the default for the pool (memlimit.h)
} script_opts_t;

// A size for -m: a whole number of bytes, or of KB or MB with K or M after it (either case,
// "512K", "2m"), within MEMLIMIT_LUA_MIN to MEMLIMIT_LUA_MAX (16 KB to 8 MB). NULL with *bytes
// set, or why not, in words for after "lua: ".
const char *script_opts_size(const char *s, uint32_t *bytes);

// Takes the options from argv[*at] on, stopping at the first word that is none, and moves *at
// past them. NULL with *o filled (zeroed first), or why not, in words for after "lua: ": -m
// without a size or with a bad one, an option given twice, -p with -s.
const char *script_opts_take(int argc, char *const *argv, int *at, script_opts_t *o);

// A size as the messages and `ps` show it: "128 KB", "2 MB", or bytes when neither is whole.
// Returns `out`.
const char *script_opts_size_text(uint32_t bytes, char *out, unsigned cap);

// Pack `n` words into `buf`, each with its NUL ("a\0b c\0\0" for {"a", "b c", ""}), and return
// the bytes that takes: 0 for no words. With `buf` NULL it only counts.
size_t script_args_pack(char *buf, int n, char *const *words);

#endif
