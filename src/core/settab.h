// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The settings, as tables: one row for each field of a record says where it is in memory, how it is
// stored, its bounds, and whether it is secret. Loading, saving, checking and the longest form all
// follow from the rows (docs/design/settings-store.md §6). The tables: core/setrecords.c (identity,
// system) and net/net_settings.c (network). Not used by the firmware yet.
//
// A record in memory is a struct whose zero state is the defaults. A field at its default isn't
// stored, so a default is always 0, empty or off; a setting whose usual value is another one
// keeps 0 for "not set".
//
// The rules of the format, for every table:
//   - A tag is never used again for something else, and never changes its type or length. A field
//     no longer used stays in the table as SETTAB_RETIRED: it is read past and not written.
//   - Bounds only ever get wider, and are the same in every build: the check functions of the rows
//     and of together() too. A record that was good must never become "newer" by an update. What
//     depends on the board or on other settings is checked where the value is used.
//   - A field older firmware may ignore has SETREC_TAG_OPTIONAL in its tag. Anything else it
//     doesn't know makes the whole record "newer" there.
//
// Pure C, host tested and fuzzed (tests/test_settab.c, tests/fuzz/fuzz_settab.c).

#ifndef SOS_SETTAB_H
#define SOS_SETTAB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/setrec.h"

typedef enum {
    SETTAB_OK,
    SETTAB_NEWER,               // something this firmware can't take exactly: an unknown field, a
                                // longer list or text, a value out of bounds
    SETTAB_DAMAGED,             // nothing any firmware writes: malformed, a field twice
} settab_result_t;

enum {
    SETTAB_TEXT = 1,            // a char array: 1 to size - 1 bytes, no NUL
    SETTAB_U8, SETTAB_U16, SETTAB_U32, SETTAB_I8, SETTAB_I16,
    SETTAB_BYTES,               // exactly size bytes; all 0: not set
    SETTAB_ARRAY,               // 1 to max elements of size bytes in one field, a uint8_t count at
                                // `count_at`
    SETTAB_LIST,                // one field for each entry, up to max, in order: get() and put()
    SETTAB_RETIRED,
};

enum {
    SETTAB_SECRET = 1,          // never in an unsealed record
    SETTAB_UNSEALED = 2,        // only in an unsealed one: what provisioning hands over
    SETTAB_UNSET = 4,           // 0 is allowed beside min..max: not set
    SETTAB_KEY = 8,             // BYTES, ARRAY and LIST say which: it holds a key or a password,
    SETTAB_NO_KEY = 16,         // or it doesn't
};

#define SETTAB_ENTRY_MAX 216u   // the longest list entry of any table

typedef struct {
    uint16_t tag;
    uint8_t kind, flags;
    uint16_t offset, size;      // of the field in the struct (ARRAY: of one element)
    int32_t min, max;           // of a number; ARRAY and LIST: max is the most entries
    uint16_t count_at;          // ARRAY
    uint16_t longest;           // LIST: an entry's most bytes
    // TEXT, not called for an empty one: NULL, or what is wrong with it.
    const char *(*text)(const char *s);
    // BYTES and ARRAY: is this a value? Not called for one that isn't set.
    settab_result_t (*bytes)(const uint8_t *v, size_t len);
    // LIST: take entry n (0: the first) into the record; write entry n, and return its length, 0 if
    // there is none.
    settab_result_t (*get)(void *rec, unsigned n, const uint8_t *v, size_t len);
    size_t (*put)(const void *rec, unsigned n, uint8_t v[SETTAB_ENTRY_MAX]);
} settab_field_t;

typedef struct {
    uint8_t id;                 // setrec's
    const char *name;
    const settab_field_t *fields;
    size_t count, size;         // rows; sizeof the struct
    // Do the fields fit together? Called with every field within its own bounds.
    settab_result_t (*together)(const void *rec);
    bool unsealed;              // may it be unsealed? Only the one that provisioning writes
} settab_t;

// The list of a record into its struct, all of it. Not SETTAB_OK: *rec is zeroed, and *tag (may be
// NULL) says which field, 0 if it is about several. Nothing is left out or put right silently. With
// something newer in it, how the other fields fit together isn't judged.
settab_result_t settab_decode(const settab_t *t, const uint8_t *list, size_t len, bool sealed,
                              void *rec, uint16_t *tag);

// Are all values within their bounds, as a save needs? SETTAB_OK, or as settab_decode().
settab_result_t settab_check(const settab_t *t, const void *rec, uint16_t *tag);

// The struct as a list. False if it doesn't fit in cap: *len is then 0, and list zeroed.
bool settab_encode(const settab_t *t, const void *rec, bool sealed, uint8_t *list, size_t cap,
                   size_t *len);

// The same for a sealed record, in the place of the list stored before (*len long, 0: none): what
// that has that may be ignored and isn't known here is kept, behind the rest.
bool settab_replace(const settab_t *t, const void *rec, uint8_t *list, size_t cap, size_t *len);

// The longest list settab_encode() makes, without what it kept.
size_t settab_longest(const settab_t *t, bool sealed);

// What every table must leave free, for fields newer firmware adds and this one keeps.
#define SETTAB_ROOM 512u

#endif
