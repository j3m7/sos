// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "core/parts.h"

#include <string.h>

static part_t parts[PARTS_MAX];
static uint32_t last_serial;

static bool of_length(const part_t *p, uint64_t file_len) {
    return p->mem && !p->retired && p->file_len == file_len;
}

parts_next_t parts_next(part_ref_t *r, uint64_t file_len) {
    if (r->own)
        return PARTS_LOAD;
    const part_t *found = NULL;
    for (const part_t *p = parts; p < parts + PARTS_MAX; p++) {
        if (!of_length(p, file_len))
            continue;
        if (r->waits && p->serial == r->waits) {
            found = p;
            break;
        }
        // If the one it waited for is gone, another that is ready will do. It doesn't wait a second time.
        if (p->ready || (!found && !r->waits))
            found = p;
    }
    if (!found)
        return PARTS_LOAD;
    r->waits = found->serial;
    return found->ready ? PARTS_COMPARE : PARTS_WAIT;
}

void parts_alone(part_ref_t *r) {
    r->own = true;
}

// `compared`: the serial of one that will do though it is retired; 0: none.
static part_t *same(uint64_t file_len, uint32_t code, const uint8_t hash[PARTS_HASH], uint32_t compared) {
    for (part_t *p = parts; p < parts + PARTS_MAX; p++)
        if ((of_length(p, file_len) || (p->mem && p->serial == compared && p->file_len == file_len)) && p->ready && p->code == code &&
            !memcmp(p->hash, hash, PARTS_HASH))
            return p;
    return NULL;
}

// The next of p's references. A list can't be longer than there are records, so one that goes in a circle ends here too:
// PARTS_USERS has to be as large (parts.h).
static part_ref_t **next_of(const part_t *p, part_ref_t **at, unsigned *n) {
    if ((*at)->part != p || ++*n > PARTS_USERS)
        parts_broken();
    return &(*at)->next;
}

static void link_to(part_ref_t *r, part_t *p, uint32_t id) {
    *r = (part_ref_t){ .part = p, .next = p->users, .id = id };
    p->users = r;
}

bool parts_join(part_ref_t *r, uint32_t id, uint64_t file_len, uint32_t code, const uint8_t hash[PARTS_HASH]) {
    part_t *p = r->part ? NULL : same(file_len, code, hash, r->waits);
    if (p)
        link_to(r, p, id);
    else
        r->own = true;
    return p != NULL;
}

bool parts_join_file(part_ref_t *r, uint32_t id, part_t *p) {
    if (r->part || !p->mem || !p->ready || p->retired)
        return false;
    link_to(r, p, id);
    return true;
}

bool parts_new(part_ref_t *r, uint32_t id, uint64_t file_len, void *mem, uint32_t bytes, uint32_t at, uint32_t code, const part_file_t *file) {
    if (r->part || !mem || !file || !file->path)
        return false;
    for (part_t *p = parts; p < parts + PARTS_MAX; p++) {
        if (p->mem)
            continue;
        if (!++last_serial)             // 0 is "waits for none"
            last_serial = 1;
        *p = (part_t){ .mem = mem, .bytes = bytes, .at = at, .code = code, .file_len = file_len, .file = file, .serial = last_serial };
        link_to(r, p, id);
        return true;
    }
    return false;
}

void *parts_loaded(part_ref_t *r, const uint8_t hash[PARTS_HASH]) {
    part_t *p = r->part;
    if (!p || p->ready)
        return NULL;
    part_t *there = same(p->file_len, p->code, hash, 0);     // not itself: that isn't ready
    if (there) {
        uint32_t id = r->id;
        void *mem = parts_drop(r);
        link_to(r, there, id);
        return mem;
    }
    memcpy(p->hash, hash, PARTS_HASH);
    p->ready = true;
    return NULL;
}

void *parts_move(part_ref_t *r, void *mem, uint32_t bytes, uint32_t at, const part_file_t *file) {
    part_t *p = r->part;
    if (!p || p->ready || !mem || !file || !file->path)
        return NULL;
    void *had = p->mem;
    p->mem = mem;
    p->bytes = bytes;
    p->at = at;
    p->file = file;
    return had;
}

void parts_retire(part_t *p) {
    p->retired = p->ready;
}

void *parts_drop(part_ref_t *r) {
    part_t *p = r->part;
    void *mem = NULL;
    if (p) {
        part_ref_t **at = &p->users;
        unsigned n = 0;
        while (*at && *at != r)
            at = next_of(p, at, &n);
        if (!*at)
            parts_broken();
        *at = r->next;
        if (!p->users) {
            mem = p->mem;
            *p = (part_t){ 0 };
        }
    }
    *r = (part_ref_t){ 0 };
    return mem;
}

const part_ref_t *parts_user(const part_t *p, const part_ref_t *r) {
    r = r ? r->next : p->users;
    if (r && r->part != p)
        parts_broken();
    return r;
}

part_t *parts_at(unsigned i) {
    for (part_t *p = parts; p < parts + PARTS_MAX; p++)
        if (p->mem && !i--)
            return p;
    return NULL;
}

unsigned parts_users(const part_t *p) {
    unsigned n = 0;
    part_ref_t *r = p->users;
    while (r)
        r = *next_of(p, &r, &n);
    return n;
}
