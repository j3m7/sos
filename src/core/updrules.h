// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Which images `update install` takes (docs/design/ota.md §7, §8), once updimg.h has found them well
// formed: for this board and carrier, able to confirm themselves, and signed with a key we trust.
// Pure, host tested.

#ifndef SOS_UPDRULES_H
#define SOS_UPDRULES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/bootkey.h"
#include "core/updimg.h"

#define UPDRULES_LEVEL 1u               // the least level an image must have: it confirms itself

// The text after a mark (for "SOS-UPDATE=" and "SOS-VERSION=" only) in a file given in pieces, by the rules of
// slot_find_record(): the first that is not empty, fits, and is ended by a NUL.
typedef struct {
    const char *mark;
    unsigned matched;                   // characters of the mark seen
    unsigned len;                       // of the text so far
    bool reading;                       // after a mark
    bool found;
    char text[64];
} updrules_find_t;
void updrules_find_start(updrules_find_t *f, const char *mark);
void updrules_find(updrules_find_t *f, const uint8_t *buf, size_t len);

typedef enum {
    UPDRULES_KIND_OK,
    UPDRULES_KIND_NONE,                 // no record: from before there were slots
    UPDRULES_KIND_OTHER,                // for another board or carrier
    UPDRULES_KIND_LEVEL,                // it can't confirm itself: it would always go back
} updrules_kind_t;
// Records without their mark: "<board>/<carrier>/<level>".
updrules_kind_t updrules_kind(const char *own, const updrules_find_t *theirs);

typedef enum {
    UPDRULES_KEY_OK,
    UPDRULES_KEY_NONE,                  // allowed, but nothing vouches for the image: neither it nor
                                        // the running one is signed
    UPDRULES_KEY_UNSIGNED,              // not signed, and it must be
    UPDRULES_KEY_OTHER,                 // signed with a key that isn't accepted
    UPDRULES_KEY_UNKNOWN,               // what is accepted can't be told
} updrules_key_t;
// `running`, `own`: what bootkey_image_pubkey() said of the running image. `otp`: the boot keys, or
// NULL if they can't be read; `hash`: SHA-256 of img->pubkey. Both only matter with secure boot on.
updrules_key_t updrules_key(const updimg_t *img, bool secure_boot, const bootkey_otp_t *otp,
                            const uint8_t hash[BOOTKEY_HASH_LEN], bootkey_image_t running,
                            const uint8_t *own);

// Why an image is refused, for people. Not for the answers that take it.
const char *updrules_kind_text(updrules_kind_t kind);
const char *updrules_key_text(updrules_key_t key);

#endif
