// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// TLS trust anchors from the SD card (issue #2): /var/conf/tls/roots.pem, used only while its
// SHA-256 matches the hash approved on the console (`tls roots approve`, kept in the config).
// Its directory is root's (the file layer's test of owner and mode). If the file is missing,
// changed or unreadable, TLS trusts no server: there are no other roots (#1185).

#ifndef SOS_CERTSTORE_H
#define SOS_CERTSTORE_H

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/sha256.h>

#include "shell/shell.h"
#include "core/cardpaths.h"

#define CERTSTORE_FILE CARD_ROOTS_FILE
#define CERTSTORE_FILE_MAX (64 * 1024)

struct WOLFSSL_CTX;

// Add the approved SD roots to a TLS context. Returns how many were loaded: 0 when none are
// approved (the card isn't touched then) or the file doesn't match its approval. Logs changes
// of state (e.g. the file changed since approval) once, not per connection. `dates_ok`: the
// roots' own dates are ignored (tls_load_root_ex()). *unused: NULL, or when a file is approved and
// none of its roots were loaded, why, in at most CERTSTORE_UNUSED_MAX characters ("no SD card").
// MEMORY_E (negative) if memory ran out while the roots loaded: `ctx` may then hold some of them.
// *undated is set (never cleared) if one was skipped for its own dates.
// Without memory for the file itself, or its hash, none load and *unused says "out of memory".
#define CERTSTORE_UNUSED_MAX 34
int certstore_load(struct WOLFSSL_CTX *ctx, bool dates_ok, const char **unused, bool *undated);

// The SRAM certstore_load() takes at once, in one block, beyond the context: the approved file's
// size (0: none approved, no card, or a file it won't read), or 0 when the PSRAM pool's largest
// free block holds the file and HEAP_BULK_SLACK (heap_bulk_sram(): the buffer is HEAP_BULK).
// For the connection's admission (tls_admit_setup()), before the load. If the pool fills between
// the two, the load takes SRAM for the file only beside the reserve (heap_alloc_in()), else it
// loads none of the file's roots.
size_t certstore_setup_cost(void);

// `tls roots [approve | forget | add ...]`. Approving, forgetting and adding need the console.
void certstore_command(shell_t *sh, char *args);

// For `tls roots add` (certadd.c): the file a new root is added to. CERTSTORE_BASE_OK: the file
// matches its approval and *buf holds it (len bytes; release it, HEAP_CERTS), read now, so what is
// written next is what was checked. CERTSTORE_BASE_NONE: there is no file (nothing approved, or
// the approved file is gone): the new file holds only the new root. CERTSTORE_BASE_REFUSED, with
// *why: a file that isn't approved or has changed since (it must be reviewed with `approve`, or
// removed, first: an unreviewed file is never approved along with a new root), no card, or a
// file that can't be read.
typedef enum {
    CERTSTORE_BASE_NONE,
    CERTSTORE_BASE_OK,
    CERTSTORE_BASE_REFUSED,
} certstore_base_t;
certstore_base_t certstore_add_base(uint8_t **buf, size_t *len, const char **why);

// Pin `hash` as the approved file's and save that, as `approve` does after 'yes'.
// NULL, or why it isn't approved.
const char *certstore_pin(const uint8_t hash[WC_SHA256_DIGEST_SIZE]);

// What `tls roots` shows, as values (for Lua's sos.tls.roots()): this reads and checks the card's file as `tls roots` does.
typedef struct {
    const char *state;          // "approved", "none approved", "missing: not used", ...
    bool used;                  // the file's certificates are trusted
    unsigned count;             // how many it holds (when used)
    const char *why;            // what's wrong with it, when it can't be used (may be NULL)
    bool not_approved;          // no file has been approved (`tls roots approve`)
    bool missing;               // not_approved, and there is no file (or no card) to approve
} certstore_info_t;
void certstore_info(certstore_info_t *info);

#endif
