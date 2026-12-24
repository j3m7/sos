// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A small record format for the read-only tables a script asks core 0 for (sos.sensors, sos.mem,
// ...; the LR_INFO request in script_bridge.h). Core 0 writes named values and nested tables into
// the request's data with the writer below; core 1 turns them into one table of the script's
// language (Lua: lua/lua_info.h). So a new table needs code on core 0 only.
//
// Records, back to back, in the byte order of the chip (both cores are the same):
//   type (1 byte), then for every type but '}': name length (1 byte) and the name, then
//   'i' int64 | 'n' double | 'b' 1 byte (0 or 1) | 's' uint16 length and the bytes |
//   '{' nothing (a table starts) | '}' no name, nothing (the table ends).
// Tables nest at most SCRIPT_INFO_DEPTH deep. A record with an empty name (length 0) goes at the next
// array index of its table instead (t[#t + 1]), so a table can be a list of tables.

#ifndef SOS_SCRIPT_INFO_H
#define SOS_SCRIPT_INFO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SCRIPT_INFO_DEPTH 4

typedef struct {
    uint8_t *buf;
    size_t cap, len;
    int depth;
    bool failed;                // out of room, a name too long, or tables unbalanced
} script_info_t;

void script_info_begin(script_info_t *w, uint8_t *buf, size_t cap);
void script_info_int(script_info_t *w, const char *name, int64_t v);
void script_info_num(script_info_t *w, const char *name, double v);
void script_info_bool(script_info_t *w, const char *name, bool v);
void script_info_str(script_info_t *w, const char *name, const char *s);  // NULL: nothing written
void script_info_open(script_info_t *w, const char *name);
void script_info_close(script_info_t *w);

// Bytes written, or 0 if anything failed (then the buffer holds nothing usable).
size_t script_info_end(script_info_t *w);

#endif
