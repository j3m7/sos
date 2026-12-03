// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What cron.c needs from the board (cron_board.c), and the host tests fake: the clock and zone,
// the card and the table file, the cron_off setting, the crash marker, and a shell's end.
#ifndef SOS_CRON_PORT_H
#define SOS_CRON_PORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "shell/shell.h"

// timesync_clock_checked(): nothing is due before it (docs/design/cron.md §5.2).
bool cron_port_clock_checked(void);
// The time, UTC seconds since 1970.
int64_t cron_port_now(void);
// The saved zone's offset at t (seconds east of UTC): local = t + offset. 0 without a zone.
int32_t cron_port_offset(int64_t t);
// t (UTC) as shown to a person, "2026-12-03 03:15 CET", into buf.
void cron_port_show(int64_t t, char *buf, unsigned len);

// The mounted card's generation (sdcard_generation()); 0 with no card mounted.
uint32_t cron_port_card(void);
// /var/conf/cron.tab into buf: its length (0: no file), or -1 if it couldn't be read or is
// longer than size (*why then says so).
int cron_port_tab_read(char *buf, size_t size, const char **why);
// The whole table written to /var/conf/cron.tab (through a .part file and a rename): NULL, or
// why not.
const char *cron_port_tab_write(const char *buf, size_t len);

// settings()->cron_off, and saving it: false if the save failed (the setting is then unchanged).
bool cron_port_off(void);
bool cron_port_set_off(bool off);

// POWMAN scratch 5: the crash marker (§8). Kept across a watchdog or fault reset.
uint32_t cron_port_marker(void);
void cron_port_set_marker(uint32_t v);
// This boot followed a crash or watchdog reset: its name ("watchdog timeout", "fault", ...);
// else NULL (power-on, a reboot asked for, the reset pin).
const char *cron_port_crash(void);

// A session's name for the log: "console", "ssh <key name>".
const char *cron_port_session(const shell_t *sh);
// The runner shell is about to be freed (after shell_end() and shell_forget()): whatever else
// keeps a pointer to a shell lets go of it (Lua's prompt, mail's view).
void cron_port_shell_gone(shell_t *sh);

// A Lua task (`lua <file>`): started as `lua -b` starts a script, its log lines tagged `tag`.
// NULL with *handle set, or why it can't start (another script runs, not enough memory, a build
// without Lua). Its state by handle; a stop asked for ends it at a later poll.
enum { CRON_LUA_RUNNING, CRON_LUA_OK, CRON_LUA_FAILED, CRON_LUA_STOPPED };
const char *cron_port_lua_start(const char *path, const char *tag, uint32_t *handle);
int cron_port_lua_state(uint32_t handle);
void cron_port_lua_stop(uint32_t handle);

#endif
