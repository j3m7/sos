// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

// The `key`, `user`, `group`, `id` and `ssh` commands (shell/shell.c lists them; `group` and `id`
// are group_cmd.c's).

#ifndef SOS_SSH_CMD_H
#define SOS_SSH_CMD_H

#include <stdbool.h>

#include "shell/shell.h"

// `key [list] | key add <users> [line] | key del <n> [user|+sudo]`
void key_command(shell_t *sh, char *args);
// `user [list] | user add <name> | user del <name>`
void user_command(shell_t *sh, char *args);
// `group [list] | group add|del <name> | group join|leave <group> <user>...`
void group_command(shell_t *sh, char *args);
// `id [<user>]`: the uid, gid and groups
void id_command(shell_t *sh, char *args);
void whoami_command(shell_t *sh, int argc, char **argv);
void groups_command(shell_t *sh, int argc, char **argv);
// `config reset` (shell.c), before the users are erased: every user's Lua script is stopped and
// every credential record becomes "nobody"'s, so that nothing runs on as a uid a new user will be
// given (the uids start over: docs/design/permissions.md §8). The sessions end at sshd's next
// pass, no user being left; a user added afterwards has no record to log in with until the board
// restarts, and `user add` says so. Returns how many scripts were stopped (0 or 1).
unsigned user_reset_all(void);
void ssh_command(shell_t *sh, char *args);      // `ssh`: SSH server status
void attach_command(shell_t *sh, int argc, char **argv);   // `attach [d<n> | <n>]`
extern const shell_values_t attach_labels;      // what Tab offers after `attach`
extern const shell_word_t key_words[];          // what Tab offers after `key`
extern const shell_word_t user_words[];         // ... and after `user`
extern const shell_word_t group_words[];        // ... and after `group`
extern const shell_values_t user_name_values;   // the users, root first: Tab after `id`

// Parse and add one authorized_keys line for the users in `users` (names, comma-separated, root
// among them), `key add` and `setup`. A key already trusted gains the users. Returns true if
// the key was added or gained one, false (and the failed job status) if not.
bool key_add_line(shell_t *sh, const char *line, const char *users);

#endif
