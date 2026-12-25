// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `lfs` for scripts, on core 1: directories as LuaFileSystem has them, by `require "lfs"`. There are dir,
// attributes, symlinkattributes, mkdir, rmdir and currentdir; no links, locks, touch, setmode or chdir.
// What differs: a directory that can't be read to its end raises, where LuaFileSystem's loop just ends; a
// symbolic link is never followed; `blocks` and `blksize` aren't there, as on Windows.
//
// A page of names comes from core 0 at a time (script_list()), which finds the place again by itself: any
// number of directories can be gone through at once, and one that was left is nothing to clean up.

#ifndef SOS_LUA_LFS_H
#define SOS_LUA_LFS_H

#include "lua.h"

// For package.preload. After lua_file_push(), whose requests it uses.
int lua_lfs_open(lua_State *L);

#endif
