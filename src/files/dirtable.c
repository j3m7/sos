// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Directory tables (#1008): see dirtable.h and docs/design/dir-table.md.

#include "files/dirtable.h"
#include "files/namehash.h"

#include <assert.h>
#include <stdatomic.h>
#include <string.h>

#define REC_SIZE 5
#define NO_HIT   UINT32_MAX
#define MAP_SLOTS (DT_CHUNK / 4)

// One directory's table. Record chunks fill chunk[0..nrc-1] and bitmap chunks
// chunk[DT_CHUNKS-1] downwards (chunk[DT_CHUNKS-1-j] is bitmap chunk j), so one fixed array
// serves both and nothing is ever reallocated (§3.2).
typedef struct {
    uint16_t fsid;
    uint32_t sclust;
    uint32_t nrec;          // records
    uint32_t end;           // the first never-used entry: everything from here on is free
    uint32_t last_hit;      // index of the last candidate returned, for dirtable_remove()
    uint32_t lru;           // tick of the last use: the lowest is evicted first
    uint32_t used_ms;       // time of the last use: idle release
    uint8_t nrc, nbc;       // record chunks, bitmap chunks
    uint8_t *chunk[DT_CHUNKS];
    // The cluster map (§4.7): map[j] is the number of cluster index j << shift; ncl clusters are
    // known in sequence from the start (map[0] = sclust). No map: map NULL; map_off: none will be
    // made (it couldn't be had, or the scan fed clusters out of sequence).
    uint32_t *map;
    uint32_t ncl;
    uint8_t shift;
    bool map_off;
} table_t;

typedef enum { MARK_NONE, MARK_TOO_BIG, MARK_NO_MEMORY, MARK_OFF_SPEC } mark_kind_t;

typedef struct {
    uint16_t fsid;
    uint8_t kind;
    uint32_t sclust;
    uint32_t count;         // too big: the records the failed build reached, kept up to date
    uint32_t entries;       // too big: the directory's size in entries
    uint32_t seq;           // age: the lowest is replaced first
    uint32_t set_ms;        // no memory: when it was set
} mark_t;

#define HDR_COST   (sizeof(table_t) + DT_ALLOC_COST)
#define CHUNK_COST (DT_CHUNK + DT_ALLOC_COST)

// TAKE_WAIT: only an eviction would make room, and the build may not evict yet (§4.6).
typedef enum { TAKE_OK, TAKE_TOO_BIG, TAKE_NO_MEMORY, TAKE_WAIT } take_t;

// A directory whose build stopped with TAKE_WAIT: its next build may evict from the start.
typedef struct {
    uint16_t fsid;
    bool set;
    uint32_t sclust;
} want_t;

static struct {
    const dirtable_env_t *env;
    size_t budget, used;
    table_t *t[DT_MAX];
    table_t *build;             // the table being built (not in t[]), or NULL
    uint32_t build_entries;
    bool build_evict;           // the build may evict others: its scan passed DT_MIN_SECTORS
    want_t want[DT_MAX];
    unsigned want_next;
    want_t waiting;             // a build stopped with TAKE_WAIT whose scan goes on
    bool lookup;                // a candidate loop is open
    bool wrote, drop_deferred;
    uint32_t tick, mark_seq;
    mark_t mark[DT_MARKS];
    dirtable_stats_t st;
} dt;

static atomic_bool pressure;

// ---------------------------------------------------------------- the key

uint16_t dirtable_key_fold(uint32_t h) {
    return (uint16_t)(h ^ (h >> 16));     // FNV's low bits mix worst: fold, don't cut
}

uint16_t dirtable_key(const uint16_t *s, size_t n) {
    return dirtable_key_fold(namehash(s, n));
}

// ---------------------------------------------------------------- records and bits

static uint64_t rec_get(const table_t *t, uint32_t i) {
    const uint8_t *p = t->chunk[i / DT_PER_CHUNK] + (i % DT_PER_CHUNK) * REC_SIZE;
    return (uint64_t)p[0] << 32 | (uint64_t)p[1] << 24 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 8 | p[4];
}

static void rec_put(table_t *t, uint32_t i, uint64_t v) {
    uint8_t *p = t->chunk[i / DT_PER_CHUNK] + (i % DT_PER_CHUNK) * REC_SIZE;
    p[0] = (uint8_t)(v >> 32);
    p[1] = (uint8_t)(v >> 24);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 8);
    p[4] = (uint8_t)v;
}

// A record as one number that sorts as (key, position).
static uint64_t rec_of(uint16_t key, uint32_t pos) {
    return (uint64_t)key << 24 | pos;
}
static uint16_t rec_key(uint64_t v) { return (uint16_t)(v >> 24); }
static uint32_t rec_pos(uint64_t v) { return (uint32_t)(v & DT_MAX_POS); }

// The first index whose record is >= v.
static uint32_t lower_bound(const table_t *t, uint64_t v) {
    uint32_t lo = 0, hi = t->nrec;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (rec_get(t, mid) < v) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

// Opens a slot at i: records i..nrec-1 move up one, chunk by chunk (memmove inside a chunk, the
// last record of each chunk carried into the next). Slot nrec must exist.
static void rec_shift_up(table_t *t, uint32_t i) {
    uint32_t n = t->nrec, ci = i / DT_PER_CHUNK, c = n / DT_PER_CHUNK;
    for (;;) {
        uint8_t *b = t->chunk[c];
        uint32_t lo = c == ci ? i % DT_PER_CHUNK : 0;
        uint32_t hi = c == n / DT_PER_CHUNK ? n % DT_PER_CHUNK : DT_PER_CHUNK - 1;
        memmove(b + (lo + 1) * REC_SIZE, b + lo * REC_SIZE, (hi - lo) * REC_SIZE);
        if (c == ci) break;
        memcpy(b, t->chunk[c - 1] + (DT_PER_CHUNK - 1) * REC_SIZE, REC_SIZE);
        c--;
    }
}

// Closes the slot at i: records i+1..nrec-1 move down one.
static void rec_shift_down(table_t *t, uint32_t i) {
    uint32_t last = t->nrec - 1, c = i / DT_PER_CHUNK, lc = last / DT_PER_CHUNK;
    uint32_t lo = i % DT_PER_CHUNK;
    for (;;) {
        uint8_t *b = t->chunk[c];
        uint32_t hi = c == lc ? last % DT_PER_CHUNK : DT_PER_CHUNK - 1;
        memmove(b + lo * REC_SIZE, b + (lo + 1) * REC_SIZE, (hi - lo) * REC_SIZE);
        if (c == lc) break;
        memcpy(b + (DT_PER_CHUNK - 1) * REC_SIZE, t->chunk[c + 1], REC_SIZE);
        c++;
        lo = 0;
    }
}

static uint8_t *bmp_chunk(const table_t *t, uint32_t j) {
    return t->chunk[DT_CHUNKS - 1 - j];
}

// Entries past the bitmap's chunks read as free.
static bool bit_get(const table_t *t, uint32_t pos) {
    uint32_t j = pos / DT_BITS_PER_CHUNK, b = pos % DT_BITS_PER_CHUNK;
    if (j >= t->nbc) return false;
    return bmp_chunk(t, j)[b / 8] >> (b % 8) & 1;
}

// The bitmap must cover pos.
static void bit_set(table_t *t, uint32_t pos, bool on) {
    uint32_t b = pos % DT_BITS_PER_CHUNK;
    uint8_t *p = &bmp_chunk(t, pos / DT_BITS_PER_CHUNK)[b / 8];
    if (on) *p |= (uint8_t)(1u << (b % 8));
    else *p &= (uint8_t)~(1u << (b % 8));
}

// ---------------------------------------------------------------- memory and the budget

// The chunks a table of `records` records over `entries` entries takes: at least one of each.
static size_t chunks_for(uint32_t records, uint32_t entries) {
    size_t rc = (records + DT_PER_CHUNK - 1) / DT_PER_CHUNK;
    size_t bc = (entries + DT_BITS_PER_CHUNK - 1) / DT_BITS_PER_CHUNK;
    return (rc ? rc : 1) + (bc ? bc : 1);
}

static size_t bytes_for(uint32_t records, uint32_t entries) {
    return HDR_COST + chunks_for(records, entries) * CHUNK_COST;
}

// Whether such a table fits `bytes` and the table's chunk pointers. At the default budget the
// bytes bind first (64 chunks cost more than 32 KB); a test build's larger budget (`mem limit
// dirtable`) can reach the DT_CHUNKS pointers first.
static bool fits_in(uint32_t records, uint32_t entries, size_t bytes) {
    return bytes_for(records, entries) <= bytes && chunks_for(records, entries) <= DT_CHUNKS;
}

static void free_map(table_t *t) {
    if (t->map) {
        dt.env->release(t->map);
        dt.used -= CHUNK_COST;
        t->map = NULL;
    }
}

static void free_table(table_t *t) {
    free_map(t);
    for (unsigned i = 0; i < DT_CHUNKS; i++)
        if (t->chunk[i]) {
            dt.env->release(t->chunk[i]);
            dt.used -= CHUNK_COST;
        }
    dt.env->release(t);
    dt.used -= HDR_COST;
}

static int slot_of(const table_t *t) {
    for (int i = 0; i < DT_MAX; i++)
        if (dt.t[i] == t) return i;
    return -1;
}

static void remove_table(table_t *t) {
    int i = slot_of(t);
    if (i >= 0) dt.t[i] = NULL;
    free_table(t);
}

// Frees the least recently used table other than keep (and never the one being built).
static bool evict_lru(const table_t *keep) {
    table_t *v = NULL;
    for (int i = 0; i < DT_MAX; i++) {
        table_t *t = dt.t[i];
        if (t && t != keep && (!v || (int32_t)(t->lru - v->lru) < 0)) v = t;
    }
    if (!v) return false;
    remove_table(v);
    dt.st.evictions++;
    return true;
}

static bool others_than(const table_t *self) {
    for (int i = 0; i < DT_MAX; i++)
        if (dt.t[i] && dt.t[i] != self) return true;
    return false;
}

// n bytes for `self` (a table, or the build's; `build`: for the build, self or its header):
// within the budget (evicting other tables) and only while the heap keeps its reserve +
// DT_MARGIN after taking them (§3.5). A build evicts only once its scan has shown the directory
// big (dirtable_build_progress()), so a small directory's build never costs a large table.
static take_t take(size_t n, const table_t *self, bool build, void **out) {
    while (dt.used + n + DT_ALLOC_COST > dt.budget) {
        if (!others_than(self)) return TAKE_TOO_BIG;
        if (build && !dt.build_evict) return TAKE_WAIT;
        evict_lru(self);
    }
    if (dt.env->largest_free() < dt.env->reserve() + DT_MARGIN + n) return TAKE_NO_MEMORY;
    void *p = dt.env->alloc(n);
    if (!p) return TAKE_NO_MEMORY;
    dt.used += n + DT_ALLOC_COST;
    *out = p;
    return TAKE_OK;
}

static take_t add_rec_chunk(table_t *t) {
    if (t->nrc + t->nbc >= DT_CHUNKS) return TAKE_TOO_BIG;
    void *p;
    take_t r = take(DT_CHUNK, t, t == dt.build, &p);
    if (r == TAKE_OK) t->chunk[t->nrc++] = p;
    return r;
}

// Bitmap chunks up to and including the one holding pos, zeroed.
static take_t cover_bits(table_t *t, uint32_t pos) {
    while (pos / DT_BITS_PER_CHUNK >= t->nbc) {
        if (t->nrc + t->nbc >= DT_CHUNKS) return TAKE_TOO_BIG;
        void *p;
        take_t r = take(DT_CHUNK, t, t == dt.build, &p);
        if (r != TAKE_OK) return r;
        memset(p, 0, DT_CHUNK);
        t->chunk[DT_CHUNKS - 1 - t->nbc++] = p;
    }
    return TAKE_OK;
}

// ---------------------------------------------------------------- the cluster map (§4.7)

// Cluster idx of the directory is clust; idx must be t->ncl. A map is made when the second
// cluster arrives (one cluster has nothing to walk); without one only ncl counts.
static void build_fail(take_t why);

static void map_put(table_t *t, uint32_t idx, uint32_t clust) {
    if (t->map_off) return;
    if (idx == 0) {
        if (clust != t->sclust) t->map_off = true;
        else t->ncl = 1;
        return;
    }
    if (!t->map) {
        void *p;
        take_t r = take(DT_CHUNK, t, t == dt.build, &p);
        if (r == TAKE_WAIT) {           // as for any chunk of the build
            build_fail(r);
            return;
        }
        if (r != TAKE_OK) {
            t->map_off = true;          // the table works without it
            return;
        }
        t->map = p;
        t->map[0] = t->sclust;
        t->shift = 0;
    }
    if ((idx & ((1u << t->shift) - 1)) == 0) {
        uint32_t j = idx >> t->shift;
        if (j >= MAP_SLOTS) {           // full: keep every other slot, twice the stride
            for (uint32_t k = 0; k < MAP_SLOTS / 2; k++) t->map[k] = t->map[2 * k];
            t->shift++;
            j = idx >> t->shift;
        }
        t->map[j] = clust;
    }
    t->ncl = idx + 1;
}

static void map_discard(table_t *t) {
    free_map(t);
    t->map_off = true;
}

// ---------------------------------------------------------------- marks

static mark_t *find_mark(uint16_t fsid, uint32_t sclust) {
    for (unsigned i = 0; i < DT_MARKS; i++)
        if (dt.mark[i].kind != MARK_NONE && dt.mark[i].fsid == fsid && dt.mark[i].sclust == sclust)
            return &dt.mark[i];
    return NULL;
}

static void set_mark(uint16_t fsid, uint32_t sclust, mark_kind_t kind, uint32_t count,
                     uint32_t entries) {
    mark_t *m = find_mark(fsid, sclust);
    for (unsigned i = 0; !m && i < DT_MARKS; i++)
        if (dt.mark[i].kind == MARK_NONE) m = &dt.mark[i];
    if (!m) {
        m = &dt.mark[0];
        for (unsigned i = 1; i < DT_MARKS; i++)
            if ((int32_t)(dt.mark[i].seq - m->seq) < 0) m = &dt.mark[i];
    }
    *m = (mark_t){.fsid = fsid, .kind = (uint8_t)kind, .sclust = sclust, .count = count,
                  .entries = entries, .seq = ++dt.mark_seq, .set_ms = dt.env->now_ms()};
}

// A "too big" mark goes when its records and a bitmap for the directory fit in three quarters of
// the budget (§3.3, decision 2).
static void too_big_check(mark_t *m) {
    if (fits_in(m->count, m->entries, dt.budget / 4 * 3)) m->kind = MARK_NONE;
}

// ---------------------------------------------------------------- tables

static table_t *find(uint16_t fsid, uint32_t sclust) {
    for (int i = 0; i < DT_MAX; i++)
        if (dt.t[i] && dt.t[i]->fsid == fsid && dt.t[i]->sclust == sclust) return dt.t[i];
    return NULL;
}

static void touch(table_t *t) {
    t->lru = ++dt.tick;
    t->used_ms = dt.env->now_ms();
}

static table_t *use(uint16_t fsid, uint32_t sclust) {
    table_t *t = find(fsid, sclust);
    if (t) touch(t);
    return t;
}

// A table that failed to grow: gone, and the directory marked so no build is tried again soon.
static void fail_table(table_t *t, take_t why, uint32_t records, uint32_t entries) {
    uint16_t fsid = t->fsid;
    uint32_t sclust = t->sclust;
    remove_table(t);
    dt.st.drops++;
    set_mark(fsid, sclust, why == TAKE_TOO_BIG ? MARK_TOO_BIG : MARK_NO_MEMORY, records, entries);
}

static void drop_tables(void) {
    for (int i = 0; i < DT_MAX; i++)
        if (dt.t[i]) {
            remove_table(dt.t[i]);
            dt.st.drops++;
        }
}

static void build_free(void);

// A change to the directory being built: the scan that feeds the build may have passed the
// change's position already, so the table would miss it (a false "absent"). The build ends
// without a table; the next miss builds again.
static void abort_build_of(uint16_t fsid, uint32_t sclust) {
    if (dt.build && dt.build->fsid == fsid && dt.build->sclust == sclust) build_free();
}

// ---------------------------------------------------------------- public: setup

void dirtable_init(const dirtable_env_t *env) {
    memset(&dt, 0, sizeof dt);
    dt.env = env;
    dt.budget = memlimit_get(MEMLIMIT_DIRTABLE);    // DT_BUDGET, or `mem limit dirtable`
    atomic_store(&pressure, false);
}

bool dirtable_ready(void) {
    return dt.env != NULL;
}

void dirtable_set_budget(size_t bytes) {
    bool more = bytes > dt.budget;
    dt.budget = bytes;
    while (dt.used > dt.budget && evict_lru(dt.build)) {}
    // A directory marked too big for the old budget may fit the new one: judged again now, not
    // only at its next removal, so a raised budget takes effect for it at once.
    for (unsigned i = 0; more && i < DT_MARKS; i++)
        if (dt.mark[i].kind == MARK_TOO_BIG) too_big_check(&dt.mark[i]);
}

// ---------------------------------------------------------------- public: lookup

dt_find_t dirtable_candidate(uint16_t fsid, uint32_t sclust, uint16_t key, bool first,
                             uint32_t after, uint32_t *pos) {
    table_t *t = use(fsid, sclust);
    if (!t) return DT_NO_TABLE;
    dt.lookup = true;
    if (!first && after >= DT_MAX_POS) return DT_NONE;     // nothing can come after it
    uint32_t i = lower_bound(t, first ? rec_of(key, 0) : rec_of(key, after) + 1);
    if (i >= t->nrec || rec_key(rec_get(t, i)) != key) return DT_NONE;
    t->last_hit = i;
    *pos = rec_pos(rec_get(t, i));
    return DT_FOUND;
}

void dirtable_lookup_end(void) {
    dt.lookup = false;
}

// ---------------------------------------------------------------- public: allocation

bool dirtable_hint(uint16_t fsid, uint32_t sclust, uint32_t n, uint32_t *pos) {
    table_t *t = use(fsid, sclust);
    if (!t || n == 0) return false;     // no set has 0 entries: let FatFs scan
    uint32_t run = 0, limit = t->nbc * DT_BITS_PER_CHUNK;
    for (uint32_t p = 0; p < limit; p++) {
        if (p % 8 == 0 && run == 0 && p + 8 <= limit &&
            bmp_chunk(t, p / DT_BITS_PER_CHUNK)[(p % DT_BITS_PER_CHUNK) / 8] == 0xFF) {
            p += 7;                     // a full byte: no free entry in it
            continue;
        }
        if (bit_get(t, p)) run = 0;
        else if (++run == n) {
            *pos = p + 1 - n;
            return true;
        }
    }
    *pos = limit - run;                 // past the bitmap everything is free
    return true;
}

dt_entry_t dirtable_entry(uint16_t fsid, uint32_t sclust, uint32_t pos) {
    table_t *t = find(fsid, sclust);
    if (!t) return DT_ENTRY_NO_TABLE;
    if (pos >= t->end) return DT_ENTRY_PAST_END;
    return bit_get(t, pos) ? DT_ENTRY_USED : DT_ENTRY_FREE;
}

// ---------------------------------------------------------------- public: changes

void dirtable_insert(uint16_t fsid, uint32_t sclust, uint16_t key, uint32_t pos, uint32_t n,
                     uint32_t entries) {
    abort_build_of(fsid, sclust);
    mark_t *m = find_mark(fsid, sclust);
    if (m && m->kind == MARK_TOO_BIG) {
        m->count++;
        if (entries > m->entries) m->entries = entries;
    }
    table_t *t = use(fsid, sclust);
    if (!t) return;
    if (n == 0 || pos > DT_MAX_POS || n > DT_MAX_POS + 1 - pos) {
        remove_table(t);                // can't be described: no table (not a real exFAT set)
        dt.st.drops++;
        return;
    }
    take_t r = TAKE_OK;
    if (t->nrec == (uint32_t)t->nrc * DT_PER_CHUNK) r = add_rec_chunk(t);
    if (r == TAKE_OK) r = cover_bits(t, pos + n - 1);
    if (r != TAKE_OK) {
        fail_table(t, r, t->nrec + 1, entries);
        return;
    }
    for (uint32_t i = 0; i < n; i++) bit_set(t, pos + i, true);
    if (pos + n > t->end) t->end = pos + n;
    uint64_t v = rec_of(key, pos);
    uint32_t i = lower_bound(t, v);
    rec_shift_up(t, i);
    rec_put(t, i, v);
    t->nrec++;
    if (t->last_hit != NO_HIT && t->last_hit >= i) t->last_hit++;
}

void dirtable_remove(uint16_t fsid, uint32_t sclust, uint32_t pos, uint32_t n, uint32_t entries) {
    abort_build_of(fsid, sclust);
    mark_t *m = find_mark(fsid, sclust);
    if (m && m->kind == MARK_TOO_BIG) {
        if (m->count) m->count--;
        if (entries > m->entries) m->entries = entries;
        too_big_check(m);
    }
    table_t *t = use(fsid, sclust);
    if (!t) return;
    // Nearly always the set the same call just looked up; in f_rename() an insert came between,
    // which moves it by one at most (§4.5).
    uint32_t idx = NO_HIT;
    if (t->last_hit != NO_HIT) {
        for (int d = 0; d <= 2 && idx == NO_HIT; d++) {
            uint32_t c = d == 0 ? t->last_hit : d == 1 ? t->last_hit + 1 : t->last_hit - 1;
            if (c < t->nrec && rec_pos(rec_get(t, c)) == pos) idx = c;
        }
    }
    for (uint32_t i = 0; idx == NO_HIT && i < t->nrec; i++)
        if (rec_pos(rec_get(t, i)) == pos) idx = i;
    bool ok = idx != NO_HIT && n > 0 && pos + n <= t->end;
    for (uint32_t i = 0; ok && i < n; i++) ok = bit_get(t, pos + i);
    if (!ok) {
        remove_table(t);
        dt.st.drops++;
        return;
    }
    for (uint32_t i = 0; i < n; i++) bit_set(t, pos + i, false);
    rec_shift_down(t, idx);
    t->nrec--;
    t->last_hit = NO_HIT;
    uint32_t need = (t->nrec + DT_PER_CHUNK - 1) / DT_PER_CHUNK;
    if (need == 0) need = 1;
    while (t->nrc > need) {
        dt.env->release(t->chunk[--t->nrc]);
        t->chunk[t->nrc] = NULL;
        dt.used -= CHUNK_COST;
    }
}

// ---------------------------------------------------------------- public: building

static void build_free(void) {
    if (dt.build) free_table(dt.build);
    dt.build = NULL;
}

static void want_set(uint16_t fsid, uint32_t sclust) {
    for (unsigned i = 0; i < DT_MAX; i++)
        if (dt.want[i].set && dt.want[i].fsid == fsid && dt.want[i].sclust == sclust) return;
    dt.want[dt.want_next] = (want_t){.fsid = fsid, .set = true, .sclust = sclust};
    dt.want_next = (dt.want_next + 1) % DT_MAX;
    dt.st.waits++;
}

// Whether the directory's last build stopped for TAKE_WAIT; clears it.
static bool want_take(uint16_t fsid, uint32_t sclust) {
    for (unsigned i = 0; i < DT_MAX; i++)
        if (dt.want[i].set && dt.want[i].fsid == fsid && dt.want[i].sclust == sclust) {
            dt.want[i].set = false;
            return true;
        }
    return false;
}

static void build_fail(take_t why) {
    table_t *b = dt.build;
    uint16_t fsid = b->fsid;
    uint32_t sclust = b->sclust, count = b->nrec + (why == TAKE_TOO_BIG);
    build_free();
    if (why == TAKE_WAIT) {             // no mark; wanted if its scan turns out large
        dt.waiting = (want_t){.fsid = fsid, .set = true, .sclust = sclust};
        return;
    }
    set_mark(fsid, sclust, why == TAKE_TOO_BIG ? MARK_TOO_BIG : MARK_NO_MEMORY, count,
             dt.build_entries);
}

bool dirtable_build_begin(uint16_t fsid, uint32_t sclust, uint32_t entries) {
    dirtable_build_abort();
    dt.waiting.set = false;
    if (find(fsid, sclust) || find_mark(fsid, sclust)) return false;
    dt.build_evict = want_take(fsid, sclust);
    void *p;
    take_t r = take(sizeof(table_t), NULL, true, &p);
    if (r == TAKE_WAIT) {
        dt.waiting = (want_t){.fsid = fsid, .set = true, .sclust = sclust};
        return false;
    }
    if (r != TAKE_OK) {
        set_mark(fsid, sclust, r == TAKE_TOO_BIG ? MARK_TOO_BIG : MARK_NO_MEMORY, 0, entries);
        return false;
    }
    table_t *t = p;
    memset(t, 0, sizeof *t);
    t->fsid = fsid;
    t->sclust = sclust;
    t->last_hit = NO_HIT;
    dt.build = t;
    dt.build_entries = entries;
    dt.st.builds++;
    r = add_rec_chunk(t);
    if (r == TAKE_OK) r = cover_bits(t, 0);
    if (r != TAKE_OK) {
        build_fail(r);
        return false;
    }
    return true;
}

void dirtable_build_progress(uint32_t sectors) {
    if (sectors < DT_MIN_SECTORS) return;
    if (dt.build) {
        dt.build_evict = true;
    } else if (dt.waiting.set) {        // a waited build's directory is large: next time, evict
        want_set(dt.waiting.fsid, dt.waiting.sclust);
        dt.waiting.set = false;
    }
}

bool dirtable_building(void) {
    return dt.build != NULL;
}

void dirtable_build_set(uint16_t key, uint32_t pos, uint32_t n) {
    table_t *t = dt.build;
    if (!t) return;
    if (n == 0 || pos > DT_MAX_POS || n > DT_MAX_POS + 1 - pos) {
        dirtable_build_abort();
        return;
    }
    take_t r = TAKE_OK;
    if (t->nrec == (uint32_t)t->nrc * DT_PER_CHUNK) r = add_rec_chunk(t);
    if (r == TAKE_OK) r = cover_bits(t, pos + n - 1);
    if (r != TAKE_OK) {
        build_fail(r);
        return;
    }
    for (uint32_t i = 0; i < n; i++) bit_set(t, pos + i, true);
    if (pos + n > t->end) t->end = pos + n;
    rec_put(t, t->nrec++, rec_of(key, pos));   // appended in scan order; sorted at the end
}

void dirtable_build_used(uint32_t pos) {
    table_t *t = dt.build;
    if (!t) return;
    if (pos > DT_MAX_POS) {
        dirtable_build_abort();
        return;
    }
    take_t r = cover_bits(t, pos);
    if (r != TAKE_OK) {
        build_fail(r);
        return;
    }
    bit_set(t, pos, true);
    if (pos + 1 > t->end) t->end = pos + 1;
}

static void sift(table_t *t, uint32_t root, uint32_t n) {
    uint64_t v = rec_get(t, root);
    for (;;) {
        uint32_t c = 2 * root + 1;
        if (c >= n) break;
        uint64_t cv = rec_get(t, c);
        if (c + 1 < n) {
            uint64_t rv = rec_get(t, c + 1);
            if (rv > cv) {
                c++;
                cv = rv;
            }
        }
        if (cv <= v) break;
        rec_put(t, root, cv);
        root = c;
    }
    rec_put(t, root, v);
}

// In place, no extra memory (§3.2).
static void heapsort(table_t *t) {
    uint32_t n = t->nrec;
    if (n < 2) return;
    for (uint32_t i = n / 2; i-- > 0;) sift(t, i, n);
    for (uint32_t end = n - 1; end > 0; end--) {
        uint64_t top = rec_get(t, 0);
        rec_put(t, 0, rec_get(t, end));
        rec_put(t, end, top);
        sift(t, 0, end);
    }
}

bool dirtable_build_end(uint32_t end, uint32_t sectors) {
    table_t *t = dt.build;
    if (!t) return false;
    if (sectors < DT_MIN_SECTORS || end > DT_MAX_POS + 1 || end < t->end ||
        find_mark(t->fsid, t->sclust)) {
        // Small, or the scan's end contradicts what it fed (an in-use entry past it: §4.3's
        // off-spec case, which dir_alloc() marks when it meets it), or the directory was marked
        // meanwhile (no path does that today: a change to it ends the build first).
        build_free();
        return false;
    }
    t->end = end;
    heapsort(t);
    int slot = -1;
    for (int i = 0; i < DT_MAX && slot < 0; i++)
        if (!dt.t[i]) slot = i;
    if (slot < 0) {
        evict_lru(t);
        for (int i = 0; i < DT_MAX && slot < 0; i++)
            if (!dt.t[i]) slot = i;
    }
    dt.build = NULL;
    dt.t[slot] = t;
    touch(t);
    dt.st.kept++;
    return true;
}

void dirtable_build_abort(void) {
    build_free();
}

void dirtable_build_cluster(uint32_t idx, uint32_t clust) {
    table_t *t = dt.build;
    if (!t || t->map_off) return;
    if (idx != t->ncl) map_discard(t);  // out of sequence: no map (the scan is sequential)
    else map_put(t, idx, clust);
}

void dirtable_grew(uint16_t fsid, uint32_t sclust, uint32_t idx, uint32_t clust) {
    abort_build_of(fsid, sclust);
    table_t *t = find(fsid, sclust);
    if (!t || t->map_off || t->ncl == 0) return;
    if (idx < t->ncl) {                 // a stretch inside the known chain: the map is wrong
        remove_table(t);
        dt.st.drops++;
        return;
    }
    if (idx == t->ncl) map_put(t, idx, clust);
    // past it: the map stays the prefix it is
}

bool dirtable_cluster(uint16_t fsid, uint32_t sclust, uint32_t idx, uint32_t *at,
                      uint32_t *clust) {
    const table_t *t = find(fsid, sclust);
    if (!t || !t->map || t->ncl < 2 || idx == 0) return false;
    uint32_t last = idx < t->ncl ? idx : t->ncl - 1;
    uint32_t j = last >> t->shift, slots = ((t->ncl - 1) >> t->shift) + 1;
    if (j == 0 || j >= slots || t->map[0] != sclust) return false;
    *at = j << t->shift;
    *clust = t->map[j];
    return true;
}

bool dirtable_fits(uint32_t entries) {
    return fits_in(entries / 3, entries, dt.budget);
}

// ---------------------------------------------------------------- public: dropping

void dirtable_drop(uint16_t fsid, uint32_t sclust) {
    abort_build_of(fsid, sclust);
    table_t *t = find(fsid, sclust);
    if (t) {
        remove_table(t);
        dt.st.drops++;
    }
}

void dirtable_mark_offspec(uint16_t fsid, uint32_t sclust) {
    dirtable_drop(fsid, sclust);            // and a build of it
    set_mark(fsid, sclust, MARK_OFF_SPEC, 0, 0);
}

void dirtable_forget(uint16_t fsid, uint32_t sclust) {
    dirtable_drop(fsid, sclust);            // and a build of it
    mark_t *m = find_mark(fsid, sclust);
    if (m) m->kind = MARK_NONE;
    (void)want_take(fsid, sclust);          // a new directory at the cluster starts afresh
    if (dt.waiting.set && dt.waiting.fsid == fsid && dt.waiting.sclust == sclust)
        dt.waiting.set = false;
}

static void drop_everything(void) {
    build_free();
    drop_tables();
    for (unsigned i = 0; i < DT_MARKS; i++) dt.mark[i].kind = MARK_NONE;
    memset(dt.want, 0, sizeof dt.want);
    dt.waiting.set = false;
}

void dirtable_drop_all(void) {
    if (dt.build || dt.lookup) {
        dt.drop_deferred = true;
        dt.st.busy_drops++;
        if (dt.env->busy_drop) dt.env->busy_drop();
        else assert(0 && "dirtable_drop_all() while a table is in use");
        return;
    }
    drop_everything();
}

bool dirtable_marked(uint16_t fsid, uint32_t sclust) {
    return find_mark(fsid, sclust) != NULL;
}

// ---------------------------------------------------------------- public: leaving a call

void dirtable_wrote(void) {
    dt.wrote = true;
}

bool dirtable_leave(dt_leave_t kind) {
    dirtable_build_abort();
    dt.waiting.set = false;
    dt.lookup = false;
    bool any = false;
    for (int i = 0; i < DT_MAX; i++) any |= dt.t[i] != NULL;
    bool dropped = false;
    if (dt.drop_deferred) {
        dt.drop_deferred = false;
        drop_everything();
        dropped = any;
    } else if (kind == DT_LEAVE_ERROR || (kind == DT_LEAVE_DENIED && dt.wrote)) {
        drop_tables();
        dropped = any;
    }
    dt.wrote = false;
    return dropped;
}

// ---------------------------------------------------------------- public: the main loop

void dirtable_pressure(void) {
    if (dt.env && dt.env->own_pool) return;     // in PSRAM: dropping them frees no SRAM
    atomic_store(&pressure, true);
}

void dirtable_reclaim(void) {
    if (!dirtable_ready()) return;
    dirtable_pressure();
    dirtable_poll();
}

void dirtable_pool_pressure(void) {
    if (dt.env && dt.env->own_pool) atomic_store(&pressure, true);
}

void dirtable_pool_reclaim(void) {
    if (!dirtable_ready() || !dt.env->own_pool) return;
    dirtable_pool_pressure();
    dirtable_poll();
}

void dirtable_poll(void) {
    bool pressed = atomic_exchange(&pressure, false);
    if (dt.build || dt.lookup) {            // never inside a FatFs call: keep it for next time
        if (pressed) atomic_store(&pressure, true);
        return;
    }
    if (pressed) drop_tables();
    uint32_t now = dt.env->now_ms();
    for (int i = 0; i < DT_MAX; i++)
        if (dt.t[i] && now - dt.t[i]->used_ms >= DT_IDLE_MS) {
            remove_table(dt.t[i]);
            dt.st.drops++;
        }
    // The heap is looked at (a walk of its free list) only when a "no memory" mark is there.
    int room = -1;                          // -1: not looked at yet
    for (unsigned i = 0; i < DT_MARKS; i++) {
        mark_t *m = &dt.mark[i];
        if (m->kind != MARK_NO_MEMORY) continue;
        if (room < 0)
            room = !pressed && dt.env->largest_free() >= dt.env->reserve() + DT_CLEAR_MARGIN;
        if (room || now - m->set_ms >= DT_IDLE_MS)
            m->kind = MARK_NONE;
    }
}

dirtable_stats_t dirtable_stats(void) {
    dirtable_stats_t s = dt.st;
    s.tables = 0;
    s.records = 0;
    s.maps = 0;
    for (int i = 0; i < DT_MAX; i++)
        if (dt.t[i]) {
            s.tables++;
            s.records += dt.t[i]->nrec;
            s.maps += dt.t[i]->map != NULL;
        }
    s.marks = 0;
    for (unsigned i = 0; i < DT_MARKS; i++) s.marks += dt.mark[i].kind != MARK_NONE;
    s.bytes = dt.used;
    return s;
}
