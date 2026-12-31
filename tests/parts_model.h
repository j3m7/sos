// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Programs that share parts (src/core/parts.c), as the loader starts and ends them, with what must hold after each step.
// For test_parts.c, which tries every order, and tests/fuzz/fuzz_parts.c, which tries long ones. The memory here
// remembers what was loaded into it and whether it was freed.

#ifndef SOS_PARTS_MODEL_H
#define SOS_PARTS_MODEL_H

#include <string.h>

#include "../src/core/parts.c"          // NOLINT(bugprone-suspicious-include): its list is saved and put back by the test

#ifndef MODEL_MUST
#error "what to do when something doesn't hold"
#endif

#define USERS PARTS_MAX
#define FILES 3u                        // contents: 0 and 1 are equally long
#define NOTHING 0xffu

enum { AWAY, ASKS, COMPARES, WILL_LOAD, LOADS, RUNS };

typedef struct {
    uint8_t state, file;                // `file`: what it runs, or the length it has seen
} user_t;

typedef struct {
    part_t parts[PARTS_MAX];
    part_ref_t refs[USERS];
    user_t users[USERS];
    uint8_t in[USERS];                  // each piece of memory: the content being loaded or loaded, or NOTHING: free
    uint32_t serial;
} model_t;

static part_ref_t refs[USERS];
static user_t users[USERS];
static uint8_t in[USERS], pool[USERS][8];
static const part_file_t a_file = { .path = "/var/bin/x" };

static uint64_t length_of(unsigned file) { return file == 2 ? 2000 : 1000; }

static const uint8_t *hash_of(unsigned file) {
    static uint8_t h[FILES][PARTS_HASH];        // they differ in the last byte only
    h[file][PARTS_HASH - 1] = (uint8_t)(file + 1);
    return h[file];
}

static void model_reset(void) {
    memset(parts, 0, sizeof parts);
    memset(refs, 0, sizeof refs);
    memset(users, 0, sizeof users);
    memset(in, NOTHING, sizeof in);
    last_serial = 0;
}

static void model_free(void *mem) {
    if (!mem)
        return;
    unsigned i = (unsigned)((uint8_t (*)[8])mem - pool);
    MODEL_MUST(i < USERS && in[i] != NOTHING);          // else it is freed twice
    in[i] = NOTHING;
}

static void model_holds(void) {
    unsigned linked = 0, used = 0, listed = 0;
    for (part_t *p = parts; p < parts + PARTS_MAX; p++) {
        if (!p->mem) {
            MODEL_MUST(!p->users && !p->ready);
            continue;
        }
        listed++;
        MODEL_MUST(parts_users(p) >= 1 && (p->ready || parts_users(p) == 1));
        MODEL_MUST(in[(uint8_t (*)[8])p->mem - pool] != NOTHING);
        for (part_ref_t *r = p->users; r; r = r->next) {
            linked++;
            MODEL_MUST(linked <= USERS && r->part == p && r->id == (uint32_t)(r - refs) + 100);
        }
        for (part_t *q = parts; q < p; q++)             // the same content is there once
            MODEL_MUST(!q->mem || (q->mem != p->mem && (!q->ready || !p->ready || memcmp(q->hash, p->hash, PARTS_HASH))));
    }
    unsigned shown = 0;
    while (parts_at(shown))
        shown++;
    MODEL_MUST(shown == listed);
    for (unsigned i = 0; i < USERS; i++)
        used += in[i] != NOTHING;
    MODEL_MUST(used == listed);                         // nothing is lost, nothing is there twice
    unsigned having = 0;
    for (unsigned u = 0; u < USERS; u++) {
        const part_t *p = refs[u].part;
        bool has = users[u].state == LOADS || users[u].state == RUNS;
        having += has;
        MODEL_MUST((p != NULL) == has);
        if (users[u].state == RUNS)                     // what matters most: its code is there, and is what it has read
            MODEL_MUST(p->ready && in[(uint8_t (*)[8])p->mem - pool] == users[u].file
                       && !memcmp(p->hash, hash_of(users[u].file), PARTS_HASH));
        if (users[u].state == AWAY)
            MODEL_MUST(!refs[u].waits && !refs[u].own && !refs[u].next);
    }
    MODEL_MUST(having == linked);
}

#define CHOICES 3u

// User u goes one step on, by choice c. False: it has no such choice, and nothing has happened.
static bool model_step(unsigned u, unsigned c) {
    user_t *s = &users[u];
    part_ref_t *r = &refs[u];
    if (s->state != AWAY && c == 0) {                   // killed, or over: at any time
        model_free(parts_drop(r));
        MODEL_MUST(!parts_drop(r));                     // again: nothing
        s->state = AWAY;
        s->file = 0;
        return true;
    }
    switch (s->state) {
    case AWAY:                                          // the file is open, and so long
        if (c == 1)
            return false;
        s->file = c == 0 ? 0 : 2;
        s->state = ASKS;
        return true;
    case ASKS: {
        if (c != 1)
            return false;
        bool waited = r->waits != 0;
        uint32_t for_one = r->waits;
        parts_next_t next = parts_next(r, length_of(s->file));
        if (next == PARTS_WAIT) {
            unsigned loader = 0;                        // one that loads, so it waits for nobody itself
            while (loader < USERS && !(users[loader].state == LOADS && refs[loader].part->serial == r->waits))
                loader++;
            MODEL_MUST(loader < USERS && loader != u);
        }
        MODEL_MUST(!waited || r->waits == for_one);     // for one other start at most
        s->state = next == PARTS_WAIT ? ASKS : next == PARTS_COMPARE ? COMPARES : WILL_LOAD;
        return true;
    }
    case COMPARES: {                                    // it was read: what is in the file now, equally long
        unsigned file = s->file == 2 ? 2 : c - 1;
        if (s->file == 2 && c == 2)
            return false;
        bool there = false;
        for (part_t *p = parts; p < parts + PARTS_MAX; p++)
            there |= p->mem && p->ready && !memcmp(p->hash, hash_of(file), PARTS_HASH);
        MODEL_MUST(!parts_join(&(part_ref_t){ 0 }, 1, length_of(file), 4097, hash_of(file)));  // another size: never
        bool joined = parts_join(r, u + 100, length_of(file), 4096, hash_of(file));
        MODEL_MUST(joined == there);
        s->state = joined ? RUNS : WILL_LOAD;
        s->file = (uint8_t)file;
        if (!joined)
            MODEL_MUST(parts_next(r, length_of(file)) == PARTS_LOAD);
        return true;
    }
    case WILL_LOAD: {
        unsigned file = s->file == 2 ? 2 : c - 1, i = 0;
        if (s->file == 2 && c == 2)
            return false;
        while (in[i] != NOTHING)
            i++;
        in[i] = (uint8_t)file;
        MODEL_MUST(parts_new(r, u + 100, length_of(file), pool[i], 4096, &a_file));     // never full
        MODEL_MUST(!parts_new(r, u + 100, length_of(file), pool[i], 4096, &a_file));    // nor twice
        MODEL_MUST(!parts_join(&(part_ref_t){ 0 }, 1, 555, 4096, hash_of(file)));
        s->file = (uint8_t)file;
        s->state = LOADS;
        return true;
    }
    case LOADS:
        if (c != 1)
            return false;
        model_free(parts_loaded(r, hash_of(s->file)));
        MODEL_MUST(!parts_loaded(r, hash_of(s->file)));
        s->state = RUNS;
        return true;
    default:
        return false;
    }
}

static void model_save(model_t *m) {
    memcpy(m->parts, parts, sizeof parts);
    memcpy(m->refs, refs, sizeof refs);
    memcpy(m->users, users, sizeof users);
    memcpy(m->in, in, sizeof in);
    m->serial = last_serial;
}

static void model_back(const model_t *m) {
    memcpy(parts, m->parts, sizeof parts);
    memcpy(refs, m->refs, sizeof refs);
    memcpy(users, m->users, sizeof users);
    memcpy(in, m->in, sizeof in);
    last_serial = m->serial;
}

#endif
