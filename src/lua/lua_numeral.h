// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The string-to-float conversion the Lua sources use (lua_port.h points their strtod here): the C
// library's strtod, for numerals of a bounded length. Its work and memory grow with the number of
// digits, and its memory comes from the heap outside a script's limit, so a longer text isn't
// converted.

#ifndef SOS_LUA_NUMERAL_H
#define SOS_LUA_NUMERAL_H

// The longest text Lua converts to a float, leading and trailing spaces included: Lua's own
// limit for its second try at a numeral (L_MAXLENNUM in lobject.c).
#define LUA_NUMERAL_MAX 200

// strtod(s, end) when s is at most LUA_NUMERAL_MAX characters long; otherwise nothing is
// converted: returns 0 with *end = s (if end isn't NULL), as for text that isn't a number.
double sos_lua_strtod(const char *s, char **end);

#endif
