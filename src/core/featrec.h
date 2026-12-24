// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The feature record: settings of single features (WireGuard first), in two flash slots of their
// own, because the configuration's record is full (docs/design/wireguard.md §5.5). Always sealed.
//
// The contents are a list of fields, each tag (u16) | length (u16) | value, little-endian, as in
// the configuration's (docs/design/config-format.md §4.1). The code here doesn't know what the tags
// mean: a feature reads the list, changes its own fields and saves it, and fields this firmware
// has never heard of, or has no code for, stay in it.
//
// A save goes to the slot not in use, so a power cut leaves the old record or the new one.
//
// Pure C over a sealer and two flash callbacks, host tested. No memory of its own: the caller
// lends the buffers, and wipes what it loaded.

#ifndef SOS_FEATREC_H
#define SOS_FEATREC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/sealer.h"

#define FEATREC_SLOT    4096u                       // a flash sector
#define FEATREC_HEADER  20u
#define FEATREC_MAX     (FEATREC_SLOT - FEATREC_HEADER - SEALER_OVERHEAD)   // the longest list
#define FEATREC_FIELD   4u                          // a field's tag and length
// The buffer featrec_save() needs for a list of len bytes.
#define FEATREC_WORK(len) (FEATREC_HEADER + ((len) ? (len) : FEATREC_FIELD) + SEALER_OVERHEAD)

// Every feature's tags. They are the format: never reuse or renumber one, and never give one
// another meaning or length (older firmware would drop the field at its next save): add a tag.
enum {
    FEATREC_NOTHING = 0,                    // no value: what a list without a field is saved as
    FEATREC_WG_PRIVATE = 1,                 // WireGuard (net/wg_conf.c)
    FEATREC_WG_PEER = 2,
    FEATREC_WG_PSK = 3,
    FEATREC_WG_HOST = 4,
    FEATREC_WG_PORT = 5,
    FEATREC_WG_ADDRESS = 6,                 // 4 bytes
    FEATREC_WG_PREFIX = 7,
    FEATREC_WG_KEEPALIVE = 8,
    FEATREC_WG_FLAGS = 9,                   // bit 0: on; the others are kept as they are
    FEATREC_HTTPD_ON = 10,                  // the web server at boot (httpd/httpd.c): 1 byte, 1
    FEATREC_CONSOLE_UART = 11,              // the console on the UART too (shell/console_cmd.c): 1 byte, 1
    // The next free one: 12.
};

typedef struct {
    // Contents of slot 0 or 1 (FEATREC_SLOT bytes; erased flash reads as 0xff).
    const uint8_t *(*read)(void *ctx, unsigned slot);
    // Replace a slot with len bytes (NULL and 0: erase it). True on success.
    bool (*write)(void *ctx, unsigned slot, const void *data, size_t len);
    void *ctx;
    const sealer_t *sealer;
} featrec_store_t;

typedef enum {
    FEATREC_OK,
    FEATREC_NONE,           // nothing saved
    FEATREC_UNOPENED,       // a whole record that doesn't open: another owner's, or changed; or
                            // the sealer couldn't try (core/featstore.c tells them apart)
    FEATREC_NEWER,          // written in a format this firmware doesn't know
    FEATREC_TOO_LONG,       // longer than the buffer
} featrec_status_t;

// The list as saved last, into list (cap bytes); *len its length, 0 unless FEATREC_OK (and then
// too, if it was saved without a field).
featrec_status_t featrec_load(const featrec_store_t *store, uint8_t *list, size_t cap,
                              size_t *len);

// Save the list, which may be empty. work: FEATREC_WORK(len) bytes at least, in RAM; holds
// nothing secret afterwards. False, with the last record still in place, if the list is malformed
// or too long, a newer format is stored, or sealing or writing fails.
bool featrec_save(const featrec_store_t *store, const uint8_t *list, size_t len, uint8_t *work,
                  size_t work_len);

// Erase both slots (`config reset`). False if one couldn't be.
bool featrec_erase(const featrec_store_t *store);

// The value of a tag, and its length in *n; NULL if it isn't there.
const uint8_t *featrec_get(const uint8_t *list, size_t len, uint16_t tag, size_t *n);

// Give a tag this value in place of any it had (n 0: take it out). False, with the list as it
// was, if there's no room in cap or the list is malformed. value may not point into the list.
bool featrec_put(uint8_t *list, size_t *len, size_t cap, uint16_t tag, const void *value,
                 size_t n);

#endif
