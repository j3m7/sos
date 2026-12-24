// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The device's live configuration (see config.h), kept in flash just below the key sector (the SSH host
// key), and above the root secret (core/rootflash.h):
//
//   ... firmware ... | password count | root secret | config slot A | config slot B | key sector |
//                                                                                (end of flash)
//
// It's stored sealed: AES-256-GCM under a key derived from the board's root secret
// (core/seal.h, core/keyprov.h), so the flash contents don't give away the Wi-Fi password or let
// someone plant a trusted key. The seal key is held in RAM by settings.c while the board runs.
// A plain record (older firmware, provisioning) is loaded on an open board and sealed at once.
//
// With nothing saved (a new board, or after `config reset`) it is empty: no network, no trusted
// keys. The firmware holds no configuration of its own; a board gets one from `setup` on the
// console or from tools/provision.sh, which writes the saved record over USB.

#ifndef SOS_SETTINGS_H
#define SOS_SETTINGS_H

#include <stdbool.h>
#include <stddef.h>

#include "core/config.h"
#include "core/setrec.h"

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

// The live configuration, to read. It changes only through the calls below.
const sos_config_t *settings(void);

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
// written: a caller may restart the board right after.
// A configuration without an owner secret gets one with the save (config.h): at the first save of
// a new board and after `config reset`.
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

// The same for turning something off and for taking a key away: that holds at once, even if it
// can't be saved. NULL: done and saved. Else *held says which: true, it is done but comes back
// with a restart, for the reason returned; false, fn refused, and nothing has changed.
const char *settings_take_away(settings_change_fn fn, void *arg, bool *held);

// --- the console password (shell/login.h asks for it; core/pwverify.h is how it's checked) ---
//
// The configuration holds a verifier, never the password. The key the verifier is made with
// (KEYPROV_CONSOLE_PASSWORD) is derived in settings_init() and held in RAM by settings.c while
// the board runs, like the configuration's seal key.

// Is a console password set?
bool settings_console_has_password(void);
// Set it in cfg, for a settings_change_fn. NULL, or why not. Takes a few hundred milliseconds
// (the slow derivation).
const char *settings_console_set_password(sos_config_t *cfg, const char *password);
// Check a password in slices: begin (false if it can't start), then step until it returns
// something other than 0: 1 = right, -1 = wrong. abort drops a check under way.
bool settings_console_check_begin(const char *password);
int settings_console_check_step(void);
void settings_console_check_abort(void);

// Does the configuration have an owner secret (to encrypt and open SD cards with)? True only for
// one a saved record holds: one that couldn't be stored is never kept (#372).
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

// False if flash can't be used (the firmware image overlaps the config slots).
bool settings_persistent(void);

// What config slot 0 or 1 holds (config_slot_info(): kind and sequence number, never contents),
// through the store settings.c loads and saves with: a sealed record is opened with the seal key
// already held here for saves, nothing is derived again. For the `config` health check; call
// only when settings_persistent().
void settings_config_slot(unsigned slot, config_slot_info_t *out);

#endif
