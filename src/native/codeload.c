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
#include "native/codecopy.h"

#define CLEAR_STEP (16 * 1024u)
#define CODE_MAX (16 * 1024 * 1024u)    // with a library's data: more than any PSRAM has; a file can name up to 4 GB
#define PATH_ROOM 256u                  // files_root_alone() takes no longer one

// A library's file, open as long as its code is in memory. It gives way to everybody who changes the file, and says so then: as
// long as it doesn't, the file has the bytes that were read.
typedef struct {
    fs_file_t file;                     // the file layer knows it by its address
} kept_t;

// What a piece of code's memory begins with. No program can read or write it: the code's region starts behind it. Behind the code,
// out of that region too, a library has its data as the file has it, for starts that don't read the file.
// If the code is a copy in flash, this memory has no code: the data is right behind the label.
typedef struct {
    part_file_t file;
    kept_t *kept;                       // a library's; NULL: none, and each start reads the file
    codearea_copy_t *copy;              // in flash, in use as long as this memory is there; NULL: the code is in here
    uint8_t *data;                      // a library's
    char path[];
} label_t;

struct codeload {
    codeload_has_t *has;
    fs_file_t *f;
    codeload_heads_t is;                // the layout was made from these: what is read must have the same
    uint32_t more_at, more_len;
    uint32_t code, align, id;
    enum { LOADS, COMPARES, WAITS, SAME, CHECKS } what;     // SAME: nothing of the file is read, its data comes from the part.
                                        // CHECKS: its code is compared with a copy in flash, and nothing of it is written
    codearea_copy_t *copy;              // CHECKS: that one, which what it has is using
    bool differs;                       // CHECKS: its bytes aren't the file's
    uint32_t lost;                      // CHECKS: codecopy_lost() before the first of them was read
    bool again;                         // the second reading, after a copy that wasn't the file's: it must have this hash
    uint8_t before[PARTS_HASH];
    bool lib;
    const fs_cred_t *who;               // a library's
    kept_t *kept;                       // what it is read through, until its code has it
    uint32_t data, data_bytes;          // a library's data: from where in the file, how many bytes
    bool shares;                        // it is root's file alone, so others may have its code; and the list has a line for it
    uint64_t until;                     // WAITS: not longer; 0: it hasn't begun
    uint32_t cleared, at;               // of the code's memory; of the file, read
    filehash_t hash;
    fs_stat_t st;
    char path[];
};

// Without copies in flash nothing of them is in the image.
static bool checks(const codeload_t *c) { return CODECOPY && c->what == CHECKS; }
static bool again(const codeload_t *c) { return CODECOPY && c->again; }
static bool has_copy(const codeload_t *c) { return CODECOPY && c->copy; }

// --- its memory ----------------------------------------------------------------------------------------------------

// The same for every path of a file that may be shared: the memory's size is part of what makes two copies one, and two names of
// different length can have the same content.
static uint32_t label_bytes(const char *path) {
    size_t n = strlen(path) + 1;
    return (uint32_t)((sizeof(label_t) + (n < PATH_ROOM ? PATH_ROOM : n) + CORE1_MEM_ALIGN - 1) & ~(size_t)(CORE1_MEM_ALIGN - 1));
}

// The place in each CORE1_ARENA_WAY bytes, as near to the arenas' as its boundary allows: flash and PSRAM share a cache. A library
// has another one: if it began where the programs do, the beginnings of both would push each other out. At least 256 bytes into
// the way, as a copy in flash has its header before it (#2153). On a boundary of 2048 and more (a program: 4096) it begins with the
// way, and never gets a copy.
#define LIB_AT 1984u
_Static_assert(LIB_AT % CORE1_MEM_ALIGN == 0 && LIB_AT >= 256 && LIB_AT < CORE1_ARENA_WAY, "a region's start, in the way");

static uint32_t place_in(const codeload_t *c, uint32_t from) {
    uint32_t want = (c->lib ? LIB_AT : CORE1_ARENA_AT) & ~(c->align - 1);
    return from + ((want - from) & (CORE1_ARENA_WAY - 1));
}

static uint32_t memory_bytes(const codeload_t *c) {     // no sum can wrap: codeload_begin() has looked at both
    return label_bytes(c->path) + (has_copy(c) ? 0 : CORE1_ARENA_WAY + c->code) + c->data_bytes;
}

uint32_t codeload_at(const codeload_t *c) {
    const codeload_has_t *has = c->has;
    return has->part.part ? has->part.part->at : has->own ? has->at : place_in(c, CORE1_ARENA_WAY);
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
    m->kept = NULL;
    m->file = (part_file_t){ .ino = c->st.id.ino, .gen = c->st.id.gen, .size = c->st.size, .mtime = c->st.mtime.sec, .path = m->path,
                              .stays_out = load_private(c->is.more) };
    c->has->own = m;
    c->has->bytes = n;
    uint8_t *behind = (uint8_t *)m + label_bytes(c->path);
    c->has->at = has_copy(c) ? codecopy_at(c->copy) : place_in(c, (uint32_t)(uintptr_t)behind);
    m->copy = c->copy;
    m->data = has_copy(c) ? behind : (uint8_t *)(uintptr_t)(c->has->at + c->code);
    c->cleared = c->at = 0;
    return NULL;
}

static void close_kept(kept_t *k) {
    if (k)
        fs_close(&k->file);
    heap_release(HEAP_NATIVE, k);
}

// A piece of code's memory that nobody uses any more; NULL: nothing.
static void give_memory(void *mem) {
    if (mem)
        close_kept(((label_t *)mem)->kept);
    if (CODECOPY && mem && ((label_t *)mem)->copy)
        codecopy_unuse(((label_t *)mem)->copy);
    heap_release(HEAP_NATIVE, mem);
}

void codeload_give(void *of) {
    codeload_has_t *has = of;
    give_memory(parts_drop(&has->part));
    give_memory(has->own);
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
    if (parts_new(&has->part, c->id, c->st.size, has->own, has->bytes, has->at, c->code, &m->file)) {
        has->own = NULL;
        has->bytes = 0;
    } else {
        c->shares = false;
    }
}

// Whether `k`, kept open since the code in memory was read, is of the file that is open now, which then has the same bytes. The
// question is for fs_fstat() and nothing else: it says no when the file was changed, renamed over or removed, and when the card was
// away. Numbers remembered from before would not: a card that was changed in a PC comes back with the same ones.
static bool unchanged(const kept_t *k, const codeload_t *c) {
    fs_stat_t st;
    return k && fs_fstat(&k->file, &st) == FS_OK && st.id.ino == c->st.id.ino && st.id.gen == c->st.id.gen && st.size == c->st.size;
}

// By what a library's code is found in the list: its file's hash with one bit turned. So a program and a library never share a part,
// whatever their files have; only a library's part has data behind its code.
static void library_key(uint8_t key[PARTS_HASH], const uint8_t hash[PARTS_HASH]) {
    memcpy(key, hash, PARTS_HASH);
    key[PARTS_HASH - 1] ^= 1;
}

static bool same_file(codeload_t *c) {
    part_t *p;
    uint8_t key[PARTS_HASH];
    library_key(key, c->is.more + LOAD_LIB_HASH);   // as the note says now: once more than unchanged() needs, and no test can tell
    for (unsigned i = 0; (p = parts_at(i)); i++) {
        const label_t *m = p->mem;
        if (p->ready && p->file_len == c->st.size && p->code == c->code && !memcmp(p->hash, key, sizeof key) &&
            unchanged(m->kept, c) && parts_join_file(&c->has->part, c->id, p))
            return true;
    }
    return false;
}

// A copy in flash that may be the file's, and the memory for what belongs to it. False: none, and it is loaded.
static bool try_copy(codeload_t *c) {
    uint8_t key[PARTS_HASH];
    if (!CODECOPY || !c->shares)
        return false;
    if (c->lib)
        library_key(key, c->is.more + LOAD_LIB_HASH);
    c->copy = codecopy_take(&c->st, c->code, place_in(c, 0), c->lib ? key : NULL);
    if (c->copy && take(c)) {           // no memory even for that
        codecopy_unuse(c->copy);
        c->copy = NULL;
    }
    c->differs = false;
    c->lost = codecopy_lost();
    return c->copy;
}

// The copy won't do: memory for its code after all. Who waits for this start goes on waiting for it. NULL, or why not.
static const char *to_memory(codeload_t *c) {
    codeload_has_t *has = c->has;
    void *had = has->own;               // without a place in the list
    c->copy = NULL;
    c->what = LOADS;
    const char *why = take(c);
    if (why)
        return why;
    if (has->part.part) {
        const label_t *m = has->own;
        had = parts_move(&has->part, has->own, has->bytes, has->at, &m->file);
        if (!had)
            return "its code is ready already (a bug)";
        has->own = NULL;
        has->bytes = 0;
    }
    give_memory(had);
    return NULL;
}

// What it has of a copy is given back: from here on it is a start that has nothing yet.
static void leave_copy(codeload_t *c) {
    if (!has_copy(c))
        return;
    give_memory(parts_drop(&c->has->part));
    give_memory(c->has->own);
    *c->has = (codeload_has_t){ 0 };
    c->copy = NULL;
}

// The one place that decides where the code comes from, for programs and libraries: from memory, without reading the file or after
// it; from a copy in flash; from the file; or that isn't known before another start is done.
static void next(codeload_t *c) {
    static const uint8_t what[] = { [PARTS_LOAD] = LOADS, [PARTS_COMPARE] = COMPARES, [PARTS_WAIT] = WAITS };
    c->what = c->lib && same_file(c) ? SAME : c->shares ? what[parts_next(&c->has->part, c->st.size)] : LOADS;
    if (c->what == LOADS && try_copy(c))
        c->what = CHECKS;
    c->at = 0;
}

// A library is read through what will be kept: if somebody changes the file meanwhile, the read says so. Without one (the file is
// being written, or too many are open) it is read as it was opened, and the next start reads it too.
static void keep(codeload_t *c) {
    if (!c->lib || c->kept || c->what == WAITS || c->what == SAME)
        return;
    kept_t *k = heap_zalloc(HEAP_NATIVE, sizeof *k);
    if (k && fs_open(&k->file, c->who, c->path, FS_O_READ | FS_O_YIELD) == FS_OK && unchanged(k, c)) {
        c->kept = k;
        c->f = &k->file;
    } else if (k) {
        close_kept(k);
    }
}

// The part has its content: what was kept for reading it stays with it, in the place of one that has been revoked.
static void keep_with_part(codeload_t *c) {
    part_t *p = c->has->part.part;
    if (!c->kept || !p)
        return;
    label_t *m = p->mem;
    if (!unchanged(m->kept, c)) {
        close_kept(m->kept);
        m->kept = c->kept;
        c->kept = NULL;
    }
}

const char *codeload_begin(codeload_t **out, codeload_has_t *has, fs_file_t *f, const char *path, const codeload_heads_t *heads,
                           uint32_t code, uint32_t align, bool lib, const fs_cred_t *who) {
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
    c->is = *heads;
    c->lib = lib;
    c->who = who;
    *has = (codeload_has_t){ 0 };
    c->shares = files_root_alone(f, path, &c->st);
    (void)codecopy_lost();              // also for who finds the code in memory: it may be that of a copy
    c->st.size = fs_size(f);
    c->more_at = lib ? load_lib_more_at(heads->head, c->st.size, &why) : load_more_at(heads->head, c->st.size, &c->more_len, &why);
    if (lib) {
        c->more_len = LOAD_LIB_MORE;
        c->data_bytes = load_lib_image(heads->head, c->st.size, &c->data);
    }
    if (code > CODE_MAX || c->data_bytes > CODE_MAX - code) {
        why = "its code is too large";
    } else if (lib && !c->shares) {
        why = "others than root can change it: not used";
    } else {
        next(c);
        keep(c);
        why = c->what == LOADS ? take(c) : NULL;
    }
    if (why)
        codeload_end(c);
    else
        *out = c;
    return why;
}

const codeload_heads_t *codeload_heads(const codeload_t *c) { return &c->is; }

void codeload_go(codeload_t *c, uint32_t id) {
    c->id = id;
    if (c->what == SAME)
        c->has->part.id = id;
    announce(c);
}

void codeload_end(codeload_t *c) {
    if (!c)
        return;
    filehash_drop(&c->hash);
    close_kept(c->kept);
    heap_release(HEAP_NATIVE, c);
}

// Whether the bytes at c->at are those that the layout was made from, as far as they are of those.
static bool same_head(const codeload_t *c, const uint8_t *buf, uint32_t n) {
    const struct { const uint8_t *is; uint32_t at, len; } part[] = { { c->is.head, 0, LOAD_HEAD }, { c->is.more, c->more_at, c->more_len } };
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

static void put(codeload_t *c, const load_t *l, const uint8_t *buf, uint32_t n) {
    for (const load_piece_t *p = l->piece; p < l->piece + LOAD_PIECES; p++) {
        uint32_t from = p->from > c->at ? p->from : c->at, end = c->at + n < p->from + p->len ? c->at + n : p->from + p->len;
        bool code = is_code(l, p);
        if (from >= end || (code && c->what != LOADS && !checks(c)))
            continue;
        uint32_t to = p->to + (from - p->from) + (code ? codeload_at(c) - l->mem.code.start : 0);
        if (code && checks(c))
            c->differs = c->differs || memcmp((const void *)(uintptr_t)to, buf + (from - c->at), end - from);
        else
            memcpy((void *)(uintptr_t)to, buf + (from - c->at), end - from);
    }
}

// The copy's next bytes that are no piece of the file's: zeros, as where code is loaded.
static void check_gaps(codeload_t *c, const load_t *l, uint32_t n) {
    const uint8_t *copy = (const uint8_t *)(uintptr_t)codeload_at(c);
    for (uint32_t end = c->cleared + n; c->cleared < end;) {
        uint32_t next = end;            // where the next piece begins, or the end of the one that is here
        bool here = false;
        for (const load_piece_t *p = l->piece; p < l->piece + LOAD_PIECES; p++) {
            uint32_t at = p->to - l->mem.code.start;
            if (!p->len || !is_code(l, p) || at + p->len <= c->cleared)
                continue;
            if (at <= c->cleared) {
                here = true;
                next = at + p->len < end ? at + p->len : end;
                break;
            }
            next = at < next ? at : next;
        }
        for (; c->cleared < next && !here; c->cleared++)
            c->differs = c->differs || copy[c->cleared];
        c->cleared = next;
    }
}

// The bytes [from, from + len) of the file, as far as they are in buf: where they are there, and *n of them.
static uint32_t of_buf(const codeload_t *c, uint32_t n, uint32_t from, uint32_t len, uint32_t *there) {
    uint32_t start = from > c->at ? from : c->at, end = c->at + n < from + len ? c->at + n : from + len;
    *there = start < end ? end - start : 0;
    return start - c->at;
}

static uint8_t *image(const codeload_t *c) {
    const label_t *m = c->has->part.part ? c->has->part.part->mem : c->has->own;
    if (!m)
        parts_broken();                 // never: who loads a library has its memory
    return m->data;
}

// A library's data, as the file has it, for the starts after this one.
static void put_image(const codeload_t *c, const uint8_t *buf, uint32_t n) {
    uint32_t there, i = of_buf(c, n, c->data, c->data_bytes, &there);
    if (c->lib && (c->what == LOADS || checks(c)) && there)
        memcpy(image(c) + (c->at + i - c->data), buf + i, there);
}

// Its data, and nothing of the file: for SAME.
static void put_data(const codeload_t *c, const load_t *l) {
    for (const load_piece_t *p = l->piece; p < l->piece + LOAD_PIECES; p++)
        if (p->len && !is_code(l, p))
            memcpy((void *)(uintptr_t)p->to, image(c) + (p->from - c->data), p->len);
}

static bool hashed(const codeload_t *c) { return c->shares || c->lib || checks(c) || again(c); }

// A library has its file's hash in its note, made with zeros there: so it is hashed here as well.
static bool hash(codeload_t *c, uint8_t *buf, uint32_t n) {
    uint32_t there, i = of_buf(c, n, c->more_at + LOAD_LIB_HASH, PARTS_HASH, &there);
    if (c->lib)
        memset(buf + i, 0, there);
    return filehash_add(&c->hash, buf, n);
}

// All of the file has been read. CODELOAD_MORE: it is read once more, for code of its own and the data that belongs to it.
static codeload_step_t ends(codeload_t *c, const char **why) {
    codeload_has_t *has = c->has;
    uint8_t hash[PARTS_HASH];
    if (!hashed(c))
        return CODELOAD_DONE;
    if (!filehash_end(&c->hash, hash)) {
        *why = "the hash failed";
        return CODELOAD_FAILED;
    }
    if (c->lib && memcmp(hash, c->is.more + LOAD_LIB_HASH, PARTS_HASH)) {
        *why = "damaged: install its package again";
        return CODELOAD_FAILED;
    }
    if (c->lib)
        library_key(hash, c->is.more + LOAD_LIB_HASH);
    loop_due_now();                     // for who waits for it
    if (CODECOPY && !c->lib)            // root's alone: no other is hashed
        codecopy_remember(&c->st, hash);
    if (again(c) && memcmp(hash, c->before, PARTS_HASH)) {
        *why = "the file was changed while it was read";
        return CODELOAD_FAILED;
    }
    const bool its = checks(c) && codecopy_lost() == c->lost && !memcmp(hash, c->copy->hash, PARTS_HASH);
    const bool off = codecopy_off();    // turned off since this start took a copy: it reads the file again, for memory
    if (c->what == LOADS || (its && !c->differs && !off)) {
        give_memory(parts_loaded(&has->part, hash));
        keep_with_part(c);
        codecopy_made();
        return CODELOAD_DONE;
    }
    if (checks(c)) {                    // another file's of the same length, which stays; or damaged
        if (its && c->differs)
            codecopy_damaged(c->copy);
        *why = to_memory(c);
        c->again = true;
        memcpy(c->before, hash, PARTS_HASH);
        return *why ? CODELOAD_FAILED : CODELOAD_MORE;
    }
    if (parts_join(&has->part, c->id, c->st.size, c->code, hash)) {
        if (!off || !codecopy_runs(has->part.part)) {
            keep_with_part(c);
            return CODELOAD_DONE;
        }
        parts_drop(&has->part);         // its other users go on
    }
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
    leave_copy(c);                      // that it is the file's can't be known then
    c->shares = c->again = false;
    c->what = LOADS;
    if (!has->part.part) {
        parts_drop(&has->part);         // what it waited for
        return has->own ? NULL : take(c);
    }
    has->bytes = has->part.part->bytes;
    has->at = has->part.part->at;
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
        }
        announce(c);                    // what it has now, if anything
        keep(c);
    }
    if (c->what == SAME) {
        if (!cleared)
            return CODELOAD_LATER;
        put_data(c, l);
        return CODELOAD_DONE;
    }
    if (c->what == LOADS && c->cleared < c->code) {
        uint32_t n = c->code - c->cleared < CLEAR_STEP ? c->code - c->cleared : CLEAR_STEP;
        memset((void *)(uintptr_t)(codeload_at(c) + c->cleared), 0, n);
        c->cleared += n;
        return CODELOAD_MORE;
    }
    if (checks(c) && c->cleared < c->code) {
        check_gaps(c, l, c->code - c->cleared < CLEAR_STEP ? c->code - c->cleared : CLEAR_STEP);
        return CODELOAD_MORE;
    }
    uint32_t n = (uint32_t)c->st.size - c->at;
    if (n > room)                       // the file's blocks, whole: fewer card commands
        n = room;
    if (!cleared && (!n || has_data(c, l, n)))
        return CODELOAD_LATER;
    if (!n)
        return ends(c, why);
    if (!c->at && c->lib && !filehash_begin(&c->hash)) {
        *why = "the hash failed";
        return CODELOAD_FAILED;
    }
    if (!c->at && hashed(c) && !c->lib && !filehash_begin(&c->hash)) {  // not before it reads: the chip has one, for all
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
    put(c, l, buf, n);
    put_image(c, buf, n);
    if (hashed(c) && !hash(c, buf, n)) {
        *why = "the hash failed";
        return CODELOAD_FAILED;
    }
    c->at += n;
    return CODELOAD_MORE;
}
