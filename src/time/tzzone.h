// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The time zone shown on screen (#240): `timectl zone` and its subcommands, and the `local:` line
// of `timectl`. The board keeps UTC everywhere (the RTC, file times, logs); the zone only changes
// what is shown (time/tzshow.h). Its name and POSIX rule are saved in the configuration
// (tz_name, tz_rule), taken from the bundle on the card, /tz/zones.bundle (time/tzbundle.h),
// so a board shows local time with the card out too.
//
//   timectl zone                 the zone, its rule, and whether the card's bundle has another
//   timectl zone <name>          look the name up on the card and save it (console only)
//   timectl zone utc             clear it (console only)
//   timectl zone list [<prefix>] the card's zones (a job)
//   timectl zone install         download tz/zones.bundle.gz at the firmware's own commit (a
//                                job), check its SHA-256 and inflate it onto the card;
//                                tools/tz-install.sh copies the plain bundle over SFTP instead

#ifndef SOS_TZZONE_H
#define SOS_TZZONE_H

#include <stdint.h>
#include "core/cardpaths.h"

#include "shell/shell.h"

#define TZZONE_DIR    CARD_TZ_DIR
#define TZZONE_BUNDLE TZZONE_DIR "/zones.bundle"

// "local:  2026-11-27 14:03:05 CET (UTC+01:00, Europe/Madrid)" for t (UTC seconds), when a
// zone is set; nothing when none is.
void tzzone_print_local(shell_t *sh, int64_t t);

// Tab after `timectl zone`: list and install; on the console, utc and the names of the zones in the
// card's bundle (read whole each time, about 100 ms; nothing if no card is mounted, since Tab
// doesn't mount one).
void tzzone_tab(shell_t *sh, shell_value_fn fn, void *arg);

// `timectl zone ...`: args is what follows "zone" (may start with spaces, may be empty).
void tzzone_command(shell_t *sh, const char *args);

// The SHA-256 (32 bytes) a download must have: tz/zones.bundle.gz at the firmware's own commit,
// embedded at build time (cmake/bundle_hashes.cmake, #994). Weak, so a host test can serve
// bundles of its own.
const uint8_t *tzzone_bundle_sha256(void);

#endif
