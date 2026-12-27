// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A WireGuard configuration file as wg-quick and the providers write it (`wg import`,
// docs/design/routing.md §7). Plain C, host tested and fuzzed.

#ifndef SOS_WG_FILE_H
#define SOS_WG_FILE_H

#include <stddef.h>

#include "net/wg_conf.h"
#include "shell/shell.h"

#define WG_FILE_MAX     4096u               // bytes of a file, and one

typedef enum {                              // what the file has and the board doesn't take
    WG_FILE_IPV6 = 1u << 0,
    WG_FILE_DNS_LEFT = 1u << 1,             // more than NET_DNS servers, or a search domain
    WG_FILE_OTHER = 1u << 2,                // MTU, ListenPort, Table, FwMark, SaveConfig
    WG_FILE_COMMANDS = 1u << 3,             // PreUp and its like: never run
} wg_file_left_t;

typedef struct {
    unsigned line;                          // of the error, 0: of no line
    unsigned left;                          // WG_FILE_*
} wg_file_note_t;

// Fills c from text: everything but `on`, the file's private key as an imported one. NULL, or why
// not: c is then as it was. Cuts text into pieces in place and needs a byte more than len there. The
// caller wipes text and c.
const char *wg_file_parse(char *text, size_t len, wg_conf_t *c, wg_file_note_t *note);

// The file at arg, as typed, in memory that is the caller's to wipe and free with wg_file_free().
// NULL: why has been said. net/wg_card.c.
char *wg_file_read(shell_t *sh, const char *arg, size_t *len);
void wg_file_free(char *text, size_t len);

#endif
