// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The board's settings in use, kept in flash as three records (docs/design/settings-store.md, core/
// setrecords.h, net/net_settings.h): whose board it is, how it is set up, and the network's rules.
// Each is sealed (core/seal.h) under a key from the board's root secret, the last two from the owner
// secret too, so the flash gives nothing away and nobody can plant a trusted key. An open board
// takes an unsealed system record, as provisioning writes it, and seals it at once.
//
// With nothing saved (a new board, or after `config reset`) there is no network and no trusted key.
// The firmware holds no configuration of its own; a board gets one from `setup` on the console or
// from tools/provision.sh.

#ifndef SOS_SETTINGS_H
#define SOS_SETTINGS_H

#include <stdbool.h>
#include <stddef.h>

#include "core/config.h"
#include "core/setrec.h"
#include "core/setrecords.h"
#include "net/net_settings.h"

// Load the configuration (or seed it on first boot). Call once at startup, before Wi-Fi runs.
void settings_init(void);

// An image on trial (core/updrun.h) leaves the stored configuration as it is. Once it is confirmed:
// what settings_init() would have written.
void settings_after_trial(void);
// settings_init() could read what is stored, or found nothing stored.
bool settings_readable(void);

// A settings record's state (docs/design/settings-store.md §5), as last loaded or saved. id: core/
// setrecords.h. info (may be NULL): its two copies.
setrec_status_t settings_record(unsigned id, setrec_info_t *info);
// The same, read from flash now, changing nothing that is in use.
setrec_status_t settings_record_check(unsigned id, setrec_info_t *info);
// A copy couldn't be written again: saves of this record fail until it can.
bool settings_record_stuck(unsigned id);

// In use, to read; they change only through the calls below. The identity and the network hold keys:
// for the code that uses those, never to be shown.
const sos_config_t *settings(void);
const settings_identity_t *settings_identity(void);
const settings_network_t *settings_network(void);

// Can the settings be saved now? NULL, or why not, ready to print. It changes nothing. Not while
// new firmware is on trial (core/updrun.h), nor while a health check forbids it, nor over what
// newer firmware saved. The shell asks this before a command flagged SHELL_SAVES (shell/shell.h).
const char *settings_may_save(void);

// Changes the configuration it is given: NULL, or why not, having then changed nothing in it.
// It has no other effect: what it did may be thrown away.
typedef const char *(*settings_change_fn)(sos_config_t *cfg, void *arg);

// The one way to change a setting: settings_may_save(), then fn on a copy, then the bounds, then
// flash, and only then the change is in use. NULL, or why nothing has changed, neither in flash nor
// in use. The reason is ready to print, and good until the next call. Returns once flash is
// written: a caller may restart the board right after. A change that changes nothing isn't written,
// if both copies in flash are good.
// A board without an owner secret gets one first (setrecords.h): at the first save of a new board and
// after `config reset`.
const char *settings_change(settings_change_fn fn, void *arg);

// One field, by its name in sos_config_t: settings_set(rtc_offset, (int8_t)steps). An array is given
// whole, as a buffer of its size.
#define settings_set(field, value) \
    settings_set_bytes(offsetof(sos_config_t, field), \
                       &(__typeof__(((sos_config_t *)0)->field)){value}, \
                       sizeof(((sos_config_t *)0)->field))
#define settings_set_array(field, from) \
    settings_set_bytes(offsetof(sos_config_t, field), (from), \
                       sizeof(((sos_config_t *)0)->field) + \
                       0 * sizeof(char[sizeof(from) == sizeof(((sos_config_t *)0)->field) ? 1 : -1]))
const char *settings_set_bytes(size_t offset, const void *from, size_t len);
// Write the settings as they are, for a test of the flash (`psram test`).
const char *settings_save_again(void);

// The same for what the board made itself, and for the network's settings, each a record of its own.
// _replace: for `fw reset`, over a damaged record too (fn then gets the defaults).
typedef const char *(*settings_identity_fn)(settings_identity_t *id, void *arg);
typedef const char *(*settings_network_fn)(settings_network_t *net, void *arg);
const char *settings_identity_change(settings_identity_fn fn, void *arg);
const char *settings_network_change(settings_network_fn fn, void *arg);
const char *settings_network_replace(settings_network_fn fn, void *arg);
const char *settings_network_may_save(void);
// NULL if this record (core/setrecords.h) was read, or was never saved; else why it isn't in use:
// its own reason or the identity's, without which the others don't open.
const char *settings_unread(unsigned id);

// Around `setup`, which may replace damaged settings: settings_may_save(), for that.
const char *settings_setup_begin(void);
void settings_setup_end(void);

// The same for turning something off and for taking a key away: that holds at once, even if it
// can't be saved. NULL: done and saved. Else *held says which: true, it is done but comes back
// with a restart, for the reason returned; false, fn refused, and nothing has changed.
const char *settings_take_away(settings_change_fn fn, void *arg, bool *held);

// --- the console password (shell/login.h asks for it; core/pwverify.h is how it's checked) ---
//
// The identity holds a verifier, never the password. The key it is made with
// (KEYPROV_CONSOLE_PASSWORD) is derived in settings_init() and held in RAM by settings.c.

// Is a console password set?
bool settings_console_has_password(void);
// There may be one: the record that would hold it couldn't be opened now. Nobody gets in as if there
// were none.
bool settings_console_password_unknown(void);
// Which password is set: another number for each one set, the same words again too (its salt is new).
// 0: none. For what may last only as long as the password does (sudocheck_stamp()).
uint64_t settings_console_password_id(void);
// Set and save it. NULL, or why not: the one before still counts. Takes a few hundred milliseconds
// (the slow derivation).
const char *settings_console_set_password(const char *password);
// Check a password in slices: begin (false if it can't start), then step until it returns
// something other than 0: 1 = right, -1 = wrong. abort drops a check under way.
bool settings_console_check_begin(const char *password);
int settings_console_check_step(void);
void settings_console_check_abort(void);
bool settings_console_checking(void);    // is one under way?
// The same all at once, a few hundred milliseconds: 1 = right, -1 = wrong, 0 = not now, as another check
// is under way, or it can't be checked.
int settings_console_check_now(const char *password);

// A check with a job of its own (`sudo`, docs/design/sudo.md §6): it neither disturbs the console's
// check nor is disturbed by one. new: NULL if it can't start (no password, no memory). step: 0 = more
// to do, 1 = right, -1 = wrong, by the password in use at that moment. free: wiped, at any time.
typedef struct settings_check settings_check_t;
settings_check_t *settings_check_new(const char *password);
int settings_check_step(settings_check_t *check);
void settings_check_free(settings_check_t *check);

// The owner secret (to encrypt and open SD cards with). There is one only if a saved record holds it:
// one that couldn't be stored is never kept (#372), and one whose provisioned settings aren't sealed
// yet doesn't count. Only to be read if settings_has_owner_secret().
const uint8_t *settings_owner_secret(void);
bool settings_has_owner_secret(void);
// Make sure there is one: NULL, or why none could be made and saved.
const char *settings_make_owner(void);

// Erase the saved configuration: back to the defaults (hostname "sos", user "admin"), with no
// network and no trusted keys. The owner secret goes with it: SD cards this board encrypted can
// then only be read with the key shown when each was formatted.
bool settings_reset(void);

// Has `config reset` run since the board started? The ids (uids and gids) start over after it
// (config_next_uid()), so something that hands out an id must wait for the next restart: an id
// that had an owner may still be on the card's files. Never cleared.
bool settings_was_reset(void);

// After `config reset`, the subsystems that hold something of the old owner's let it go: an
// encrypted card is closed (files/), the SSH server stops and the host key is forgotten (ssh/).
// Each subsystem adds its hook once at boot, so the core names none of them
// (docs/design/build-features.md §4.4); settings_owner_gone() calls them in the order added.
// A hook that found no room would leave an old owner's keys in place after a reset, so a full
// table panics (the fault record says why) instead. Four are used (files/, ssh/, httpd/, net/),
// all added at boot.
#define SETTINGS_OWNER_HOOKS 6
typedef void (*settings_owner_gone_fn)(void);
void settings_on_owner_gone(settings_owner_gone_fn fn);
void settings_owner_gone(void);

// False if flash can't be used (the firmware image overlaps the records).
bool settings_persistent(void);

#endif
