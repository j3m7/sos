// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sd bench`'s patterns, timing, verifying and results (bench.h).

#include "files/bench.h"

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
    const char *run = b->result == BENCH_RUN_OK ? "ok"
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

// --- whole -------------------------------------------------------------------------------------

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

bool bench_whole_ok(bool (*read)(void *ctx, uint64_t lba, uint32_t n, uint8_t *buf), void *ctx,
                    uint64_t volume_sectors, uint32_t card_offset, uint8_t *buf, char *why,
                    size_t why_len) {
    if (card_offset) {
        snprintf(why, why_len, "the card is encrypted: 'whole' is for a card with no volume on "
                               "it (use the card's free blocks)");
        return false;
    }
    if (!read(ctx, 0, 1, buf)) {
        snprintf(why, why_len, "the card's first sector can't be read");
        return false;
    }
    uint64_t start[5];
    unsigned n = 0;
    start[n++] = 0;                             // an ext4 volume on the whole card
    if (buf[510] == 0x55 && buf[511] == 0xAA) {
        for (unsigned e = 0; e < 4; e++) {
            const uint8_t *ent = buf + 446 + 16 * e;
            uint64_t s = le32(ent + 8);
            if (ent[4] && s && s + 3 < volume_sectors)
                start[n++] = s;
        }
    }
    for (unsigned i = 0; i < n; i++) {
        // The superblock is 1024 bytes in; its magic, 0xEF53, 56 bytes into it.
        uint64_t sb = start[i] + 2;
        if (!read(ctx, sb, 1, buf)) {
            snprintf(why, why_len, "sector %llu can't be read", (unsigned long long)sb);
            return false;
        }
        if (buf[56] == 0x53 && buf[57] == 0xEF) {
            snprintf(why, why_len, "the card holds an ext4 volume (at sector %llu): 'whole' is for "
                                   "a card with no volume on it (use the card's free blocks)",
                     (unsigned long long)start[i]);
            return false;
        }
    }
    return true;
}
