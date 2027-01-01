// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "native/codecopy.h"

#include <stdio.h>
#include <string.h>

#include "core/codeflash.h"
#include "core/flashop.h"
#include "core/heap.h"
#include "core/heaptag.h"
#include "core/loopwake.h"
#include "core/psheap.h"
#include "core/settings.h"
#include "native/codeload.h"
#include "pico/time.h"

#define FILES 32u                       // whose keys are remembered
#define PATIENCE_MS 10000u              // so long the writer waits for its budget before it gives the memory back
#define LOOK_MS 1000u                   // how often it looks whether the path still has the file
#define NEVER UINT64_MAX

typedef struct {
    uint32_t ino, gen;
    uint32_t used;                      // the higher, the later; 0: a free line
    uint8_t key[CODEAREA_HASH];
} seen_t;

// In PSRAM, from the first launch on.
typedef struct {
    codearea_t area;
    seen_t seen[FILES];
    uint32_t uses;
    codeload_has_t holds;               // the code that is being copied; none: nothing is
    bool look;                          // there may be a part without a copy
    uint64_t begin_ms;                  // not before this: the budget doesn't cover it
    bool said;                          // that something can't be erased
    uint64_t due_ms;                    // codearea_step()'s next
    uint64_t look_ms;                   // is_there()'s
} copies_t;
static copies_t *all;
static codeuse_t *use;                  // in PSRAM too, from the first start on, with the switch off as well
static bool rests;

bool codecopy_off(void) { return settings_unread(SETREC_SYSTEM) || settings()->code_flash_off; }

codearea_t *codecopy_area(void) { return all ? &all->area : NULL; }

void codecopy_forget(void) {
    if (all)
        codeload_give(&all->holds);
    heap_release(HEAP_NATIVE, all);
    heap_release(HEAP_NATIVE, use);
    all = NULL;
    use = NULL;
}

static uint32_t uptime_s(void) { return (uint32_t)(time_us_64() / 1000000); }

bool codecopy_counts(void) {
    if (!use) {
        use = heap_alloc_from(HEAP_NATIVE, HEAP_POOL_PSRAM, sizeof *use);
        if (use)
            memset(use, 0, sizeof *use);
    }
    return use;
}

void codecopy_started(const part_t *p) {
    if (use)
        codeuse_start(use, p->hash, p->file->path, p->code, codecopy_runs(p), uptime_s());
}

void codecopy_ended(const part_t *p) {
    if (use)
        codeuse_end(use, p->hash, uptime_s());
}

const codeuse_t *codecopy_use(void) { return use; }

static bool begin(void) {
    if (all)
        return true;
    all = heap_alloc_from(HEAP_NATIVE, HEAP_POOL_PSRAM, sizeof *all);
    if (!all)
        return false;
    memset(all, 0, sizeof *all);
    codearea_scan(&all->area, &codeflash_chip, time_us_64() / 1000);
    heap_psram_short = codecopy_give_way;
    return true;
}

static seen_t *seen(const fs_stat_t *st) {
    for (seen_t *s = all->seen; s < all->seen + FILES; s++)
        if (s->used && s->ino == st->id.ino && s->gen == st->id.gen)
            return s;
    return NULL;
}

codearea_copy_t *codecopy_take(const fs_stat_t *st, uint32_t code, uint32_t at, const uint8_t *key) {
    if (codecopy_off() || !begin())
        return NULL;
    const seen_t *s = key ? NULL : seen(st);
    codearea_copy_t *c = codearea_find(&all->area, st->size, at, code, s ? s->key : key);
    if (c)
        codearea_use(&all->area, c);
    return c;
}

void codecopy_unuse(codearea_copy_t *c) {
    codearea_unuse(&all->area, c);
    all->due_ms = 0;                    // it may have waited for that to go
}

uint32_t codecopy_at(const codearea_copy_t *c) { return CODEFLASH_WINDOW + codearea_code(c); }

void codecopy_damaged(codearea_copy_t *c) {
    codearea_damaged(&all->area, c);
    all->due_ms = 0;
}

uint32_t codecopy_lost(void) { return codeflash_map(); }

void codecopy_remember(const fs_stat_t *st, const uint8_t key[CODEAREA_HASH]) {
    if (!all)
        return;
    seen_t *s = seen(st);
    if (!s) {                           // the line used longest ago, or a free one
        s = all->seen;
        for (seen_t *o = all->seen; o < all->seen + FILES; o++)
            if (o->used < s->used)
                s = o;
    }
    *s = (seen_t){ .ino = st->id.ino, .gen = st->id.gen, .used = ++all->uses };
    memcpy(s->key, key, sizeof s->key);
}

// --- the writer -----------------------------------------------------------------------------------------------------------

static void from_part(void *of, uint32_t from, uint8_t *to, uint32_t n) {
    memcpy(to, (const uint8_t *)(uintptr_t)(((const part_t *)of)->at + from), n);
}

bool codecopy_runs(const part_t *p) {
    return p->at >= CODEFLASH_WINDOW && p->at - CODEFLASH_WINDOW < CODEAREA_BYTES;
}

// The path has the file yet that the code was read from: else the copy would be for nobody.
static bool is_there(const part_file_t *f) {
    fs_stat_t st;
    return fs_stat(&FS_SYSTEM, f->path, &st) == FS_OK && st.id.ino == f->ino && st.id.gen == f->gen && st.size == f->size &&
           st.mtime.sec == f->mtime;
}

// Begins with a part that has no copy, if there is one. The rest waits until that is done.
static void begin_one(uint64_t now) {
    part_t *p;
    uint64_t wait = NEVER;
    all->look = false;
    for (unsigned i = 0; (p = parts_at(i)); i++) {
        if (!p->ready || p->retired || p->file->stays_out || codecopy_runs(p))
            continue;
        const char *name = strrchr(p->file->path, '/');
        codearea_new_t w = { .file_len = p->file_len, .at = p->at % CODEAREA_UNIT, .code = p->code,
                             .name = name ? name + 1 : p->file->path, .source = from_part, .ctx = p };
        memcpy(w.hash, p->hash, sizeof w.hash);
        if (codearea_find(&all->area, w.file_len, w.at, w.code, w.hash) || !is_there(p->file))
            continue;
        uint64_t ms = codearea_wait(&all->area, now, &w);
        if (ms) {                       // it isn't held for that: if its programs end before, the next start begins anew
            wait = ms < wait ? ms : wait;
            continue;
        }
        if (!codearea_write(&all->area, &w))
            continue;
        if (parts_join_file(&all->holds.part, 0, p)) {
            all->due_ms = 0;
            return;
        }
        codearea_give_up(&all->area);
    }
    if (wait != NEVER) {
        all->look = true;
        all->begin_ms = now + wait;
    }
}

// It is written, or the area has given up.
static void end_one(void) {
    part_t *p = all->holds.part.part;
    if (codearea_find(&all->area, p->file_len, p->at % CODEAREA_UNIT, p->code, p->hash)) {
        parts_retire(p);
        all->look = true;               // for the next one
        all->begin_ms = 0;
    }
    codeload_give(&all->holds);
}

// What is there of it counts as free. The next start that loads something begins anew.
static void give_up(void) {
    codearea_give_up(&all->area);
    codeload_give(&all->holds);
}

bool codecopy_give_way(size_t n) {
    const part_t *p = all ? all->holds.part.part : NULL;
    if (!p || parts_users(p) > 1 || !psheap_fits_with(p->mem, n))
        return false;
    give_up();
    return true;
}

// Code that runs from a copy that is to go, or from any with the switch off: no other start gets it.
static void retire_leaving(void) {
    const bool off = codecopy_off();
    const codearea_copy_t *c;
    part_t *p;
    for (unsigned i = 0; (p = parts_at(i)); i++) {
        if (!codecopy_runs(p))
            continue;
        for (unsigned k = 0; (c = codearea_list(&all->area, k)); k++)
            if (codecopy_at(c) == p->at && (off || c->state == CODEAREA_LEAVING))
                parts_retire(p);
    }
}

void codecopy_made(void) {
    if (!all)
        return;
    all->look = true;
    all->begin_ms = 0;
    retire_leaving();                   // one that was being compared when root emptied the area, or turned the switch off
}

void codecopy_switched(void) {
    const bool off = codecopy_off();
    if (off ? !all : !begin())
        return;
    if (off) {
        give_up();
        retire_leaving();
    }
    all->look = true;                   // on again: what was started meanwhile
    all->begin_ms = 0;
    loop_due_now();
}

codearea_t *codecopy_look(void) { return begin() ? &all->area : NULL; }

const char *codecopy_empty(void) {
    if (rests || flashop_holding())
        return "not while new firmware is installed or on trial";
    if (!begin())
        return "out of memory";
    give_up();
    codearea_empty(&all->area);
    retire_leaving();
    all->due_ms = 0;
    loop_due_now();
    return NULL;
}

void codecopy_rest(bool rest) {
    rests = rest;
    if (!rest)
        loop_due_now();                 // what was started meanwhile
}

void codecopy_poll(void) {
    if (!all)
        return;
    const bool rest = rests || flashop_holding();
    codearea_rest(&all->area, rest);
    if (rest) {
        if (all->holds.part.part)
            give_up();
        all->due_ms = 0;                // what is to be erased may have become so meanwhile
        return;
    }
    const uint64_t now = time_us_64() / 1000;
    const bool off = codecopy_off();    // what root wants gone goes all the same
    if (off && all->holds.part.part)
        give_up();
    if (!off && all->look && now >= all->begin_ms && !all->holds.part.part && !codearea_emptying(&all->area))
        begin_one(now);
    if (all->holds.part.part && now >= all->look_ms) {
        all->look_ms = now + LOOK_MS;
        if (!is_there(all->holds.part.part->file))
            give_up();                  // replaced, or the card is gone: nobody would start from this copy
    }
    if (now >= all->due_ms) {
        uint8_t *buf = heap_alloc_reserved(HEAP_NATIVE, CODEAREA_SECTOR);      // SRAM: flash can't be read while it is written
        uint64_t due = now + CODEAREA_PACE_MS;
        if (buf && !codearea_step(&all->area, now, buf, &due))
            due = NEVER;
        heap_release(HEAP_NATIVE, buf);
        all->due_ms = due;
        if (all->holds.part.part && !codearea_writing(&all->area))
            end_one();
        else if (all->holds.part.part && due != NEVER && due > now + PATIENCE_MS)
            give_up();
    }
    const bool left = codearea_left(&all->area) && !codearea_emptying(&all->area);
    if (left && !all->said)             // also of a copy that went long after root asked for it
        printf("flash: a part of a program's copy can't be erased, and may still be readable\n");
    all->said = left;
    if (!off && all->look && !all->holds.part.part)
        loop_due(all->begin_ms * 1000);
    if (all->due_ms != NEVER)
        loop_due(all->due_ms * 1000);
}
