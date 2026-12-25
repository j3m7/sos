// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Build a board's saved configuration on the host (see tools/provision.sh): the same record
// format as the device's (src/core/setrecords.c, setrec.c), made with that code, from a provisioning
// file.

#ifndef SOS_MKCONFIG_H
#define SOS_MKCONFIG_H

#include <stddef.h>
#include <stdint.h>

#include "core/config.h"
#include "core/setrecords.h"

// The file for picotool: the six sectors of the settings records (core/setrecords.h), as UF2 blocks
// of 256 bytes with their addresses, so that one load covers both groups of sectors and leaves what
// is between them alone.
#define MKCONFIG_SECTORS  6u
#define MKCONFIG_UF2_SIZE (MKCONFIG_SECTORS * (SETREC_SECTOR / 256u) * 512u)

#define MKCONFIG_ROOTS_MAX (64 * 1024)      // the largest roots_file: CERTSTORE_FILE_MAX

// Parse a provisioning file (`text`, NUL-terminated; it is modified) into *cfg, starting from
// the defaults. Lines are "name = value"; '#' starts a comment line. Names: wifi_ssid and
// wifi_password (may repeat: up to 5 networks, in the order preferred; each wifi_ssid starts a
// network and the wifi_password after it, if any, is its password), wifi_powersave (on|off), wifi_retries (1 to 32, or default),
// hostname, ssh_user (retired: accepted and ignored), ssh_key (the users, comma-separated, and
// an authorized_keys line: `root,alice ssh-ed25519 AAAA... laptop`; may repeat. A name other
// than root makes that user, in the order the file names them; the same key on two lines is one
// key for both lines' users; a line with no users is refused), nts_server, nts_sync_hours, tz (a zone's IANA name, looked up in the bundle given to
// mkconfig_set_bundle(); "utc" for none), roots_file (a PEM or DER bundle of trusted roots: only its
// SHA-256 goes into the record, as `tls roots approve` saves it; at most once).
// Returns NULL, or a message (in errbuf) naming the line.
const char *mkconfig_parse(char *text, sos_config_t *cfg, char *errbuf, size_t errlen);

// Where `tz` lines look zones up: tz/zones.bundle (NULL: a tz line is an error).
void mkconfig_set_bundle(const char *path);

// The directory a relative `roots_file` is looked up in: the provisioning file's (NULL: the current
// one).
void mkconfig_set_dir(const char *dir);

// cfg as an unsealed system record: copy 0's sector. An open board seals it at its first boot. False
// if it doesn't read back the same.
bool mkconfig_record(const sos_config_t *cfg, uint8_t sector[SETREC_SECTOR]);

// The file: that sector where the system record's copy 0 goes in a flash of flash_size bytes, and
// the five others erased (0xff), so whatever the board had saved is gone, its identity too.
void mkconfig_uf2(const uint8_t sector[SETREC_SECTOR], uint32_t flash_size,
                  uint8_t uf2[MKCONFIG_UF2_SIZE]);

// Writes the file to path, created or replaced with mode 0600 whatever the umask: it holds the
// Wi-Fi and console passwords in the clear. False (errno set) if it can't.
bool mkconfig_write(const char *path, const uint8_t uf2[MKCONFIG_UF2_SIZE]);

#endif
