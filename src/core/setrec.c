// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A settings record as two identical copies in flash (see setrec.h).

#include "core/setrec.h"

#include <string.h>

#include "core/config_priv.h"   // config_crc_update()

#define MAGIC   0x52534f53u     // "SOSR"

_Static_assert(SETREC_OFF_CRC + 4 == SETREC_HEADER &&
               SETREC_OFF_WRITER + SETREC_WRITER_LEN == SETREC_OFF_CRC, "the header's layout");
_Static_assert(SETREC_SECTOR - SETREC_HEADER <= UINT16_MAX, "the length field");

static uint32_t get(const uint8_t *p, unsigned n) {
    uint32_t v = 0;
    for (unsigned i = 0; i < n; i++)
        v |= (uint32_t)p[i] << (8 * i);
    return v;
}

static void put(uint8_t *p, unsigned n, uint32_t v) {
    for (unsigned i = 0; i < n; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static void wipe(void *p, size_t len) {
    volatile uint8_t *v = p;
    while (len--)
        *v++ = 0;
}

static bool erased(const uint8_t *copy) {
    for (size_t i = 0; i < SETREC_SECTOR; i++)
        if (copy[i] != 0xff)
            return false;
    return true;
}

static uint32_t copy_crc(const uint8_t *copy, size_t stored) {
    uint32_t crc = config_crc_update(0, copy, SETREC_OFF_CRC);
    return config_crc_update(crc, copy + SETREC_HEADER, stored);
}

static size_t stored_len(const uint8_t *copy) {
    return get(copy + SETREC_OFF_LEN, 2);
}

// Magic, length and CRC: a whole copy of some record, in some format.
static bool whole(const uint8_t *copy) {
    size_t n = stored_len(copy);
    return get(copy, 4) == MAGIC && n <= SETREC_SECTOR - SETREC_HEADER &&
           copy_crc(copy, n) == get(copy + SETREC_OFF_CRC, 4);
}

// The list in a copy, into list (SETREC_MAX bytes). *len is 0 unless PLAIN or GOOD.
static setrec_copy_t open_copy(const setrec_store_t *store, unsigned i, uint8_t *list,
                               size_t *len) {
    const uint8_t *copy = store->read(store->ctx, i);
    *len = 0;
    if (!whole(copy))
        return erased(copy) ? SETREC_COPY_EMPTY : SETREC_COPY_DAMAGED;
    if (copy[SETREC_OFF_ID] != store->id || copy[SETREC_OFF_FORMAT] == 0)
        return SETREC_COPY_DAMAGED;
    if (copy[SETREC_OFF_FORMAT] > SETREC_FORMAT)
        return SETREC_COPY_NEWER;
    size_t n = stored_len(copy);
    bool sealed = copy[SETREC_OFF_FLAGS] == SETREC_FLAG_SEALED;
    if ((!sealed && copy[SETREC_OFF_FLAGS] != 0) || copy[SETREC_OFF_FLAGS + 1] != 0)
        return SETREC_COPY_DAMAGED;
    if (!sealed) {
        if (!store->plain || n > SETREC_MAX)
            return SETREC_COPY_DAMAGED;
        memcpy(list, copy + SETREC_HEADER, n);
    } else {
        if (n <= SEALER_OVERHEAD || n > SETREC_MAX + SEALER_OVERHEAD)
            return SETREC_COPY_DAMAGED;
        if (!store->sealer->open(store->sealer->ctx, copy, SETREC_OFF_CRC, copy + SETREC_HEADER, n,
                                 list))
            return store->tried(store->ctx) ? SETREC_COPY_UNOPENED : SETREC_COPY_UNTRIED;
        n -= SEALER_OVERHEAD;
        // An empty list is stored as one field with tag 0 and no value, as nothing can't be sealed.
        if (n == 4 && get(list, 4) == 0)
            n = 0;
    }
    if (!setrec_list_ok(list, n)) {
        wipe(list, n);
        return SETREC_COPY_DAMAGED;
    }
    *len = n;
    return sealed ? SETREC_COPY_GOOD : SETREC_COPY_PLAIN;
}

static bool same(const uint8_t *a, const uint8_t *b) {
    return memcmp(a, b, SETREC_HEADER) == 0 &&
           memcmp(a + SETREC_HEADER, b + SETREC_HEADER, stored_len(a)) == 0;
}

static setrec_info_t inspect(const setrec_store_t *store, uint8_t *list, size_t *len) {
    setrec_info_t info = {.use = -1};
    const uint8_t *at[2] = {store->read(store->ctx, 0), store->read(store->ctx, 1)};
    size_t n = 0;
    int held = 0;               // the copy whose list is in `list`
    bool equal = whole(at[0]) && whole(at[1]) && same(at[0], at[1]);
    info.copy[0] = open_copy(store, 0, list, &n);
    if (equal) {
        info.copy[1] = info.copy[0];
    } else {
        info.copy[1] = open_copy(store, 1, list, &n);
        held = 1;
    }
    bool seen = false;
    for (unsigned i = 0; i < 2; i++) {
        uint32_t seq = get(at[i] + SETREC_OFF_SEQ, 4);
        if (info.copy[i] < SETREC_COPY_UNOPENED)
            continue;
        if (!seen || (int32_t)(seq - info.seq) > 0)
            info.seq = seq;
        seen = true;
    }

    // One from newer firmware stands above all: what it says can't be known.
    if (info.copy[0] == SETREC_COPY_NEWER || info.copy[1] == SETREC_COPY_NEWER) {
        info.status = SETREC_NEWER;
    } else if (info.copy[0] == SETREC_COPY_PLAIN || info.copy[1] == SETREC_COPY_PLAIN) {
        info.use = info.copy[0] == SETREC_COPY_PLAIN ? 0 : 1;
    } else if (info.copy[0] == SETREC_COPY_UNTRIED || info.copy[1] == SETREC_COPY_UNTRIED) {
        // Even beside a good one: it may be the newer state.
        info.status = SETREC_UNTRIED;
    } else if (info.copy[0] == SETREC_COPY_GOOD && info.copy[1] == SETREC_COPY_GOOD) {
        info.use = (int32_t)(get(at[1] + SETREC_OFF_SEQ, 4) - get(at[0] + SETREC_OFF_SEQ, 4)) > 0;
        info.unequal = !equal;
    } else if (info.copy[0] == SETREC_COPY_GOOD || info.copy[1] == SETREC_COPY_GOOD) {
        info.use = info.copy[0] == SETREC_COPY_GOOD ? 0 : 1;
        info.unequal = true;
    } else {
        bool never = info.copy[1] == SETREC_COPY_EMPTY && info.copy[0] <= SETREC_COPY_DAMAGED &&
                     !whole(at[0]);
        info.status = never ? SETREC_NEVER : SETREC_DAMAGED;
    }

    if (info.use >= 0 && !equal && info.use != held &&
        open_copy(store, (unsigned)info.use, list, &n) != info.copy[info.use]) {
        info.status = SETREC_UNTRIED;           // it opened a moment ago
        info.use = -1;
        info.unequal = false;
    }
    if (info.use < 0)
        n = 0;
    wipe(list + n, SETREC_MAX - n);         // the other copy's list may have been longer
    *len = n;
    return info;
}

setrec_info_t setrec_inspect(const setrec_store_t *store, uint8_t *scratch) {
    size_t len;
    setrec_info_t info = inspect(store, scratch, &len);
    wipe(scratch, SETREC_MAX);
    return info;
}

setrec_status_t setrec_load(const setrec_store_t *store, uint8_t *list, size_t *len,
                            setrec_info_t *info) {
    setrec_info_t found = inspect(store, list, len);
    if (info)
        *info = found;
    return found.status;
}

// Write a copy and read it back: only what is there counts, not what the write says.
static bool write_copy(const setrec_store_t *store, unsigned i, const uint8_t *data, size_t len) {
    (void)store->write(store->ctx, i, data, len);
    return memcmp(store->read(store->ctx, i), data, len) == 0;
}

// Copy the good one, `from`, over the other.
static bool copy_over(const setrec_store_t *store, unsigned from, uint8_t *work) {
    const uint8_t *good = store->read(store->ctx, from);
    size_t n = SETREC_HEADER + stored_len(good);
    if (n > SETREC_SECTOR)
        return false;
    memcpy(work, good, n);
    return write_copy(store, 1 - from, work, n);
}

// All of the header but the CRC.
static void header(uint8_t *copy, uint8_t id, uint8_t flags, uint32_t seq, size_t stored,
                   const setrec_save_t *how) {
    memset(copy, 0, SETREC_HEADER);
    put(copy, 4, MAGIC);
    copy[SETREC_OFF_FORMAT] = SETREC_FORMAT;
    copy[SETREC_OFF_ID] = id;
    copy[SETREC_OFF_FLAGS] = flags;
    put(copy + SETREC_OFF_SEQ, 4, seq);
    put(copy + SETREC_OFF_LEN, 2, (uint32_t)stored);
    put(copy + SETREC_OFF_TIME, 4, how->time);
    if (how->writer)
        memcpy(copy + SETREC_OFF_WRITER, how->writer, strnlen(how->writer, SETREC_WRITER_LEN));
}

// The list is made, and sealed, where the blob's ciphertext goes (sealer.h).
#define LIST_AT (SETREC_HEADER + SEALER_NONCE_LEN)

setrec_saved_t setrec_save_made(const setrec_store_t *store, setrec_make_fn make, void *arg,
                                const setrec_save_t *how, uint8_t *work) {
    uint8_t *list = work + LIST_AT;
    size_t len;
    setrec_info_t was = inspect(store, list, &len);
    if (was.status == SETREC_NEWER || was.status == SETREC_UNTRIED ||
        (was.status == SETREC_DAMAGED && !how->replace_damaged))
        return SETREC_REFUSED;              // inspect() left nothing in `list`
    if (!make(arg, list, SETREC_MAX, &len) || len > SETREC_MAX || !setrec_list_ok(list, len)) {
        wipe(work, SETREC_SECTOR);
        return SETREC_REFUSED;
    }

    // The copy that doesn't count goes first; copy 0 if none does, or both are the same. But if
    // copy 0 is what makes this "damaged" and not "never saved" (whole, unusable, and copy 1 is
    // erased), it must stay until copy 1 is written.
    unsigned first = was.use == 0 && (was.unequal || was.copy[0] == SETREC_COPY_PLAIN) ? 1 : 0;
    if (was.status == SETREC_DAMAGED && was.copy[1] == SETREC_COPY_EMPTY)
        first = 1;
    bool over_plain = was.use >= 0 && was.copy[was.use] == SETREC_COPY_PLAIN;

    if (len == 0) {
        len = 4;
        memset(list, 0, len);
    }
    size_t stored = len + SEALER_OVERHEAD, total = SETREC_HEADER + stored;
    header(work, store->id, SETREC_FLAG_SEALED, was.seq + 1, stored, how);
    bool sealed = store->sealer->seal(store->sealer->ctx, work, SETREC_OFF_CRC, list, len,
                                      work + SETREC_HEADER);
    wipe(work + total, SETREC_SECTOR - total);      // the list before may have been longer
    if (!sealed) {
        wipe(work, total);
        return SETREC_NOT_SEALED;
    }
    put(work + SETREC_OFF_CRC, 4, copy_crc(work, stored));

    if (!write_copy(store, first, work, total)) {
        // The other still has the state before, if there was one: back to two copies of it. Not
        // if this one was bad already: it was just tried.
        if (was.use >= 0 && !over_plain && !was.unequal)
            copy_over(store, 1 - first, work);
        return SETREC_NOT_SAVED;
    }
    if (!write_copy(store, 1 - first, work, total))
        // An unsealed record that is still whole goes on counting, at the next boot too.
        return over_plain && whole(store->read(store->ctx, 1 - first)) ? SETREC_NOT_SAVED
                                                                       : SETREC_SAVED_ONE;
    return SETREC_SAVED;
}

size_t setrec_plain(uint8_t id, const uint8_t *list, size_t len, const setrec_save_t *how,
                    uint8_t out[SETREC_SECTOR]) {
    memset(out, 0, SETREC_SECTOR);
    if (len > SETREC_MAX || !setrec_list_ok(list, len))
        return 0;
    header(out, id, 0, 1, len, how);
    if (len)
        memcpy(out + SETREC_HEADER, list, len);
    put(out + SETREC_OFF_CRC, 4, copy_crc(out, len));
    return SETREC_HEADER + len;
}

typedef struct { const uint8_t *list; size_t len; } given_t;

static bool as_given(void *arg, uint8_t *list, size_t cap, size_t *len) {
    const given_t *g = arg;
    if (g->len > cap)
        return false;
    if (g->len)
        memcpy(list, g->list, g->len);
    *len = g->len;
    return true;
}

setrec_saved_t setrec_save(const setrec_store_t *store, const uint8_t *list, size_t len,
                           const setrec_save_t *how, uint8_t *work) {
    given_t g = {list, len};
    return setrec_save_made(store, as_given, &g, how, work);
}

bool setrec_repair(const setrec_store_t *store, uint8_t *work) {
    setrec_info_t info = setrec_inspect(store, work);
    if (info.status != SETREC_OK || info.copy[info.use] != SETREC_COPY_GOOD)
        return false;
    return !info.unequal || copy_over(store, (unsigned)info.use, work);
}

// Which of two whole copies counts, for erasing that one last, in inspect()'s order: one from newer
// firmware before all, then an unsealed one, then the higher number. True if it is b.
static bool second_counts(const uint8_t *a, const uint8_t *b) {
    bool newer_a = a[SETREC_OFF_FORMAT] > SETREC_FORMAT;
    bool newer_b = b[SETREC_OFF_FORMAT] > SETREC_FORMAT;
    if (newer_a != newer_b)
        return newer_b;
    bool plain_a = a[SETREC_OFF_FLAGS] == 0, plain_b = b[SETREC_OFF_FLAGS] == 0;
    if (plain_a != plain_b)
        return plain_b;
    return (int32_t)(get(b + SETREC_OFF_SEQ, 4) - get(a + SETREC_OFF_SEQ, 4)) > 0;
}

bool setrec_erase(const setrec_store_t *store) {
    // Copy 1 first (see setrec.h), unless it is the one that counts and copy 0 is whole too: a
    // power cut must not leave only the state that doesn't.
    const uint8_t *a = store->read(store->ctx, 0), *b = store->read(store->ctx, 1);
    unsigned first = 1;
    if (whole(a) && whole(b) && second_counts(a, b))
        first = 0;
    bool ok = true;
    for (unsigned n = 0; n < 2; n++) {
        unsigned i = n ? 1 - first : first;
        if (!erased(store->read(store->ctx, i)))
            (void)store->write(store->ctx, i, NULL, 0);
        ok = erased(store->read(store->ctx, i)) && ok;
    }
    return ok;
}

bool setrec_next(const uint8_t *list, size_t len, size_t *pos, setrec_field_t *field) {
    if (len - *pos < 4)
        return false;
    const uint8_t *p = list + *pos;
    *field = (setrec_field_t){(uint16_t)get(p, 2), p + 4, get(p + 2, 2)};
    *pos += 4 + field->len;
    return true;
}

bool setrec_list_ok(const uint8_t *list, size_t len) {
    size_t pos = 0;
    while (len - pos >= 4) {
        size_t n = get(list + pos + 2, 2);
        if (get(list + pos, 2) == 0 || n > len - pos - 4)
            return false;
        pos += 4 + n;
    }
    return pos == len;
}

bool setrec_add(uint8_t *list, size_t *len, size_t cap, uint16_t tag, const void *value, size_t n) {
    if (tag == 0 || n > UINT16_MAX || cap < *len || cap - *len < 4 || cap - *len - 4 < n)
        return false;
    put(list + *len, 2, tag);
    put(list + *len + 2, 2, (uint32_t)n);
    if (n)
        memcpy(list + *len + 4, value, n);
    *len += 4 + n;
    return true;
}
