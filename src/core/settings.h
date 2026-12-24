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

#include "core/config.h"

// Load the configuration (or seed it on first boot). Call once at startup, before Wi-Fi runs.
void settings_init(void);

// An image on trial (core/updrun.h) leaves the stored configuration as it is. Once it is confirmed:
// what settings_init() would have written.
void settings_after_trial(void);
// settings_init() could read what is stored, or found nothing stored.
bool settings_readable(void);

// The live configuration. Edit it, then settings_save().
sos_config_t *settings(void);

// Write the live configuration to flash. False on failure (the previous version stays). If the
// configuration has no owner secret yet, one is made for the save (see config.h): at the first
// save of a new board, when a plain record is sealed, and after `config reset`. It is kept only
// if the save goes through; a refused save leaves the configuration without one (#372).
bool settings_save(void);

// When the last settings_save() failed because a health check refused it (making the owner
// secret, or sealing: core/health.h), that check's name; else NULL. Every caller that tells a
// person about a failed save says `the configuration wasn't saved: health check <name> failed`
// then (SETTINGS_REFUSED_FMT), so a refused change is never dropped silently.
const char *settings_save_refused(void);
#define SETTINGS_REFUSED_FMT "the configuration wasn't saved: health check %s failed " \
    "('health' says why; 'health run' (root) checks again)\n"

// --- the console password (shell/login.h asks for it; core/pwverify.h is how it's checked) ---
//
// The configuration holds a verifier, never the password. The key the verifier is made with
// (KEYPROV_CONSOLE_PASSWORD) is derived in settings_init() and held in RAM by settings.c while
// the board runs, like the configuration's seal key.

// Is a console password set?
bool settings_console_has_password(void);
// Set it in the live configuration (the caller saves). NULL, or why not. Takes a few hundred
// milliseconds (the slow derivation).
const char *settings_console_set_password(const char *password);
// Check a password in slices: begin (false if it can't start), then step until it returns
// something other than 0: 1 = right, -1 = wrong. abort drops a check under way.
bool settings_console_check_begin(const char *password);
int settings_console_check_step(void);
void settings_console_check_abort(void);

// Does the configuration have an owner secret (to encrypt and open SD cards with)? True only for
// one a saved record holds: settings_save() never keeps one it couldn't store (#372).
bool settings_has_owner_secret(void);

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
