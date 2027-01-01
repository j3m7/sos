// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What cron.c needs from the board (cron_board.c), and the host tests fake: the clock and zone,
// the card and its files, the cron_off setting, the crash marker, and a shell's end.
#ifndef SOS_CRON_PORT_H
#define SOS_CRON_PORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fs/fs.h"
#include "script/script_opts.h"
#include "shell/shell.h"

// timesync_clock_checked(): nothing is due before it (docs/design/cron.md §5.2).
bool cron_port_clock_checked(void);
// The time, UTC seconds since 1970.
int64_t cron_port_now(void);
// When the next UTC minute starts, on the main loop's clock (time_us_64()): its tick's pass.
uint64_t cron_port_next_minute_us(void);
// The saved zone's offset at t (seconds east of UTC): local = t + offset. 0 without a zone.
int32_t cron_port_offset(int64_t t);
// t (UTC) as shown to a person, "2026-12-03 03:15 CET", into buf.
void cron_port_show(int64_t t, char *buf, unsigned len);
// The saved zone's rule as a number that changes when the rule does (`timectl zone`, `config
// reset`): a new rule restarts the tick (cron_tick()), as a clock step does.
uint32_t cron_port_zone(void);

// The mounted card's id (fs_card_id()); 0 with no card mounted.
uint32_t cron_port_card(void);
// Mounts the card that is in the socket (sdcard_mount_retry()), with none mounted now. NONE: there is none, or it is to stay
// unmounted (`sd unmount`, a card job); FAILED: there is one, and it can't be mounted now.
typedef enum { CRON_MOUNTED, CRON_MOUNT_NONE, CRON_MOUNT_FAILED } cron_mount_t;
cron_mount_t cron_port_mount(void);
// False on a card that isn't adopted (fs_card_not_adopted(), docs/design/permissions.md §6):
// no entry starts.
bool cron_port_card_adopted(void);

// Whether a script a scheduled line names (`sh <file>`, `lua <file>`; an absolute path) may run as
// `who`, the credential of the entry's user: NULL, or why not (the file layer's words: "not marked
// to run: chmod +x", "permission denied", "no such file"). The test of docs/design/permissions.md
// §3 for whoever the entry runs as.
const char *cron_port_may_run(const fs_cred_t *who, const char *path);

// Does `name` mean a program in /var/bin for this user, at the prompt too (files_byname_installed())?
bool cron_port_installed(const fs_cred_t *who, uint16_t uid, const char *name);

// Who an entry may belong to (docs/design/permissions.md §8.1). uid 0 is root, always a user.
// The name of uid into name (size SHELL_USER_MAX + 1) and true when that uid is a user now; false
// for a uid nobody has (removed, or from another configuration's card).
bool cron_port_user(uint16_t uid, char *name, size_t size);
// The uid of the user called name ("root" is 0), or -1.
int cron_port_uid(const char *name);
// uid's credential for a task (files_cred_own()): root's for 0, NULL for a user the credential
// table has no record for (§8): the run is then refused.
const fs_cred_t *cron_port_cred(uint16_t uid);
// Where that user's task starts (files_home_dir()): their home (root's is /root), "/" with none.
void cron_port_home(uint16_t uid, const char *name, char *out, size_t cap);
// Whether the file at `path` (resolved) can be changed by someone but root and uid: NULL, or why
// (files_untrusted_why(), and `at` as there).
const char *cron_port_untrusted(uint16_t uid, const char *path, char *at, size_t at_size);

// A user's task output (docs/design/permissions.md §8.1): `line` appended to `<home>/cron.log`
// as `who`, the entry's user, private; past USER_LOG_MAX the file becomes cron.log.1 (replacing
// one) and a new one starts. NULL, or why the line wasn't written (no home, no room).
#define CRON_USER_LOG "cron.log"
#define CRON_USER_LOG_MAX (64u * 1024u)
const char *cron_port_user_log(const fs_cred_t *who, const char *home, const char *line);

// Files on the card, for /var/conf/cron.tab and its .part and .old (cron.c writes the table
// through them in an order a crash can't lose it in).
#define CRON_FILE_NONE (-2)         // no such file
// path into buf: its length, CRON_FILE_NONE, or -1 if it couldn't be read or is longer than
// size (*why then says so).
int cron_port_read(const char *path, char *buf, size_t size, const char **why);
// buf as the whole of path (made, or emptied first; /var/conf made if need be): NULL, or why not.
const char *cron_port_write(const char *path, const char *buf, size_t len);
// from renamed to (which isn't there): 0, CRON_FILE_NONE if from isn't there, or -1.
int cron_port_rename(const char *from, const char *to);
// path removed: 0, CRON_FILE_NONE if it wasn't there, or -1.
int cron_port_unlink(const char *path);

// settings()->cron_off, and saving it: false if the save failed (the setting is then unchanged).
bool cron_port_off(void);
const char *cron_port_set_off(bool off);     // NULL, or why it couldn't be saved

// POWMAN scratch 5: the crash marker (§8). Kept across a watchdog or fault reset.
uint32_t cron_port_marker(void);
void cron_port_set_marker(uint32_t v);
// This boot followed a crash or watchdog reset: its name ("watchdog timeout", "fault", ...);
// else NULL (power-on, a reboot asked for, the reset pin).
const char *cron_port_crash(void);

// A session's name for the log: "console", "ssh <key name>".
const char *cron_port_session(const shell_t *sh);
// The runner shell is about to be freed (after shell_end() and shell_forget()): whatever else
// keeps a pointer to a shell lets go of it (Lua's prompt).
void cron_port_shell_gone(shell_t *sh);

// A Lua task (`lua [-p | -s] [-m <size>] [-f] <file>`): started as `lua -b` starts a script, with the line's
// options (`opts`), its log lines tagged `tag`. NULL with *handle set, or why it can't start
// (another script runs, not enough memory, -p without PSRAM, a build without Lua). Its state by
// handle; a stop asked for ends it at a later poll.
enum { CRON_LUA_RUNNING, CRON_LUA_OK, CRON_LUA_FAILED, CRON_LUA_STOPPED };
// The script runs as uid (name, for `ps`), from that user's home.
const char *cron_port_lua_start(const char *path, const char *tag, const script_opts_t *opts,
                                uint16_t uid, const char *name, uint32_t *handle);
// Why the boot script, as it is now, isn't run, and what to do first (script_host_boot_refused()), or NULL.
#define CRON_BOOT_TODO 96
const char *cron_port_boot_refused(char *todo, size_t size);
// A card's table was read. In a build without Lua the log says once a boot that a boot script isn't started;
// with Lua its start says what there is to say.
void cron_port_boot_note(void);
bool cron_port_has_lua(void);
int cron_port_lua_state(uint32_t handle);
// Core 1, for a line that starts a compiled program: ENDING is a program that was stopped and is gone soon.
typedef enum { CRON_CORE1_FREE, CRON_CORE1_TAKEN, CRON_CORE1_ENDING } cron_core1_t;
cron_core1_t cron_port_core1(void);
void cron_port_lua_stop(uint32_t handle);

#endif
