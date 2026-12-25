// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// sos.dir(path) and sos.list(path) (#990): a directory's entries, as {name=, size=, dir=} tables.
// sos.list gathers them all into one table, so a directory of more than some hundreds of entries
// doesn't fit in a script's 128 KB. sos.dir is an iterator that holds one page of entries (at
// most SCRIPT_REQ_DATA bytes) whatever the directory's size:
//
//     for e in sos.dir("/var/mail/inbox/cur") do ... end
//
// Pages come from core 0 (script_held_list()) through page(): each continues after a place in the
// directory, not a count, so the loop may delete the entries it is given (or any others) and still
// gets every other entry once. The iterator's state is also the generic for's to-be-closed value
// (since Lua 5.4), so a loop that ends early (break, an error, Ctrl-C) lets core 0 drop its hold on the
// directory at once (close()); one run to the end needs nothing (core 0 lets go at the end). An
// iterator driven by hand, outside a for, gets no close: core 0 lets go after SCRIPT_HELD_IDLE_US.
// A failed page (no such directory, a card change, the directory replaced, Ctrl-C) raises
// "<path>: <why>": a loop never ends as if the listing were complete.
//
// Pure Lua C API: lua_core1.c gives it page() and close() over its requests; the host test gives
// it script_held_list() over the card in memory and over ext4 (tests/test_lua_dir.c).

#ifndef SOS_LUA_DIR_H
#define SOS_LUA_DIR_H

#include <stdint.h>

#include "lua.h"

// One page of `path` after the place *resume (0: the start), checked against the identity *id
// (0: none), as script_list() gives it (script_bridge.h has the form): *count entries packed in *data (*len bytes;
// they stay there until the next request), and *resume, *id updated. NULL, or why it failed.
// It may raise (Ctrl-C).
typedef const char *(*lua_dir_page_fn)(lua_State *L, const char *path, uint64_t *resume,
                                       uint32_t *id, const uint8_t **data, uint32_t *len,
                                       int64_t *count);

// A loop over `path` ended before the directory's end: core 0 may let go of it.
typedef void (*lua_dir_close_fn)(lua_State *L, const char *path);

// Register the iterator's metatable and the two functions (once per Lua state).
void lua_dir_init(lua_State *L, lua_dir_page_fn page, lua_dir_close_fn close);

// sos.dir: push the generic for's four values for `path` (already resolved, at most
// SCRIPT_REQ_PATH_MAX - 1 bytes): the iterator, its state, nil, and the state again (to be closed).
// The first page is read now, so a missing directory raises here. Returns 4.
int lua_dir_open(lua_State *L, const char *path);

// sos.list: push one table of every entry of `path`, or nil and why. Returns 1 or 2.
int lua_dir_list(lua_State *L, const char *path);

#endif
