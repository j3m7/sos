// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "native/codeload.h"

#include <stdio.h>
#include <string.h>

#include "core/core1_mem.h"
#include "core/heap.h"
#include "core/heaptag.h"
#include "core/loopwake.h"
#include "files/filehash.h"
#include "files/rootalone.h"

#define CLEAR_STEP (16 * 1024u)
#define CODE_MAX (16 * 1024 * 1024u)    // more than any PSRAM has; a file can name up to 4 GB
#define PATH_ROOM 256u                  // files_root_alone() takes no longer one

// What a piece of code's memory begins with. No program can read or write it: the code's region starts behind it.
typedef struct {
    part_file_t file;
    char path[];
} label_t;

struct codeload {
    codeload_has_t *has;
    fs_file_t *f;
    uint8_t head[LOAD_HEAD], more[LOAD_MORE];   // the layout was made from these: what is read must have the same
    uint32_t more_at, more_len;
    uint32_t code, align, id;
    enum { LOADS, COMPARES, WAITS } what;
    bool shares;                        // it is root's file alone, so others may have its code
    uint64_t until;                     // WAITS: not longer; 0: it hasn't begun
    uint32_t cleared, at;               // of the code's memory; of the file, read
    filehash_t hash;
    fs_stat_t st;
    char path[];
};

// --- its memory ----------------------------------------------------------------------------------------------------

// The same for every path of a file that may be shared: the memory's size is part of what makes two copies one, and two names of
// different length can have the same content.
static uint32_t label_bytes(const char *path) {
    size_t n = strlen(path) + 1;
    return (uint32_t)((sizeof(label_t) + (n < PATH_ROOM ? PATH_ROOM : n) + CORE1_MEM_ALIGN - 1) & ~(size_t)(CORE1_MEM_ALIGN - 1));
}

// The place in each CORE1_ARENA_WAY bytes, as near to the arenas' as its boundary allows: flash and PSRAM share a cache.
static uint32_t place_in(const codeload_t *c, uint32_t from) {
    uint32_t want = CORE1_ARENA_AT & ~(c->align - 1);
    return from + ((want - from) & (CORE1_ARENA_WAY - 1));
}

static uint32_t memory_bytes(const codeload_t *c) {     // no sum with the code's size can wrap: it is CODE_MAX at most
    return label_bytes(c->path) + CORE1_ARENA_WAY + c->code;
}

static void *memory(const codeload_t *c) {
    return c->has->part.part ? c->has->part.part->mem : c->has->own;
}

static uint32_t code_in(const codeload_t *c, const void *mem) {
    return place_in(c, (uint32_t)(uintptr_t)mem + label_bytes(((const label_t *)mem)->path));
}

uint32_t codeload_at(const codeload_t *c) {
    const void *mem = memory(c);
    return mem ? code_in(c, mem) : place_in(c, CORE1_ARENA_WAY);
}

const char *native_size_said(size_t n, char *to, size_t cap) {
    if (n >= 1024 * 1024)
        snprintf(to, cap, "%u.%u MB", (unsigned)(n >> 20), (unsigned)((n & 0xfffff) * 10 >> 20));
    else
        snprintf(to, cap, "%u KB", (unsigned)(n >> 10));
    return to;
}

static const char *take(codeload_t *c) {
    static char why[128];
    char is[16], wants[16];
    uint32_t n = memory_bytes(c);
    label_t *m = heap_alloc_from(HEAP_NATIVE, HEAP_POOL_PSRAM, n);
    if (!m) {
        snprintf(why, sizeof why, "not enough memory for its code: %s is free in one piece, it needs %s ('ps' shows what runs)",
                 native_size_said(heap_pool_largest_free(HEAP_POOL_PSRAM), is, sizeof is), native_size_said(n, wants, sizeof wants));
        return why;
    }
    strcpy(m->path, c->path);
    m->file = (part_file_t){ .ino = c->st.id.ino, .gen = c->st.id.gen, .size = c->st.size, .mtime = c->st.mtime.sec, .path = m->path };
    c->has->own = m;
    c->has->bytes = n;
    c->cleared = c->at = 0;
    return NULL;
}

void codeload_give(void *of) {
    codeload_has_t *has = of;
    void *mem = parts_drop(&has->part);
    heap_release(HEAP_NATIVE, mem);
    heap_release(HEAP_NATIVE, has->own);
    *has = (codeload_has_t){ 0 };
    loop_due_now();                     // for who waits for it
}

// --- what it does ---------------------------------------------------------------------------------------------------

// Its memory gets into the list, for others to wait for. If there is no place it keeps it for itself.
static void announce(codeload_t *c) {
    codeload_has_t *has = c->has;
    if (!c->shares || !has->own)
        return;
    const label_t *m = has->own;
    if (parts_new(&has->part, c->id, c->st.size, has->own, has->bytes, &m->file)) {
        has->own = NULL;
        has->bytes = 0;
    } else {
        c->shares = false;
    }
}

static void next(codeload_t *c) {
    static const uint8_t what[] = { [PARTS_LOAD] = LOADS, [PARTS_COMPARE] = COMPARES, [PARTS_WAIT] = WAITS };
    c->what = c->shares ? what[parts_next(&c->has->part, c->st.size)] : LOADS;
    c->at = 0;
}

const char *codeload_begin(codeload_t **out, codeload_has_t *has, fs_file_t *f, const char *path, const uint8_t head[LOAD_HEAD],
                           const uint8_t more[LOAD_MORE], uint32_t code, uint32_t align) {
    const char *why;
    *out = NULL;
    if (codeload_has(has))
        return "its record isn't free (a bug)";     // a program whose memory couldn't be given back had it
    codeload_t *c = heap_zalloc(HEAP_NATIVE, sizeof *c + strlen(path) + 1);
    if (!c)
        return "out of memory";
    c->has = has;
    c->f = f;
    c->code = code;
    c->align = align;
    strcpy(c->path, path);
    memcpy(c->head, head, sizeof c->head);
    memcpy(c->more, more, sizeof c->more);
    *has = (codeload_has_t){ 0 };
    c->shares = files_root_alone(f, path, &c->st);
    c->st.size = fs_size(f);
    c->more_at = load_more_at(head, c->st.size, &c->more_len, &why);
    if (code > CODE_MAX) {
        why = "its code is too large";
    } else {
        next(c);
        why = c->what == LOADS ? take(c) : NULL;
    }
    if (why)
        codeload_end(c);
    else
        *out = c;
    return why;
}

void codeload_heads(const codeload_t *c, uint8_t head[LOAD_HEAD], uint8_t more[LOAD_MORE]) {
    memcpy(head, c->head, sizeof c->head);
    memcpy(more, c->more, sizeof c->more);
}

void codeload_go(codeload_t *c, uint32_t id) {
    c->id = id;
    announce(c);
}

void codeload_end(codeload_t *c) {
    if (!c)
        return;
    filehash_drop(&c->hash);
    heap_release(HEAP_NATIVE, c);
}

// Whether the bytes at c->at are those that the layout was made from, as far as they are of those.
static bool same_head(const codeload_t *c, const uint8_t *buf, uint32_t n) {
    const struct { const uint8_t *is; uint32_t at, len; } part[] = { { c->head, 0, LOAD_HEAD }, { c->more, c->more_at, c->more_len } };
    for (unsigned i = 0; i < 2; i++) {
        uint32_t from = part[i].at > c->at ? part[i].at : c->at, end = c->at + n;
        if (end > part[i].at + part[i].len)
            end = part[i].at + part[i].len;
        if (from < end && memcmp(buf + (from - c->at), part[i].is + (from - part[i].at), end - from))
            return false;
    }
    return true;
}

static bool is_code(const load_t *l, const load_piece_t *p) {
    return p->to >= l->mem.code.start && p->to < l->mem.code.end;
}

// Whether some of the file's next `n` bytes go into the arena.
static bool has_data(const codeload_t *c, const load_t *l, uint32_t n) {
    for (const load_piece_t *p = l->piece; p < l->piece + LOAD_PIECES; p++)
        if (p->len && !is_code(l, p) && p->from < c->at + n && p->from + p->len > c->at)
            return true;
    return false;
}

static void put(const codeload_t *c, const load_t *l, const uint8_t *buf, uint32_t n) {
    for (const load_piece_t *p = l->piece; p < l->piece + LOAD_PIECES; p++) {
        uint32_t from = p->from > c->at ? p->from : c->at, end = c->at + n < p->from + p->len ? c->at + n : p->from + p->len;
        bool code = is_code(l, p);
        if (from >= end || (code && c->what != LOADS))
            continue;
        uint32_t to = p->to + (from - p->from) + (code ? codeload_at(c) - l->mem.code.start : 0);
        memcpy((void *)(uintptr_t)to, buf + (from - c->at), end - from);
    }
}

// All of the file has been read. CODELOAD_MORE: it is read once more, for code of its own and the data that belongs to it.
static codeload_step_t ends(codeload_t *c, const char **why) {
    codeload_has_t *has = c->has;
    uint8_t hash[PARTS_HASH];
    if (!c->shares)
        return CODELOAD_DONE;
    if (!filehash_end(&c->hash, hash)) {
        *why = "the hash failed";
        return CODELOAD_FAILED;
    }
    loop_due_now();                     // for who waits for it
    if (c->what == LOADS) {
        heap_release(HEAP_NATIVE, parts_loaded(&has->part, hash));
        return CODELOAD_DONE;
    }
    if (parts_join(&has->part, c->id, c->st.size, memory_bytes(c), hash))
        return CODELOAD_DONE;
    c->what = LOADS;
    *why = take(c);
    if (*why)
        return CODELOAD_FAILED;
    announce(c);
    return CODELOAD_MORE;
}

// Without a hash it can't share: it keeps what it has for itself, or gets it now.
static const char *alone(codeload_t *c) {
    codeload_has_t *has = c->has;
    c->shares = false;
    c->what = LOADS;
    if (!has->part.part) {
        parts_drop(&has->part);         // what it waited for
        return has->own ? NULL : take(c);
    }
    has->bytes = has->part.part->bytes;
    has->own = parts_drop(&has->part);  // it is being loaded: nobody else has it
    return has->own ? NULL : "its code has another user already (a bug)";
}

codeload_step_t codeload_step(codeload_t *c, const load_t *l, uint8_t *buf, uint32_t room, bool cleared, uint64_t now, uint64_t *due,
                              const char **why) {
    *why = NULL;
    *due = UINT64_MAX;
    if (c->what == WAITS) {
        if (!c->until)
            c->until = now + CODELOAD_WAIT_US;
        if (now >= c->until)
            parts_alone(&c->has->part);
        next(c);
        if (c->what == WAITS) {
            *due = c->until;
            return CODELOAD_LATER;
        }
        if (c->what == LOADS) {
            *why = take(c);
            if (*why)
                return CODELOAD_FAILED;
            announce(c);
        }
    }
    if (c->what == LOADS && c->cleared < c->code) {
        uint32_t n = c->code - c->cleared < CLEAR_STEP ? c->code - c->cleared : CLEAR_STEP;
        memset((void *)(uintptr_t)(codeload_at(c) + c->cleared), 0, n);
        c->cleared += n;
        return CODELOAD_MORE;
    }
    uint32_t n = (uint32_t)c->st.size - c->at;
    if (n > room)                       // the file's blocks, whole: fewer card commands
        n = room;
    if (!cleared && (!n || has_data(c, l, n)))
        return CODELOAD_LATER;
    if (!n)
        return ends(c, why);
    if (!c->at && c->shares && !filehash_begin(&c->hash)) {     // not before it reads: the chip has one, for all
        *why = alone(c);
        return *why ? CODELOAD_FAILED : CODELOAD_MORE;
    }
    size_t got = 0;
    if (fs_seek(c->f, c->at) != FS_OK || fs_read(c->f, buf, n, &got) != FS_OK || got != n) {
        *why = "the file can't be read, or was cut short";
        return CODELOAD_FAILED;
    }
    if (!same_head(c, buf, n)) {
        *why = "the file was changed while it was read";
        return CODELOAD_FAILED;
    }
    if (c->shares && !filehash_add(&c->hash, buf, n)) {
        *why = "the hash failed";
        return CODELOAD_FAILED;
    }
    put(c, l, buf, n);
    c->at += n;
    return CODELOAD_MORE;
}
