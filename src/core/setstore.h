// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A settings record (core/setrec.h) read and written by its table (core/settab.h), with one answer
// for both: a record that is whole but holds what this firmware can't take is newer or damaged like
// one that isn't whole. Pure C.
//
// buf: SETREC_SECTOR bytes in RAM, for all three records the same. It is wiped before each return.
// Nothing here takes memory from the heap.

#ifndef SOS_SETSTORE_H
#define SOS_SETSTORE_H

#include "core/setrec.h"
#include "core/settab.h"

typedef struct {
    const setrec_store_t *store;
    const settab_t *table;
    // As last loaded, saved or erased. SETREC_UNTRIED before the first load: nothing is written.
    setrec_status_t status;
    setrec_info_t info;         // the two copies, as last loaded or saved
    uint16_t tag;               // the field that made it newer or damaged, 0 if none did
    // A copy couldn't be written again. Saves try it first, so they fail and leave the good one
    // alone, until it can be written.
    bool stuck;
} setstore_t;

#define SETSTORE(store, table) \
    {(store), (table), SETREC_UNTRIED, {SETREC_UNTRIED, {0}, -1, 0, 0}, 0, false}

// Read the record into rec, zeroed unless SETREC_OK. *plain (may be NULL): it is unsealed.
setrec_status_t setstore_load(setstore_t *s, void *rec, bool *plain, uint8_t *buf);

// Save rec. Fields newer firmware marked as harmless stay. SETREC_REFUSED also if a value is out of
// its bounds.
setrec_saved_t setstore_save(setstore_t *s, const void *rec, const setrec_save_t *how,
                             uint8_t *buf);

// Write a bad or older copy again from the good one. True if both are the same now, or if there is
// nothing to repair (no usable record, or an unsealed one, which only a save replaces).
bool setstore_repair(setstore_t *s, uint8_t *buf);

// What is in flash now, changing nothing here: setstore_load()'s answer, without the values.
setrec_status_t setstore_check(const setstore_t *s, setrec_info_t *info, uint8_t *buf);

// Erase it, whatever it holds.
bool setstore_erase(setstore_t *s);

// After an erase that failed: is no copy whole any more, so that nothing of it can come back? Then the
// record is what its sectors say now, damaged or never saved, and stays `stuck`.
bool setstore_gone(setstore_t *s, uint8_t *buf);

#endif
