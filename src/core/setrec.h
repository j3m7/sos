// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A settings record in flash: a list of fields, stored as two identical copies of one sector each
// (docs/design/settings-store.md §5). Nothing uses it yet: it will take the place of the
// configuration's slots (config.c), the feature record (featrec.c) and the host key's sectors.
//
// A copy is a header, never encrypted, and the list, sealed (core/sealer.h) with the header as the
// associated data; only provisioning writes an unsealed one. A CRC-32 over both finds damage, the
// seal finds a change. What the fields mean is not known here.
//
//   A save writes one copy, checks it, and only then writes the other. The copy that is bad or
//   older goes first. So a power cut leaves the state before or the new one, and one bad sector
//   loses nothing.
//
//   "Never saved" and "damaged" are told apart: never saved is no whole copy, with copy 1 (the
//   second) erased. For that a first save, and one over two bad copies, writes copy 0 first
//   (setrec_save() has the exception), and setrec_erase() starts with copy 1. It takes two faults
//   to defeat: a sector of copy 1 that erases and takes no write, which every save and boot
//   reports, and then damage in copy 0.
//
// Pure C over a sealer and flash callbacks, host tested. No memory of its own: the caller lends the
// buffers, and wipes what it loaded.

#ifndef SOS_SETREC_H
#define SOS_SETREC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/sealer.h"

#define SETREC_SECTOR       4096u
#define SETREC_HEADER       32u
#define SETREC_MAX          (SETREC_SECTOR - SETREC_HEADER - SEALER_OVERHEAD)   // the longest list
#define SETREC_FORMAT       1u
#define SETREC_WRITER_LEN   10u

// The header is the same in every format to come: magic (u32), format, record id, flags (bit 0:
// sealed), zero, sequence number (u32), length of what follows (u16), time saved (u32), the writing
// firmware's version (zero-padded), CRC-32 of all that and what follows. Little-endian.
//
// Final too: an empty list is sealed as one field with tag 0 and no value; a flag this firmware
// doesn't know, or a byte that isn't zero, is damage, so a use for them needs a new format number;
// and no format's record is longer than a sector, or older firmware would call it damaged.
#define SETREC_OFF_FORMAT   4u
#define SETREC_OFF_ID       5u
#define SETREC_OFF_FLAGS    6u
#define SETREC_OFF_SEQ      8u
#define SETREC_OFF_LEN      12u
#define SETREC_OFF_TIME     14u
#define SETREC_OFF_WRITER   18u
#define SETREC_OFF_CRC      28u
#define SETREC_FLAG_SEALED  0x01u

typedef struct {
    // Contents of copy 0 or 1 (SETREC_SECTOR bytes; erased flash reads as 0xff).
    const uint8_t *(*read)(void *ctx, unsigned copy);
    // Replace a copy with len bytes (NULL and 0: erase it). The result isn't used: it is read back.
    bool (*write)(void *ctx, unsigned copy, const void *data, size_t len);
    // After an open that failed: did it get as far as an answer (false: no key, no memory)?
    bool (*tried)(void *ctx);
    void *ctx;
    const sealer_t *sealer;
    uint8_t id;                 // which record this is: another's copy is damage here
    bool plain;                 // take an unsealed record, as provisioning writes it (open boards)
} setrec_store_t;

typedef enum {
    SETREC_COPY_EMPTY,          // erased: every byte 0xff
    SETREC_COPY_DAMAGED,        // not whole, or another record's
    SETREC_COPY_UNOPENED,       // whole, but it doesn't open: another key's, or changed
    SETREC_COPY_UNTRIED,        // whole, but opening it couldn't be tried now
    SETREC_COPY_NEWER,          // whole, in a format this firmware doesn't know
    SETREC_COPY_PLAIN,          // unsealed, and taken (see `plain`)
    SETREC_COPY_GOOD,
} setrec_copy_t;

typedef enum {
    SETREC_OK,
    SETREC_NEVER,               // nothing was ever saved, or it was erased
    SETREC_DAMAGED,             // something was, and no copy of it can be used
    SETREC_NEWER,               // from newer firmware: nothing may be written over it
    SETREC_UNTRIED,             // it isn't known what is there: try again, write nothing
} setrec_status_t;

typedef struct {
    setrec_status_t status;
    setrec_copy_t copy[2];
    int use;                    // the copy that counts; -1 unless SETREC_OK
    bool unequal;               // SETREC_OK, sealed, and the other copy is bad or older: repair it
    uint32_t seq;               // the highest number seen in a whole copy
} setrec_info_t;

typedef enum {
    SETREC_SAVED,
    SETREC_SAVED_ONE,           // saved, but the other copy couldn't be written: it needs a repair
    SETREC_NOT_SAVED,           // sealing or writing failed: what counted before still does
    SETREC_REFUSED,             // nothing tried: a malformed or too long list, a record from newer
                                // firmware, one that couldn't be tried, or a damaged one without
                                // `replace_damaged`
} setrec_saved_t;

// What is stored. scratch: SETREC_MAX bytes, wiped afterwards. Each whole copy is opened (once, if
// they are the same).
setrec_info_t setrec_inspect(const setrec_store_t *store, uint8_t *scratch);

// The list that counts, into list (SETREC_MAX bytes, zero after the list); *len is its length, 0
// unless SETREC_OK. *info (may be NULL) as setrec_inspect() gives it.
setrec_status_t setrec_load(const setrec_store_t *store, uint8_t *list, size_t *len,
                            setrec_info_t *info);

typedef struct {
    uint32_t time;              // UTC seconds, 0 if not known
    const char *writer;         // the firmware's version
    bool replace_damaged;       // `setup`, `fw reset`: a damaged record may be replaced
} setrec_save_t;

// Save the list, sealed. work: SETREC_SECTOR bytes in RAM, not the list's; it holds nothing secret
// afterwards. SETREC_NOT_SAVED also if an unsealed record can't be written over: it still counts.
setrec_saved_t setrec_save(const setrec_store_t *store, const uint8_t *list, size_t len,
                           const setrec_save_t *how, uint8_t *work);

// The list as an unsealed record, the way provisioning writes one: it goes into copy 0, with copy 1
// erased (tools/host/mkconfig.c). The bytes used in out; 0, and out zeroed, if the list is malformed
// or too long.
size_t setrec_plain(uint8_t id, const uint8_t *list, size_t len, const setrec_save_t *how,
                    uint8_t out[SETREC_SECTOR]);

// The same without a buffer for the list: make() is called with the list that counts now in `list`,
// *len long (0 if there is none), and puts the new one in its place. False: SETREC_REFUSED. It lies
// in `work`, and is sealed where it is.
typedef bool (*setrec_make_fn)(void *arg, uint8_t *list, size_t cap, size_t *len);
setrec_saved_t setrec_save_made(const setrec_store_t *store, setrec_make_fn make, void *arg,
                                const setrec_save_t *how, uint8_t *work);

// Write a bad or older copy again from the one that counts, byte for byte. work: SETREC_SECTOR
// bytes.
// True if both copies are the same now; false if they aren't, or nothing here can be copied (no
// usable record, an unsealed one).
bool setrec_repair(const setrec_store_t *store, uint8_t *work);

// Erase both copies, whatever they hold (`config reset`). False if one couldn't be: what it holds
// may come back.
bool setrec_erase(const setrec_store_t *store);

// --- the list: fields of tag (u16) | length (u16) | value, little-endian ---
//
// Tag 0 is never used. A tag with this bit may be ignored, and kept, by firmware that doesn't know
// it.
#define SETREC_TAG_OPTIONAL 0x8000u

typedef struct {
    uint16_t tag;
    const uint8_t *value;
    size_t len;
} setrec_field_t;

// The field at *pos, and *pos past it; false at the end. The list must be one setrec_load() gave,
// or one setrec_list_ok() accepts.
bool setrec_next(const uint8_t *list, size_t len, size_t *pos, setrec_field_t *field);
bool setrec_list_ok(const uint8_t *list, size_t len);

// Add a field at the end. False, with the list as it was, if there is no room in cap.
bool setrec_add(uint8_t *list, size_t *len, size_t cap, uint16_t tag, const void *value, size_t n);

#endif
