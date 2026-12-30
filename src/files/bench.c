// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sd bench`'s patterns, timing, verifying and results (bench.h).

#include "files/bench.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "files/cardid.h"

// --- the histogram -----------------------------------------------------------------------------

void bench_hist_clear(bench_hist_t *h) {
    memset(h, 0, sizeof *h);
}

static unsigned bucket_of(uint32_t v) {
    if (v < 8)
        return v;
    unsigned e = 31u - (unsigned)__builtin_clz(v);          // 3 or more
    return 8 + (e - 3) * 8 + ((v >> (e - 3)) & 7u);
}

// The top of bucket b: the largest value it holds.
static uint32_t bucket_top(unsigned b) {
    if (b < 8)
        return b;
    unsigned e = (b - 8) / 8 + 3, sub = (b - 8) % 8;
    return ((8u + sub + 1) << (e - 3)) - 1;
}

void bench_hist_add(bench_hist_t *h, uint64_t us) {
    uint32_t v = us > BENCH_HIST_TOP ? BENCH_HIST_TOP : (uint32_t)us;
    h->count[bucket_of(v)]++;
    h->n++;
    if (v > h->max_us)
        h->max_us = v;
}

uint32_t bench_hist_pct(const bench_hist_t *h, unsigned per_mille) {
    if (!h->n)
        return 0;
    uint64_t rank = ((uint64_t)h->n * per_mille + 999) / 1000;     // the sample the percentile is
    if (rank < 1)
        rank = 1;
    uint64_t seen = 0;
    for (unsigned b = 0; b < BENCH_BUCKETS; b++) {
        seen += h->count[b];
        if (seen >= rank) {
            uint32_t top = bucket_top(b);
            return top < h->max_us ? top : h->max_us;
        }
    }
    return h->max_us;
}

// --- the data ----------------------------------------------------------------------------------

static uint32_t mix(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

// The first word of a sector's data, from the seed and the card's sector.
static uint32_t sector_start(uint32_t seed, uint64_t lba) {
    uint32_t x = mix(seed ^ mix((uint32_t)lba) ^ mix((uint32_t)(lba >> 32) + 0x9e3779b9u));
    return x ? x : 1;
}

static uint32_t step(uint32_t x) {
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return x;
}

void bench_fill(uint8_t *buf, uint64_t lba, uint32_t n, uint32_t seed) {
    for (uint32_t s = 0; s < n; s++) {
        uint32_t x = sector_start(seed, lba + s);
        uint8_t *p = buf + (size_t)s * BENCH_SECTOR;
        for (unsigned w = 0; w < BENCH_SECTOR / 4; w++) {
            x = step(x);
            p[4 * w] = (uint8_t)x;
            p[4 * w + 1] = (uint8_t)(x >> 8);
            p[4 * w + 2] = (uint8_t)(x >> 16);
            p[4 * w + 3] = (uint8_t)(x >> 24);
        }
    }
}

uint32_t bench_check(const uint8_t *buf, uint64_t lba, uint32_t n, uint32_t seed,
                     uint64_t *first_bad) {
    uint32_t bad = 0;
    for (uint32_t s = 0; s < n; s++) {
        uint32_t x = sector_start(seed, lba + s);
        const uint8_t *p = buf + (size_t)s * BENCH_SECTOR;
        bool same = true;
        for (unsigned w = 0; w < BENCH_SECTOR / 4 && same; w++) {
            x = step(x);
            same = p[4 * w] == (uint8_t)x && p[4 * w + 1] == (uint8_t)(x >> 8) &&
                   p[4 * w + 2] == (uint8_t)(x >> 16) && p[4 * w + 3] == (uint8_t)(x >> 24);
        }
        if (!same) {
            if (!bad && first_bad)
                *first_bad = lba + s;
            bad++;
        }
    }
    return bad;
}

// --- the patterns ------------------------------------------------------------------------------

#define W(k, l, n, rnd, a) {k, l, n, true, rnd, a, true, -1}
#define R(k, l, n, rnd, from, rep) {k, l, n, false, rnd, false, rep, from}

const bench_pattern_t bench_patterns[BENCH_PATTERNS] = {
    W("seq_w_512", "seq write 512 B", 1, false, false),
    R("seq_r_512", "seq read 512 B", 1, false, 0, true),
    W("seq_w_4k", "seq write 4 KB", 8, false, false),
    R("seq_r_4k", "seq read 4 KB", 8, false, 2, true),
    W("seq_w_4k_a23", "seq write 4 KB +ACMD23", 8, false, true),
    R("seq_r_4k_a23", "seq read 4 KB (verify)", 8, false, 4, false),
    W("seq_w_32k", "seq write 32 KB", 64, false, false),
    R("seq_r_32k", "seq read 32 KB", 64, false, 6, true),
    W("seq_w_32k_a23", "seq write 32 KB +ACMD23", 64, false, true),
    R("seq_r_32k_a23", "seq read 32 KB (verify)", 64, false, 8, false),
    W("seq_w_1m", "seq write 1 MB", 2048, false, false),
    R("seq_r_1m", "seq read 1 MB", 2048, false, 10, true),
    W("seq_w_1m_a23", "seq write 1 MB +ACMD23", 2048, false, true),
    R("seq_r_1m_a23", "seq read 1 MB (verify)", 2048, false, 12, false),
    W("rnd_w_4k", "rand write 4 KB", 8, true, false),
    R("rnd_r_4k", "rand read 4 KB", 8, true, 14, true),
    W("rnd_w_4k_a23", "rand write 4 KB +ACMD23", 8, true, true),
    R("rnd_r_4k_a23", "rand read 4 KB (verify)", 8, true, 16, false),
};

static uint32_t pattern_seed(const bench_t *b, unsigned i) {
    return b->seed ^ (uint32_t)((i + 1) * 0x9e3779b1u);
}

static uint32_t plan(const bench_t *b, const bench_pattern_t *p) {
    uint64_t n = b->region_len / p->cmd_sectors;
    return n > BENCH_MAX_CMDS ? BENCH_MAX_CMDS : (uint32_t)n;
}

uint64_t bench_total(bench_t *b) {
    uint64_t total = 0;
    for (unsigned i = 0; i < BENCH_PATTERNS; i++) {
        b->res[i].ncmds = plan(b, &bench_patterns[i]);
        total += (uint64_t)b->res[i].ncmds * bench_patterns[i].cmd_sectors;
    }
    return total;
}

bool bench_region(bench_t *b, uint64_t want, uint64_t a_first, uint64_t a_n, uint64_t raw_first,
                  uint64_t raw_n) {
    uint64_t al = b->align > 1 ? b->align : 1;
    b->erase_len = 0;
    if (!want)
        return false;
    if (a_n >= al && a_n > 0) {
        uint64_t len = want < a_n ? want : a_n;
        uint64_t cover = (len + al - 1) / al * al;
        b->region_first = a_first;
        b->region_len = len;
        b->erase_len = b->erase && cover <= a_n ? cover : 0;
        return true;
    }
    if (raw_n >= TRIM_BLOCK / BENCH_SECTOR) {
        uint64_t len = (want < raw_n ? want : raw_n) / 8 * 8;
        if (!len)
            return false;
        b->region_first = raw_first;
        b->region_len = len;
        return true;
    }
    return false;
}

// --- the run -----------------------------------------------------------------------------------

static bool stopped(bench_t *b) {
    return b->stop && b->stop(b->ctx);
}

static void say(bench_t *b, const char *text) {
    if (b->line)
        b->line(b->ctx, text);
}

// Erases [first, first + len) of the volume in chunks (a multiple of the unit): true when every
// chunk was erased. A stop isn't looked at: this is also what cleans up after one. A chunk that
// fails is not tried again, and BENCH_GIVE_UP in a row end it; an ABORT ends it at once, nothing
// more sent (b->aborted).
static bool erase_span(bench_t *b, uint64_t first, uint64_t len) {
    uint64_t al = b->align > 1 ? b->align : 1, chunk = b->chunk / al * al;
    if (!chunk)
        chunk = al;
    bool ok = true;
    unsigned in_row = 0;
    for (uint64_t cur = first, end = first + len; cur < end;) {
        uint64_t c = end - cur < chunk ? end - cur : chunk;
        if (b->beat)
            b->beat(b->ctx);
        trim_erase_t e = b->erase ? b->erase(b->ctx, cur, (uint32_t)c) : TRIM_ERASE_FAILED;
        if (e == TRIM_ERASE_ABORT) {
            b->aborted = true;
            return false;
        }
        if (e == TRIM_ERASE_OK) {
            in_row = 0;
        } else {
            ok = false;
            if (++in_row >= BENCH_GIVE_UP)
                return false;
        }
        cur += c;
    }
    return ok;
}

static uint32_t rng_step(uint32_t *s) {
    *s = step(*s);
    return *s;
}

// Latency of one command, as the caller's clock says.
static uint64_t since(bench_t *b, uint64_t t0) {
    return b->now_us(b->ctx) - t0;
}

// One pattern. Returns false when the run must end: a stop, or the card gave up.
static bool run_pattern(bench_t *b, unsigned idx) {
    const bench_pattern_t *p = &bench_patterns[idx];
    bench_res_t *r = &b->res[idx];
    uint32_t n = r->ncmds;
    if (!n) {
        r->state = BENCH_SKIPPED;
        return true;
    }
    bench_hist_clear(&b->hist);
    uint32_t seed = pattern_seed(b, p->write ? idx : (unsigned)p->src);
    uint32_t call_n = p->cmd_sectors < BENCH_CALL_SECTORS ? p->cmd_sectors : BENCH_CALL_SECTORS;
    uint32_t calls = p->cmd_sectors / call_n;
    uint64_t slots = b->region_len / 8;
    uint32_t rng = mix(b->seed ^ 0x52414e44u) | 1;
    if (b->pre_erase)
        b->pre_erase(b->ctx, p->write && p->a23 ? (p->random ? 8u : n * (uint32_t)p->cmd_sectors)
                                                : 0u);
    uint64_t total = 0;
    unsigned in_row = 0;
    bool go = true;
    r->state = BENCH_DONE;
    for (uint32_t i = 0; i < n; i++) {
        if (stopped(b)) {
            r->state = BENCH_STOPPED;
            b->result = BENCH_RUN_STOPPED;
            b->pattern_at = idx;
            b->cmd_at = i;
            go = false;
            break;
        }
        uint64_t first = b->region_first +
                         (p->random ? (uint64_t)rng_step(&rng) % slots * 8
                                    : (uint64_t)i * p->cmd_sectors);
        uint64_t us = 0;
        bool ok = true, cut = false;
        for (uint32_t c = 0; c < calls && ok; c++) {
            if (c && stopped(b)) {              // a 1 MB command: between its calls too
                cut = true;
                break;
            }
            uint64_t lba = first + b->card_offset + (uint64_t)c * call_n;
            if (p->write)
                bench_fill(b->buf, lba, call_n, seed);
            if (b->beat)
                b->beat(b->ctx);
            uint64_t t0 = b->now_us(b->ctx);
            bool done = p->write ? b->write(b->ctx, lba, call_n, b->buf)
                                 : b->read(b->ctx, lba, call_n, b->buf);
            us += since(b, t0);
            if (!done) {
                ok = false;
                break;
            }
            if (p->write) {
                uint64_t hi = lba + call_n - b->region_first - b->card_offset;
                if (hi > b->written_hi)
                    b->written_hi = hi;
            } else {
                uint64_t bad_at = 0;
                uint32_t bad = bench_check(b->buf, lba, call_n, seed, &bad_at);
                if (bad) {
                    if (!r->bad_sectors)
                        r->first_bad = bad_at;
                    r->bad_sectors += bad;
                    b->bad_total += bad;
                }
            }
        }
        if (cut) {
            r->state = BENCH_STOPPED;
            b->result = BENCH_RUN_STOPPED;
            b->pattern_at = idx;
            b->cmd_at = i;
            go = false;
            break;
        }
        // A random write is a command with its end: the card is given the time to finish the
        // block before the next place, as the driver would make it wait at the next command.
        if (ok && p->write && p->random && b->sync) {
            uint64_t t0 = b->now_us(b->ctx);
            ok = b->sync(b->ctx);
            us += since(b, t0);
        }
        if (ok) {
            in_row = 0;
            bench_hist_add(&b->hist, us);
            total += us;
        } else {
            r->failed++;
            if (++in_row >= BENCH_GIVE_UP) {
                r->state = BENCH_FAILED;
                b->result = BENCH_RUN_FAILED;
                b->pattern_at = idx;
                b->cmd_at = i;
                go = false;
                break;
            }
        }
        b->done += p->cmd_sectors;
        if (b->progress)
            b->progress(b->ctx, b->done);
    }
    // The open multi-block write ends here, and the card's time to finish it is the pattern's.
    if (p->write && b->sync) {
        uint64_t t0 = b->now_us(b->ctx);
        bool synced = b->sync(b->ctx);
        total += since(b, t0);
        if (!synced && go) {
            r->state = BENCH_FAILED;
            b->result = BENCH_RUN_FAILED;
            b->pattern_at = idx;
            b->cmd_at = n;
            go = false;
        }
    }
    if (b->pre_erase)
        b->pre_erase(b->ctx, 0);
    r->cmds = b->hist.n;
    r->us = total;
    r->p50 = bench_hist_pct(&b->hist, 500);
    r->p99 = bench_hist_pct(&b->hist, 990);
    r->p999 = bench_hist_pct(&b->hist, 999);
    r->max = b->hist.max_us;
    if (p->report && r->cmds && b->line) {
        char row[160];
        bench_row(b, idx, row, sizeof row);
        say(b, row);
    }
    return go;
}

bench_run_t bench_run(bench_t *b) {
    memset(b->res, 0, sizeof b->res);
    b->result = BENCH_RUN_OK;
    b->erased_first = b->erase_failed = b->aborted = false;
    b->erase_us = b->cleanup_us = 0;
    b->cleaned = BENCH_CLEAN_NONE;
    b->written_hi = 0;
    b->bad_total = 0;
    b->pattern_at = b->cmd_at = 0;
    b->done = 0;
    bench_total(b);
    bool go = true;
    if (b->erase_first && b->erase_len) {
        uint64_t t0 = b->now_us(b->ctx);
        b->erased_first = true;
        b->erase_failed = !erase_span(b, b->region_first, b->erase_len);
        b->erase_us = since(b, t0);
        if (b->aborted) {
            b->result = BENCH_RUN_FAILED;
            go = false;
        }
    }
    for (unsigned i = 0; i < BENCH_PATTERNS && go; i++)
        go = run_pattern(b, i);
    // Whatever happened: what was written is erased, so the card's controller doesn't keep it
    // as data in use. Nothing is sent to a card that never finished an erase.
    if (b->pre_erase)
        b->pre_erase(b->ctx, 0);
    if (!b->written_hi) {
        b->cleaned = BENCH_CLEAN_NONE;
    } else if (b->aborted) {
        b->cleaned = BENCH_CLEAN_FAILED;
    } else if (!b->erase_len || !b->erase) {
        b->cleaned = BENCH_CLEAN_SKIPPED;
    } else {
        uint64_t al = b->align > 1 ? b->align : 1;
        uint64_t len = (b->written_hi + al - 1) / al * al;
        if (len > b->erase_len)
            len = b->erase_len;
        uint64_t t0 = b->now_us(b->ctx);
        b->cleaned = erase_span(b, b->region_first, len) ? BENCH_CLEAN_OK : BENCH_CLEAN_FAILED;
        b->cleanup_us = since(b, t0);
        if (b->aborted)
            b->result = BENCH_RUN_FAILED;
    }
    return b->result;
}

// --- the results -------------------------------------------------------------------------------

static void fmt_us(char *out, size_t cap, uint32_t us) {
    if (us < 1000)
        snprintf(out, cap, "%uus", (unsigned)us);
    else if (us < 100000)
        snprintf(out, cap, "%u.%ums", (unsigned)(us / 1000), (unsigned)(us % 1000 / 100));
    else if (us < 1000000)
        snprintf(out, cap, "%ums", (unsigned)(us / 1000));
    else if (us < 100000000)
        snprintf(out, cap, "%u.%us", (unsigned)(us / 1000000), (unsigned)(us % 1000000 / 100000));
    else
        snprintf(out, cap, "%us", (unsigned)(us / 1000000));
}

// Hundredths of a MB (1048576 bytes) a second.
static uint64_t mbps100(uint64_t bytes, uint64_t us) {
    return us ? bytes * 100000000ull / (us * 1048576ull) : 0;
}

static uint64_t iops(uint32_t cmds, uint64_t us) {
    return us ? (uint64_t)cmds * 1000000ull / us : 0;
}

static uint64_t bytes_of(unsigned i, const bench_res_t *r) {
    return (uint64_t)r->cmds * bench_patterns[i].cmd_sectors * BENCH_SECTOR;
}

void bench_row(const bench_t *b, unsigned i, char *out, size_t cap) {
    const bench_res_t *r = &b->res[i];
    char p50[16], p99[16], p999[16], mx[16], note[64] = "";
    fmt_us(p50, sizeof p50, r->p50);
    fmt_us(p99, sizeof p99, r->p99);
    fmt_us(p999, sizeof p999, r->p999);
    fmt_us(mx, sizeof mx, r->max);
    size_t at = 0;
    if (r->state == BENCH_STOPPED)
        at += (size_t)snprintf(note + at, sizeof note - at, " (stopped)");
    if (r->state == BENCH_FAILED)
        at += (size_t)snprintf(note + at, sizeof note - at, " (the card failed)");
    if (r->failed && at < sizeof note)
        at += (size_t)snprintf(note + at, sizeof note - at, " [%u failed]", (unsigned)r->failed);
    if (r->bad_sectors && at < sizeof note)
        snprintf(note + at, sizeof note - at, " [%u sectors read back wrong]",
                 (unsigned)r->bad_sectors);
    uint64_t mb = mbps100(bytes_of(i, r), r->us);
    snprintf(out, cap, "%-24s %5ux %4u.%02u MB/s %6u IOPS  p50 %s  p99 %s  p99.9 %s  max %s%s",
             bench_patterns[i].label, (unsigned)r->cmds, (unsigned)(mb / 100), (unsigned)(mb % 100),
             (unsigned)iops(r->cmds, r->us), p50, p99, p999, mx, note);
}

typedef struct {
    void (*emit)(void *arg, const char *piece, bool first, bool last);
    void *arg;
    bool first, have;
    char hold[BENCH_PIECE_BUF];
} sink_t;

// Every piece but the last is passed on when the next arrives, so the last can lose its space.
static void sink_put(sink_t *s, const char *piece) {
    if (s->have) {
        s->emit(s->arg, s->hold, s->first, false);
        s->first = false;
    }
    snprintf(s->hold, sizeof s->hold, "%s", piece);
    s->have = true;
}

static void sink_end(sink_t *s) {
    if (!s->have)
        return;
    size_t n = strlen(s->hold);
    if (n && s->hold[n - 1] == ' ')
        s->hold[n - 1] = '\0';
    s->emit(s->arg, s->hold, s->first, true);
    s->have = false;
}

static const char *clean_word(bench_clean_t c) {
    switch (c) {
    case BENCH_CLEAN_OK:
        return "ok";
    case BENCH_CLEAN_FAILED:
        return "failed";
    case BENCH_CLEAN_SKIPPED:
        return "skipped";
    default:
        return "none";
    }
}

void bench_summary(const bench_t *b, void (*emit)(void *arg, const char *piece, bool first,
                                                  bool last), void *arg) {
    sink_t s = { .emit = emit, .arg = arg, .first = true };
    char piece[BENCH_PIECE_BUF], id[CARDID_FIELDS_MAX];
    cardid_fields(b->cid, id, sizeof id);
    snprintf(piece, sizeof piece, "sd bench: v=1 %s ", id);
    sink_put(&s, piece);
    snprintf(piece, sizeof piece, "size_mb=%llu bus=spi khz=%u fw=%.24s enc=%s mode=%s "
             "region_mb=%llu ", (unsigned long long)(b->card_sectors / 2048), (unsigned)b->khz,
             b->fw ? b->fw : "unknown", b->encrypted ? "encrypted" : "plain",
             b->whole ? "whole" : "free", (unsigned long long)(b->region_len / 2048));
    sink_put(&s, piece);
    const char *run = b->result == BENCH_RUN_OK ? (b->slowed ? "slowed" : "ok")
                    : b->result == BENCH_RUN_STOPPED ? "stopped" : "failed";
    uint64_t region_at = b->region_first + b->card_offset;
    snprintf(piece, sizeof piece, "region_at=%llu erase=%u erase_ms=%llu cleanup=%s bad=%u run=%s ",
             (unsigned long long)region_at, b->erased_first ? 1u : 0u,
             (unsigned long long)(b->erase_us / 1000), clean_word(b->cleaned),
             (unsigned)b->bad_total, run);
    sink_put(&s, piece);
    for (unsigned i = 0; i < BENCH_PATTERNS; i++) {
        const bench_pattern_t *p = &bench_patterns[i];
        const bench_res_t *r = &b->res[i];
        if (!p->report)
            continue;
        if (r->state == BENCH_PENDING) {
            snprintf(piece, sizeof piece, "%s=notrun ", p->key);
        } else if (r->state == BENCH_SKIPPED) {
            snprintf(piece, sizeof piece, "%s=skipped ", p->key);
        } else {
            uint64_t mb = mbps100(bytes_of(i, r), r->us);
            snprintf(piece, sizeof piece, "%s_mbps=%u.%02u %s_iops=%u ", p->key,
                     (unsigned)(mb / 100), (unsigned)(mb % 100), p->key,
                     (unsigned)iops(r->cmds, r->us));
            sink_put(&s, piece);
            snprintf(piece, sizeof piece, "%s_p50=%u %s_p99=%u %s_p999=%u %s_max=%u ", p->key,
                     (unsigned)r->p50, p->key, (unsigned)r->p99, p->key, (unsigned)r->p999, p->key,
                     (unsigned)r->max);
        }
        sink_put(&s, piece);
        if (r->state == BENCH_STOPPED || r->state == BENCH_FAILED || r->failed || r->bad_sectors) {
            snprintf(piece, sizeof piece, "%s_state=%s %s_failed=%u %s_bad=%u ", p->key,
                     r->state == BENCH_STOPPED ? "stopped" : r->state == BENCH_FAILED ? "failed"
                                                                                       : "ok",
                     p->key, (unsigned)r->failed, p->key, (unsigned)r->bad_sectors);
            sink_put(&s, piece);
        }
    }
    sink_end(&s);
}

// --- the card's offset -------------------------------------------------------------------------

bool bench_offset_ok(bool encrypted, uint32_t card_offset, bool info_ok, uint32_t info_offset,
                     char *why, size_t why_len) {
    if (encrypted != (card_offset != 0)) {
        snprintf(why, why_len, "the card's volume offset (%lu) doesn't fit its being %s",
                 (unsigned long)card_offset, encrypted ? "encrypted" : "plain");
        return false;
    }
    if (info_ok && info_offset != card_offset) {
        snprintf(why, why_len, "the card's volume offset is %lu, its erase info says %lu",
                 (unsigned long)card_offset, (unsigned long)info_offset);
        return false;
    }
    return true;
}

// --- the bound ---------------------------------------------------------------------------------

void bench_bound_clear(bench_bound_t *bd) {
    memset(bd, 0, sizeof *bd);
}

void bench_bound_set(bench_bound_t *bd, const bench_t *b) {
    bd->write_lo = b->region_first + b->card_offset;
    bd->write_hi = bd->write_lo + b->region_len;
    bd->erase_lo = b->region_first;
    bd->erase_hi = b->region_first + b->erase_len;
}

static bool inside(bench_bound_t *bd, uint64_t lo, uint64_t hi, uint64_t lba, uint32_t n) {
    if (n && lba >= lo && lba <= hi && n <= hi - lba)
        return true;
    bd->violated = true;
    return false;
}

bool bench_bound_write(bench_bound_t *bd, uint64_t lba, uint32_t n) {
    return inside(bd, bd->write_lo, bd->write_hi, lba, n);
}

bool bench_bound_erase(bench_bound_t *bd, uint64_t lba, uint32_t n) {
    return inside(bd, bd->erase_lo, bd->erase_hi, lba, n);
}

// --- whole -------------------------------------------------------------------------------------

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t le64(const uint8_t *p) {
    return (uint64_t)le32(p) | (uint64_t)le32(p + 4) << 32;
}

// The encrypted card's header begins with these 16 bytes (sdcrypt.c's magic).
static const uint8_t crypt_magic[16] = "SOS-CRYPT-CARD\0";

#define WHOLE_BACKUP 4096u              // sdcrypt.h SDCRYPT_BACKUP: the header's copy
#define WHOLE_PARTS 16

typedef struct {
    uint64_t start, len;                // sectors
    const char *name;                   // what the type says it is
    uint8_t mbr_type;                   // 0: from the GPT
} whole_part_t;

static const struct { uint8_t type; const char *name; } mbr_types[] = {
    {0x01, "FAT12"}, {0x04, "FAT16"}, {0x06, "FAT16"}, {0x0B, "FAT32"}, {0x0C, "FAT32"},
    {0x0E, "FAT16"}, {0x07, "exFAT or NTFS"}, {0x83, "Linux"}, {0x82, "Linux swap"},
    {0x05, "extended"}, {0x0F, "extended"}, {0x85, "extended"}, {0xEE, "GPT protective"}, {0xEF, "EFI system"},
    {0xAF, "HFS+"}, {0xA5, "BSD"}, {0xDA, "non-file-system data"},
};

static const char *mbr_type_name(uint8_t t) {
    for (unsigned i = 0; i < sizeof mbr_types / sizeof mbr_types[0]; i++)
        if (mbr_types[i].type == t)
            return mbr_types[i].name;
    return "unknown";
}

// GPT partition type GUIDs as they are on disk (the first three fields little endian).
static const struct { uint8_t guid[16]; const char *name; } gpt_types[] = {
    {{0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44, 0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99,
      0xC7}, "FAT, exFAT or NTFS"},
    {{0xAF, 0x3D, 0xC6, 0x0F, 0x83, 0x84, 0x72, 0x47, 0x8E, 0x79, 0x3D, 0x69, 0xD8, 0x47, 0x7D,
      0xE4}, "Linux"},
    {{0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11, 0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9,
      0x3B}, "EFI system"},
};

static const char *gpt_type_name(const uint8_t *guid) {
    for (unsigned i = 0; i < sizeof gpt_types / sizeof gpt_types[0]; i++)
        if (!memcmp(gpt_types[i].guid, guid, 16))
            return gpt_types[i].name;
    return "other type";
}

static void size_text(char *out, size_t n, uint64_t sectors) {
    uint64_t mb = sectors / 2048;
    if (mb >= 10240)
        snprintf(out, n, "%llu GB", (unsigned long long)(mb / 1024));
    else
        snprintf(out, n, "%llu MB", (unsigned long long)mb);
}

static void found(bench_whole_t *w, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void found(bench_whole_t *w, const char *fmt, ...) {
    if (w->nfound >= BENCH_FOUND_LINES)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(w->found[w->nfound++], BENCH_FOUND_LEN, fmt, ap);
    va_end(ap);
}

typedef enum { SB_NONE, SB_OK, SB_ODD } sb_t;

// The superblock of an ext4 volume that would start at `start`: its magic 1024 bytes in, 56 into
// it. SB_ODD: the magic is there but a count is 0, the block size is not one, or the file system
// is marked with errors: a damaged volume is still somebody's.
static sb_t superblock_at(const uint8_t *sb) {
    if (sb[56] != 0x53 || sb[57] != 0xEF)
        return SB_NONE;
    if (!le32(sb) || !le32(sb + 4) || le32(sb + 24) > 6 || (sb[58] & 2))
        return SB_ODD;
    return SB_OK;
}

static bool refuse(bench_whole_t *w, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static bool refuse(bench_whole_t *w, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(w->why, sizeof w->why, fmt, ap);
    va_end(ap);
    w->refuse = true;
    return true;
}

// Whether there is an ext4 volume, damaged or not, at `start`; then, or when its superblock can't
// be read, false with *ok saying what bench_whole_look() returns. `scratch`: a sector.
static bool no_ext4_at(bool (*read)(void *ctx, uint64_t lba, uint32_t n, uint8_t *buf), void *ctx,
                       uint64_t start, uint8_t *scratch, bench_whole_t *w, bool *ok) {
    if (!read(ctx, start + 2, 1, scratch)) {
        snprintf(w->why, sizeof w->why, "sector %llu can't be read",
                 (unsigned long long)start + 2u);
        *ok = false;
        return false;
    }
    sb_t sb = superblock_at(scratch);
    if (sb == SB_NONE)
        return true;
    *ok = refuse(w, "the card holds an ext4 volume%s (at sector %llu): 'whole' is for "
                    "a card with no volume on it (use the card's free blocks)",
                 sb == SB_ODD ? " whose superblock looks damaged" : "",
                 (unsigned long long)start);
    return false;
}

// The logical partitions of an extended one: a chain of tables (EBRs), each naming its partition
// from itself and the next table from the extended partition's start. More links than this is a
// loop or nothing a tool wrote.
#define WHOLE_LINKS 64

bool bench_whole_look(bool (*read)(void *ctx, uint64_t lba, uint32_t n, uint8_t *buf), void *ctx,
                      uint64_t card_sectors, uint32_t card_offset, uint8_t *buf,
                      bench_whole_t *w) {
    memset(w, 0, sizeof *w);
    if (card_offset)
        return refuse(w, "the card is encrypted: 'whole' is for a card with no volume on it "
                         "(use the card's free blocks)");
    uint8_t *s0 = buf, *scratch = buf + BENCH_SECTOR, *ents = buf + 2 * BENCH_SECTOR;
    // Sector 0 stays in s0; the rest is read through scratch (a sector) and ents (up to 32).
    if (card_sectors > WHOLE_BACKUP) {
        if (!read(ctx, WHOLE_BACKUP, 1, scratch)) {
            snprintf(w->why, sizeof w->why, "sector %u can't be read", WHOLE_BACKUP);
            return false;
        }
        if (!memcmp(scratch, crypt_magic, sizeof crypt_magic))
            return refuse(w, "the card holds an encryption header (its backup, at sector %u): "
                             "'whole' would destroy the key to what it protects", WHOLE_BACKUP);
    }
    if (!read(ctx, 0, 1, s0)) {
        snprintf(w->why, sizeof w->why, "the card's first sector can't be read");
        return false;
    }
    if (!memcmp(s0, crypt_magic, sizeof crypt_magic))
        return refuse(w, "the card holds an encryption header (at sector 0): 'whole' would "
                         "destroy the key to what it protects");

    whole_part_t part[WHOLE_PARTS];
    unsigned np = 0, more = 0;
    uint64_t starts[WHOLE_PARTS + 1];
    unsigned ns = 0;
    starts[ns++] = 0;                           // a volume on the whole card
    const char *table = NULL;
    bool mbr = s0[510] == 0x55 && s0[511] == 0xAA;
    if (mbr && !memcmp(s0 + 3, "EXFAT   ", 8))
        table = "an exFAT volume starts at sector 0 (no partition table)";
    else if (mbr && !memcmp(s0 + 3, "NTFS    ", 8))
        table = "an NTFS volume starts at sector 0 (no partition table)";
    else if (mbr && !memcmp(s0 + 82, "FAT32", 5))
        table = "a FAT32 volume starts at sector 0 (no partition table)";
    else if (mbr && (s0[0] == 0xEB || s0[0] == 0xE9) && !memcmp(s0 + 54, "FAT", 3))
        table = "a FAT volume starts at sector 0 (no partition table)";
    else if (mbr) {
        bool protective = false;
        for (unsigned e = 0; e < 4; e++) {
            const uint8_t *ent = s0 + 446 + 16 * e;
            if (ent[4] == 0xEE)
                protective = true;
            if (!ent[4] || ent[4] == 0xEE)
                continue;
            part[np++] = (whole_part_t){le32(ent + 8), le32(ent + 12), mbr_type_name(ent[4]),
                                        ent[4]};
        }
        table = np ? "an MBR partition table"
                : protective ? "a protective MBR (the card has a GPT)"
                             : "an MBR with no partitions in it";
    }
    bool ok;
    unsigned primaries = np;
    for (unsigned i = 0; i < primaries; i++) {
        uint8_t t = part[i].mbr_type;
        if (t != 0x05 && t != 0x0F && t != 0x85)
            continue;
        uint64_t base = part[i].start, at = base;
        for (unsigned link = 0; link < WHOLE_LINKS && at && at < card_sectors; link++) {
            if (!read(ctx, at, 1, scratch)) {
                snprintf(w->why, sizeof w->why, "sector %llu can't be read",
                         (unsigned long long)at);
                return false;
            }
            if (scratch[510] != 0x55 || scratch[511] != 0xAA)
                break;
            const uint8_t *log = scratch + 446, *link_ent = scratch + 462;
            uint8_t type = log[4], next_type = link_ent[4];
            uint64_t start = at + le32(log + 8), len = le32(log + 12);
            uint64_t rel = le32(link_ent + 8);
            at = rel && (next_type == 0x05 || next_type == 0x0F || next_type == 0x85) ? base + rel : 0;
            if (!type || !len)
                continue;
            if (start + 3 < card_sectors && !no_ext4_at(read, ctx, start, scratch, w, &ok))
                return ok;
            if (np == WHOLE_PARTS)
                more++;
            else
                part[np++] = (whole_part_t){start, len, mbr_type_name(type), type};
        }
    }
    // A GPT: its header is in sector 1 (a protective MBR in sector 0 points at it).
    bool gpt = false;
    if (card_sectors > 34) {
        if (!read(ctx, 1, 1, scratch)) {
            snprintf(w->why, sizeof w->why, "sector 1 can't be read");
            return false;
        }
        if (!memcmp(scratch, "EFI PART", 8)) {
            gpt = true;
            uint64_t at = le64(scratch + 72);
            uint32_t cnt = le32(scratch + 80), esz = le32(scratch + 84);
            if (esz == 128 && cnt && cnt <= 128 && at >= 2 && at + 32 <= card_sectors) {
                uint32_t sectors = (cnt * esz + BENCH_SECTOR - 1) / BENCH_SECTOR;
                if (!read(ctx, at, sectors, ents)) {
                    snprintf(w->why, sizeof w->why, "sector %llu can't be read",
                             (unsigned long long)at);
                    return false;
                }
                for (uint32_t e = 0; e < cnt; e++) {
                    const uint8_t *ent = ents + (size_t)e * esz;
                    static const uint8_t zero[16];
                    if (!memcmp(ent, zero, 16))
                        continue;
                    uint64_t first = le64(ent + 32), last = le64(ent + 40);
                    // Every entry is looked at, listed or not.
                    if (last >= first && first < card_sectors && first + 3 < card_sectors &&
                        !no_ext4_at(read, ctx, first, scratch, w, &ok))
                        return ok;
                    if (np == WHOLE_PARTS) {
                        more++;
                        continue;
                    }
                    part[np++] = (whole_part_t){first, last >= first ? last - first + 1 : 0,
                                                gpt_type_name(ent), 0};
                }
            }
        }
    }
    for (unsigned i = 0; i < np; i++)
        if (part[i].len && part[i].start + 3 < card_sectors && ns < WHOLE_PARTS + 1)
            starts[ns++] = part[i].start;
    // An ext4 volume, damaged or not, is not overwritten.
    for (unsigned i = 0; i < ns; i++)
        if (!no_ext4_at(read, ctx, starts[i], scratch, w, &ok))
            return ok;
    // What is there, for the person to read.
    if (table)
        found(w, "sector 0: %s", table);
    if (gpt)
        found(w, "sector 1: a GPT partition table");
    unsigned shown = np < BENCH_FOUND_LINES - 3 ? np : BENCH_FOUND_LINES - 3;
    for (unsigned i = 0; i < shown; i++) {
        char size[24];
        size_text(size, sizeof size, part[i].len);
        if (part[i].mbr_type)
            found(w, "partition %u: type 0x%02X (%s), %s, from sector %llu", i + 1,
                  part[i].mbr_type, part[i].name, size, (unsigned long long)part[i].start);
        else
            found(w, "partition %u: %s, %s, from sector %llu", i + 1, part[i].name, size,
                  (unsigned long long)part[i].start);
    }
    if (more + np - shown)
        found(w, "and %u more partitions", more + np - shown);
    if (!w->nfound)
        found(w, "sectors 0 and 1: nothing recognisable (no partition table, no file system)");
    return true;
}
