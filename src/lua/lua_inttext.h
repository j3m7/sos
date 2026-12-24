// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// An integer's decimal text for the Lua sources (lua_port.h points their lua_integer2str here), as
// snprintf's "%lld" writes it, but with less code in flash for the 16 KB cache to hold: loops of
// tostring() or `..` with integers are faster, and vary less with where a build puts the code.
// They still vary: docs/benchmarks/README.md has figures.

#ifndef SOS_LUA_INTTEXT_H
#define SOS_LUA_INTTEXT_H

#define LUA_INTTEXT_MAX 21      // the smallest 64-bit integer, with its sign and the '\0'

// Writes n and a '\0' to buf, which has LUA_INTTEXT_MAX bytes or more; its length without the '\0'.
int sos_lua_inttext(char *buf, long long n);

#endif
