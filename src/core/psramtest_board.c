// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `psram`: the phase 0 measurements of docs/design/psram.md §8 (core/psramtest_board.h). The pure
// half (patterns, the writer check, statistics) is core/psramtest.c.
//
// The PSRAM is set up by the SDK's hardware_psram at boot, and the PSRAM pool over it
// (core/psheap_board.c). The tool takes one 7 MB block from the pool, its area, and uses fixed
// regions of it, by offset:
//
//   0       - 2 MB    M1: the copies (source 0-1 MB, destination 1-2 MB) and the random reads
//   0       - 7 MB    M1: the pattern check over all of it, first
//   2 MB    + 64 KB   M3: the canary, checked after every flash operation
//   2 MB+64 KB +32 KB M3: case (b)'s dirty block
//   3 MB    + 64 KB   M3: case (c)'s region, core 1's writer
//   4 MB    + 1 MB    core 1's stream and chase region (M2, M4, `psram load`)
//   5 MB    + 64 KB   the chase ring's scratch
//   6 MB    + 32 KB   M2's buffer when it's in PSRAM

#include "core/psramtest_board.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hardware/clocks.h"
#include "hardware/flash.h"
#include "hardware/psram.h"
#include "hardware/structs/qmi.h"
#include "hardware/sync.h"
#include "hardware/xip_cache.h"
#include "pico/flash.h"
#include "pico/stdlib.h"

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/sha256.h>

#include "core/core1.h"
#include "core/flashop.h"
#include "core/heaptag.h"
#include "core/history.h"
#include "core/psramtest.h"
#include "core/settings.h"
#include "core/wdog.h"
#if SOS_HAVE_FILES
#include "core/cardpaths.h"
#include "files/files.h"
#include "files/sdcard.h"
#include "files/sdstat.h"
#include "fs/fs.h"
#endif

// The tool's area: one block of R_NEEDED bytes from the PSRAM pool (core/psheap.h), held while
// a test or a load runs. Its regions are at fixed offsets in it; the uncached mirror of an
// address is 64 MB above it (0x11... cached, 0x15... uncached).
static uintptr_t area;
#define PS_CACHED   area
#define PS_UNCACHED (area + 0x04000000u)
#define KB          1024u
#define MB          (1024u * 1024u)

#define R_COPY_SRC  0u
#define R_COPY_DST  (1 * MB)
#define R_CANARY    (2 * MB)
#define R_CANARY_N  (64 * KB / 4)
#define R_DIRTY     (2 * MB + 64 * KB)
#define R_DIRTY_N   (32 * KB / 4)          // twice the XIP cache: most lines left dirty
#define R_WRITER    (3 * MB)
#define R_WRITER_N  (64 * KB / 4)
#define R_LOAD      (4 * MB)
#define R_LOAD_N    (1 * MB / 4)
#define R_SCRATCH   (5 * MB)
#define R_M2BUF     (6 * MB)
#define R_NEEDED    (7 * MB)               // the highest region's end, rounded up: the area

#define SRAM_BUF    (32 * KB)              // the SRAM side of the copies, M2's SRAM buffer
#define C1_STACK    (4 * KB)               // the most the tool's core 1 task uses
#define CHASE_STRIDE 16u                   // words between chase nodes: 64 bytes, 8 cache lines
#define CHASE_NODES (R_LOAD_N / CHASE_STRIDE)  // 16384: a power of two (the chase masks with it)
_Static_assert((CHASE_NODES & (CHASE_NODES - 1)) == 0, "the chase masks node indices");
#define LOCKOUT_MS  1000                   // as flashop.c
#define STEP_ROOM   1024                   // terminal room a step's lines need

static volatile uint32_t *ps(uint32_t off) {
    return (volatile uint32_t *)(PS_CACHED + off);
}

// The same place, for what takes a plain pointer (memcpy, fs_write, the chase's scratch).
static void *ps_mem(uint32_t off) {
    return (void *)(PS_CACHED + off);
}

// A word view of a byte buffer the tool allocated or placed (4-aligned: heap blocks are 8-aligned,
// the PSRAM regions at fixed offsets).
static volatile uint32_t *words(void *p) {
    return (volatile uint32_t *)(uintptr_t)p;
}

// --- core 1 ---------------------------------------------------------------------------------------

typedef enum { C1_STOP, C1_STREAM, C1_CHASE, C1_WRITER } c1_mode_t;

static volatile c1_mode_t c1_req;          // what core 1 is asked to do
static volatile bool c1_stopped;           // core 1 has left its loop (C1_STOP seen)
static volatile uint32_t c1_done;          // the writer's finished passes
static volatile uint32_t c1_sink;          // keeps the loops' reads
static c1_mode_t c1_mode = C1_STOP;        // what was started (core 0's view)
static bool ring_made;
static bool held;                          // core 1 runs the tool's task: `lua` refuses meanwhile
static bool running;                       // a test runs (it holds core 1 throughout)

static const char *mode_name(c1_mode_t m) {
    return m == C1_STREAM ? "stream" : m == C1_CHASE ? "chase" : m == C1_WRITER ? "writer" : "off";
}

// Take the area from the pool: NULL, or why not.
static const char *area_take(void) {
    if (area)
        return NULL;
    void *p = heap_alloc_in(HEAP_HEALTH, HEAP_BULK, R_NEEDED);
    if (p && heap_pool_of(p) != HEAP_POOL_PSRAM) {
        heap_release(HEAP_HEALTH, p);      // (SRAM can't have 7 MB; but not there, whatever)
        p = NULL;
    }
    if (!p)
        return "the PSRAM pool has no 7 MB block free";
    area = (uintptr_t)p;
    ring_made = false;                     // whatever was there isn't the tool's
    return NULL;
}

// Give it back once neither a test nor a load uses it.
static void area_drop_if_idle(void) {
    if (!area || running || c1_mode != C1_STOP)
        return;
    heap_release(HEAP_HEALTH, (void *)area);
    area = 0;
}

// The tool's task on core 1 (a task of the runner, core/core1.h): each mode core 0 asks for in
// turn, until the runner's stop. Between modes it waits, so a test holds core 1 from its start to
// its end and no script starts between its steps. It allocates nothing and takes no lock, so it
// may be reset where it stands (resettable).
static void c1_entry(void *arg) {
    (void)arg;
    volatile uint32_t *load = ps(R_LOAD), *w = ps(R_WRITER);
    for (;;) {
        core1_pulse.waiting = CORE1_WAIT_CORE0;
        while (c1_req == C1_STOP && !core1_stop_asked())
            __wfe();
        core1_pulse.waiting = CORE1_WAIT_NONE;
        if (core1_stop_asked())
            return;
        c1_mode_t m = c1_req;
        uint32_t sink = 0;
        if (m == C1_STREAM) {
            // Read and write every word in turn, 1 MB round: a stream of misses and dirty lines.
            while (c1_req == C1_STREAM)
                for (uint32_t i = 0; i < R_LOAD_N && c1_req == C1_STREAM; i += 1024) {
                    for (uint32_t j = i; j < i + 1024; j++)
                        load[j] = load[j] + 1;
                    core1_pulse.beats++;
                }
        } else if (m == C1_CHASE) {
            // Masked: a ring something else overwrote can't send core 1 outside the region.
            uint32_t at = 0;
            while (c1_req == C1_CHASE) {
                for (int k = 0; k < 1024; k++)
                    at = load[(at & (CHASE_NODES - 1)) * CHASE_STRIDE];
                core1_pulse.beats++;
            }
            sink = at;
        } else if (m == C1_WRITER) {
            for (uint32_t v = 1; c1_req == C1_WRITER; v++) {
                uint32_t i = 0;
                while (i < R_WRITER_N && c1_req == C1_WRITER) {
                    uint32_t end = i + 256;
                    for (; i < end; i++)
                        w[i] = psramtest_word(v, i);
                    core1_pulse.beats++;
                }
                if (i < R_WRITER_N)
                    break;                 // stopped inside the pass: not published
                c1_done = v;
            }
        }
        c1_sink = sink;
        __dmb();
        c1_stopped = true;
        // Until core 0 asks something else: the stop, or already the next mode (load_stop()
        // returns once it sees c1_stopped, and a test may start the next mode before this).
        while (c1_req == m && !core1_stop_asked())
            __wfe();
    }
}

static const core1_kind_t test_kind = {
    .name = "psram test", .entry = c1_entry, .stack = C1_STACK, .resettable = true,
    .beat = "chunks",
};
static const core1_kind_t load_kind = {
    .name = "psram load", .entry = c1_entry, .stack = C1_STACK, .resettable = true,
    .beat = "chunks",
};
_Static_assert(C1_STACK <= CORE1_STACK, "the tool's task fits core 1's stack");

// Hold core 1 for the tool, as a test's or a load's task: NULL, or why not ("core 1 is running
// lua"). Core 1 waits in the task until a mode is asked of it.
static const char *hold_core1(const core1_kind_t *kind) {
    if (held)
        return NULL;
    c1_req = C1_STOP;
    const char *why = core1_start(kind, NULL);
    if (why)
        return why;
    held = true;
    return NULL;
}

// End the tool's task. One that doesn't return within 100 ms is reset where it stands: it holds
// nothing (core/core1.h, resettable).
static void release_core1(void) {
    if (!held)
        return;
    core1_stop();
    uint64_t until = time_us_64() + 100000;
    while (core1_running() && time_us_64() < until)
        tight_loop_contents();
    if (core1_running())
        core1_reset();
    core1_end();
    held = false;
}

static void load_stop(void);

// Start core 1 in `m`. NULL, or why not.
static const char *load_start(c1_mode_t m) {
    if (c1_mode != C1_STOP)
        return "core 1 is busy with another load";
    const char *why = hold_core1(running ? &test_kind : &load_kind);
    if (why)
        return why;
    if (m == C1_CHASE && !ring_made) {
        psramtest_chase_ring(ps(R_LOAD), CHASE_NODES, CHASE_STRIDE, ps_mem(R_SCRATCH),
                             0x5eed);
        ring_made = true;
    }
    if (m == C1_STREAM)
        ring_made = false;                 // the stream overwrites the ring
    c1_stopped = false;
    c1_done = 0;
    __dmb();
    c1_req = m;
    __sev();
    c1_mode = m;
    return NULL;
}

static void load_stop(void) {
    if (c1_mode == C1_STOP)
        return;
    c1_req = C1_STOP;
    __dmb();
    __sev();
    uint64_t until = time_us_64() + 100000;
    while (!c1_stopped && time_us_64() < until)
        tight_loop_contents();
    if (!c1_stopped)
        release_core1();                   // stuck in the mode: reset where it stands
    c1_mode = C1_STOP;
    if (!running)
        release_core1();
    area_drop_if_idle();
}

// --- a core 0 benchmark: SHA-256 of an SRAM buffer, code fetched from flash ------------------------

static wc_Sha256 sha;

static uint32_t sha_us(const uint8_t *buf, uint32_t len) {
    uint8_t out[WC_SHA256_DIGEST_SIZE];
    uint64_t t0 = time_us_64();
    if (wc_InitSha256(&sha) == 0) {
        wc_Sha256Update(&sha, buf, len);
        wc_Sha256Final(&sha, out);
        wc_Sha256Free(&sha);
    }
    return (uint32_t)(time_us_64() - t0);
}

// --- the run -------------------------------------------------------------------------------------

typedef enum { MORE, DONE, STOP } step_t;

enum { M3_HIST_PAGE, M3_CONFIG, M3_HIST_ERASE, M3_JEDEC, M3_SETUP, M3_OPS };
static const char *const m3_names[M3_OPS] = {
    "history page", "config save", "history erase", "jedec read", "psram setup",
};
#define M3_RUNS 20

typedef struct {
    unsigned want;                         // bit k: measurement k + 1
    unsigned m;                            // the one running, 0-based
    unsigned sub;                          // its step
    uint8_t *sram;                         // SRAM_BUF bytes
    // M1
    uint64_t us_a, us_b;
    // M3
    psramtest_stat_t off_max, off_sum, ops, before, after;
    uint32_t base_avg[M3_OPS];             // case (a)'s longest per run, averaged, per operation
    uint8_t jedec[3];                      // the first run's JEDEC ID: the others must match
    bool jedec_set;
    bool m2_file;                          // M2's scratch file may be on the card
    uint32_t skipped;                      // history page runs that met a full sector
    unsigned op, cs, run;
} run_t;

static run_t r;
static bool m3_spent;                      // M3 ran since boot: its flash wear, once a boot

#if SOS_HAVE_FILES
#define M2_FILE  CARD_SYS_TMP "/psram-m2"
#endif

static void end_run(void) {
    load_stop();
    flashop_set_pre_hook(NULL);
#if SOS_HAVE_FILES
    if (r.m2_file)
        fs_remove(&FS_SYSTEM, M2_FILE);    // also after Ctrl-C or a stop
    r.m2_file = false;
#endif
    if (r.sram)
        heap_release(HEAP_HEALTH, r.sram);
    r.sram = NULL;
    running = false;
    release_core1();
    area_drop_if_idle();
}

// --- M1: speed --------------------------------------------------------------------------------------

#define M1_BLOCK (256 * KB)

static void m1_copy_line(shell_t *sh, const char *what, bool cached) {
    static const uint32_t sizes[] = {64 * KB, 256 * KB, 1 * MB};
    uintptr_t base = cached ? PS_CACHED : PS_UNCACHED;
    char line[160];
    int n = snprintf(line, sizeof(line), "m1 copy %s %s:", what, cached ? "cached" : "uncached");
    for (unsigned k = 0; k < 3 && n > 0 && (size_t)n < sizeof(line); k++) {
        uint32_t size = sizes[k];
        uint64_t t0 = time_us_64();
        for (uint32_t off = 0; off < size; off += SRAM_BUF) {
            void *src = (void *)(base + R_COPY_SRC + off), *dst = (void *)(base + R_COPY_DST + off);
            if (!strcmp(what, "sram->psram"))
                memcpy(dst, r.sram, SRAM_BUF);
            else if (!strcmp(what, "psram->sram"))
                memcpy(r.sram, src, SRAM_BUF);
            else
                memcpy(dst, src, SRAM_BUF);
        }
        if (cached && strcmp(what, "psram->sram"))
            xip_cache_clean_all();         // the last 16 KB written are still in the cache
        uint64_t us = time_us_64() - t0;
        n += snprintf(line + n, sizeof(line) - (size_t)n, " %u KB %u KB/s", (unsigned)(size / KB),
                      (unsigned)psramtest_kbps(size, us));
        wdog_feed();
    }
    shell_printf(sh, "%s\n", line);
}

static uint32_t random_ns10(uintptr_t base, uint32_t span, uint32_t count) {
    uint32_t st = 0x1234567u, sum = 0, words = span / 4;
    uint64_t t0 = time_us_64();
    for (uint32_t k = 0; k < count; k++)
        sum += ((volatile uint32_t *)base)[psramtest_next(&st) % words];
    uint64_t us = time_us_64() - t0;
    c1_sink = sum;
    return psramtest_ns10(us, count, 1000000u);
}

static step_t m1_step(shell_t *sh) {
    uint32_t size = R_NEEDED;              // the pattern covers the tool's area
    uint32_t blocks = size / M1_BLOCK;
    if (r.sub == 0) {
        shell_printf(sh, "m1 psram: %u KB, area %u KB at 0x%08x (uncached 0x%08x), clk_sys %u kHz, "
                     "M1 timing 0x%08x\n", (unsigned)(psram_get_size() / KB),
                     (unsigned)(size / KB), (unsigned)PS_CACHED, (unsigned)PS_UNCACHED,
                     (unsigned)(clock_get_hz(clk_sys) / 1000), (unsigned)qmi_hw->m[1].timing);
        r.us_a = r.us_b = 0;
        r.sub++;
        return MORE;
    }
    // Steps 1 .. blocks: write the pattern, a block a step (seed = block, so aliasing shows);
    // blocks + 1 .. 2 * blocks: check it.
    if (r.sub <= 2 * blocks) {
        bool write = r.sub <= blocks;
        uint32_t b = (write ? r.sub : r.sub - blocks) - 1;
        volatile uint32_t *p = ps(b * M1_BLOCK);
        uint64_t t0 = time_us_64();
        uint32_t bad = M1_BLOCK / 4;
        if (write)
            psramtest_fill(p, M1_BLOCK / 4, 100 + b);
        else
            bad = psramtest_check(p, M1_BLOCK / 4, 100 + b);
        uint64_t us = time_us_64() - t0;
        if (write)
            r.us_a += us;
        else
            r.us_b += us;
        wdog_feed();
        if (bad < M1_BLOCK / 4) {
            shell_printf(sh, "m1: STOP: pattern mismatch at 0x%08x: read 0x%08x, expected 0x%08x\n",
                         (unsigned)(PS_CACHED + b * M1_BLOCK + bad * 4), (unsigned)p[bad],
                         (unsigned)psramtest_word(100 + b, bad));
            return STOP;
        }
        if (r.sub == 2 * blocks)
            shell_printf(sh, "m1 pattern %u KB: write %u KB/s, read and check %u KB/s, ok\n",
                         (unsigned)(size / KB), (unsigned)psramtest_kbps(size, r.us_a),
                         (unsigned)psramtest_kbps(size, r.us_b));
        r.sub++;
        return MORE;
    }
    unsigned k = r.sub - 2 * blocks - 1;
    r.sub++;
    switch (k) {
    case 0: {
        uint64_t t0 = time_us_64();
        for (int i = 0; i < 32; i++)
            memcpy(r.sram + SRAM_BUF / 2, r.sram, SRAM_BUF / 2);
        shell_printf(sh, "m1 copy sram->sram: 512 KB %u KB/s (16 KB at a time)\n",
                     (unsigned)psramtest_kbps(512 * KB, time_us_64() - t0));
        return MORE;
    }
    case 1: m1_copy_line(sh, "sram->psram", true); return MORE;
    case 2: m1_copy_line(sh, "psram->sram", true); return MORE;
    case 3: m1_copy_line(sh, "psram->psram", true); return MORE;
    case 4: m1_copy_line(sh, "sram->psram", false); return MORE;
    case 5: m1_copy_line(sh, "psram->sram", false); return MORE;
    case 6: m1_copy_line(sh, "psram->psram", false); return MORE;
    case 7: {
        uint32_t s = random_ns10((uintptr_t)r.sram, SRAM_BUF, 200000);
        shell_printf(sh, "m1 random 4-byte reads, sram over 32 KB: %u.%u ns each\n",
                     (unsigned)(s / 10), (unsigned)(s % 10));
        return MORE;
    }
    case 8:
    case 9:
    case 10:
    case 11: {
        bool cached = k < 10;
        uint32_t span = (k % 2) ? size : 1 * MB;
        uint32_t s = random_ns10(cached ? PS_CACHED : PS_UNCACHED, span, 200000);
        wdog_feed();
        shell_printf(sh, "m1 random 4-byte reads, psram %s over %u KB: %u.%u ns each\n",
                     cached ? "cached" : "uncached", (unsigned)(span / KB), (unsigned)(s / 10),
                     (unsigned)(s % 10));
        return k == 11 ? DONE : MORE;
    }
    default:
        return DONE;
    }
}

// --- M2: DMA from the card --------------------------------------------------------------------------

#if SOS_HAVE_FILES
#define M2_BYTES (256 * KB)

static const uint16_t m2_sectors[] = {1, 8, 64};

// One configuration: core 1 off or streaming, the buffer in SRAM or PSRAM, k sectors per call.
static step_t m2_config(shell_t *sh, bool stream, bool in_psram, uint32_t k) {
    uint8_t *buf = in_psram ? ps_mem(R_M2BUF) : r.sram;
    uint32_t chunk = k * 512, chunks = M2_BYTES / chunk;
    // Single sectors read in order would come from the readahead buffer by memcpy
    // (files/readahead.c): read them last to first, so each one is a transfer into buf.
    bool backward = k == 1;
    sdcard_ctr_t c0 = sdstat.since_boot;
    const fs_cred_t *who = files_cred(sh);
    fs_file_t f;
    bool open = false;
    r.m2_file = true;
    fs_err_t err = files_make_dirs(who, M2_FILE, false);
    if (err == FS_OK) {
        err = fs_open(&f, who, M2_FILE, FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC);
        open = err == FS_OK;
    }
    uint64_t wus = 0, rus = 0;
    for (uint32_t c = 0; c < chunks && err == FS_OK; c++) {
        psramtest_fill(words(buf), chunk / 4, 1000 + c);
        size_t put = 0;
        uint64_t t0 = time_us_64();
        err = fs_write(&f, buf, chunk, &put);    // short: FS_NOSPC
        wus += time_us_64() - t0;
        wdog_feed();
    }
    if (open) {                            // closed whatever happened: a handle holds a slot
        fs_err_t cr = fs_close(&f);
        open = false;
        if (err == FS_OK)
            err = cr;
    }
    bool same = true;
    if (err == FS_OK) {
        err = fs_open(&f, who, M2_FILE, FS_O_READ);
        open = err == FS_OK;
    }
    for (uint32_t i = 0; i < chunks && err == FS_OK && same; i++) {
        uint32_t c = backward ? chunks - 1 - i : i;
        if (backward)
            err = fs_seek(&f, (uint64_t)c * chunk);
        if (err != FS_OK)
            break;
        size_t got = 0;
        uint64_t t0 = time_us_64();
        err = fs_read(&f, buf, chunk, &got);
        rus += time_us_64() - t0;
        same = err == FS_OK && got == chunk &&
               psramtest_check(words(buf), chunk / 4, 1000 + c) == chunk / 4;
        wdog_feed();
    }
    if (open)
        fs_close(&f);
    sdcard_ctr_t c1 = sdstat.since_boot;
    uint32_t fails = (c1.failed_reads - c0.failed_reads) + (c1.failed_writes - c0.failed_writes);
    shell_printf(sh, "m2 core1 %s buf %s %u sect: write %u KB/s, read%s %u KB/s, data %s, errors "
                 "crc %u cmd %u write %u timeout %u, failed reads %u writes %u%s%s\n",
                 stream ? "stream" : "off", in_psram ? "psram" : "sram", (unsigned)k,
                 (unsigned)psramtest_kbps(M2_BYTES, wus), backward ? " (last to first)" : "",
                 (unsigned)psramtest_kbps(M2_BYTES, rus),
                 err != FS_OK ? "not checked" : same ? "ok" : "MISMATCH",
                 (unsigned)(c1.crc - c0.crc), (unsigned)(c1.cmd - c0.cmd),
                 (unsigned)(c1.write - c0.write), (unsigned)(c1.timeout - c0.timeout),
                 (unsigned)(c1.failed_reads - c0.failed_reads),
                 (unsigned)(c1.failed_writes - c0.failed_writes),
                 err != FS_OK ? ", file: " : "", err != FS_OK ? fs_strerror(err) : "");
    if (err == FS_OK && same && !fails)
        return MORE;
    shell_printf(sh, "m2: STOP: %s\n", !same ? "the data read back differs"
                 : fails ? "a transfer failed after the driver's retries" : "a file operation failed");
    return STOP;
}

static step_t m2_step(shell_t *sh) {
    if (r.sub == 0) {
        sdcard_info_t info;
        if (!sdcard_info(&info)) {
            shell_printf(sh, "m2: SKIP: no card mounted\n");
            return DONE;
        }
        if (info.encrypted) {
            shell_printf(sh, "m2: SKIP: the card is encrypted; M2 needs a plain card (its writes "
                         "go through the encryption layer's buffer, docs/design/psram.md §3.2)\n");
            return DONE;
        }
        r.sub++;
        return MORE;
    }
    unsigned k = r.sub - 1;                // 0 .. 11: core 1 (2) x buffer (2) x sectors (3)
    if (k >= 12) {
        load_stop();
        fs_remove(&FS_SYSTEM, M2_FILE);
        r.m2_file = false;
        return DONE;
    }
    bool stream = k >= 6, in_psram = (k / 3) % 2;
    if (stream && c1_mode == C1_STOP) {
        const char *why = load_start(C1_STREAM);
        if (why) {
            shell_printf(sh, "m2: ABORT: %s\n", why);
            return STOP;
        }
    }
    r.sub++;
    return m2_config(sh, stream, in_psram, m2_sectors[k % 3]);   // end_run() cleans up a stop
}
#else
static step_t m2_step(shell_t *sh) {
    shell_printf(sh, "m2: SKIP: this image has no card support\n");
    return DONE;
}
#endif

// --- M3: flash writes --------------------------------------------------------------------------------

typedef struct {
    void (*fn)(void *);
    void *arg;
    uint32_t us;
} timed_t;

static void timed_cb(void *p) {
    timed_t *t = p;
    uint64_t t0 = time_us_64();
    t->fn(t->arg);
    t->us = (uint32_t)(time_us_64() - t0);
}

static void jedec_cb(void *arg) {
    uint8_t tx[4] = {0x9f, 0, 0, 0}, rx[4] = {0};
    flash_do_cmd(tx, rx, sizeof(tx));
    memcpy(arg, rx + 1, 3);
}

static void setup_cb(void *arg) {
    *(int *)arg = psram_reinitialize();
}

// Run fn with core 1 stopped and interrupts off, as flashop_run() does; its time, or -1.
static int32_t safe_timed(void (*fn)(void *), void *arg) {
    timed_t t = {fn, arg, 0};
    if (flash_safe_execute(timed_cb, &t, LOCKOUT_MS) != PICO_OK)
        return -1;
    return (int32_t)t.us;
}

// The cache's state for the case, set just before every flash operation (flashop_run() calls it,
// so a save's later operations get it too): (a) clean, (b) R_DIRTY just written, so most of the
// cache's lines are dirty; (c) core 1 keeps writing on its own.
static void m3_pre_op(void) {
    if (r.cs == 0)
        xip_cache_clean_all();
    else if (r.cs == 1)
        psramtest_fill(ps(R_DIRTY), R_DIRTY_N, 500 + r.run);
}

typedef enum { M3_OK, M3_STOP, M3_ABORT } m3_rc_t;

// The operation: its longest interrupts-off time and their sum, and how many it took. M3_STOP or
// M3_ABORT if it failed (*why says so): a stop is one of §8's conditions, an abort the tool's.
static m3_rc_t m3_op(unsigned op, uint32_t *max_us, uint32_t *sum_us, uint32_t *ops, bool *skip,
                     const char **why) {
    *skip = false;
    if (op == M3_JEDEC || op == M3_SETUP) {
        uint8_t id[3] = {0};
        int rc = 0;
        m3_pre_op();
        int32_t us = op == M3_JEDEC ? safe_timed(jedec_cb, id) : safe_timed(setup_cb, &rc);
        if (us < 0) {
            *why = "core 1 didn't stop for the flash operation";
            return M3_ABORT;
        }
        if (rc != 0) {
            *why = "psram_reinitialize() failed";
            return M3_STOP;
        }
        if (op == M3_JEDEC && !r.jedec_set) {
            memcpy(r.jedec, id, sizeof(id));
            r.jedec_set = true;
        } else if (op == M3_JEDEC && memcmp(r.jedec, id, sizeof(id))) {
            *why = "the JEDEC ID read differs from the first run's";
            return M3_STOP;
        }
        *max_us = *sum_us = (uint32_t)us;
        *ops = 1;
        return M3_OK;
    }
    if (op == M3_HIST_ERASE) {
        history_fill();                    // untimed: the next record erases
        wdog_feed();
    }
    flashop_probe_reset();
    flashop_set_pre_hook(m3_pre_op);
    bool ok = true, full = false;
    if (op == M3_CONFIG)
        ok = !settings_set(wifi_powersave, settings()->wifi_powersave);    // the same again
    else
        ok = history_test_record(&full);
    flashop_set_pre_hook(NULL);
    flashop_probe_t p = flashop_probe();
    if (!ok) {
        *why = op == M3_CONFIG ? "the settings weren't saved" : "the history record wasn't written";
        return M3_ABORT;
    }
    if (op == M3_HIST_PAGE && full)
        *skip = true;                      // it erased: not a page program's figure
    *max_us = p.max_us;
    *sum_us = (uint32_t)p.sum_us;
    *ops = p.ops;
    return M3_OK;
}

static void m3_reset_stats(void) {
    memset(&r.off_max, 0, sizeof(r.off_max));
    memset(&r.off_sum, 0, sizeof(r.off_sum));
    memset(&r.ops, 0, sizeof(r.ops));
    memset(&r.before, 0, sizeof(r.before));
    memset(&r.after, 0, sizeof(r.after));
    r.skipped = 0;
}

static step_t m3_step(shell_t *sh) {
    if (r.sub == 0) {
        psramtest_fill(ps(R_CANARY), R_CANARY_N, 0x3333);
        psramtest_fill(words(r.sram), SRAM_BUF / 4, 7);     // the benchmark's data
        r.op = r.cs = r.run = 0;
        m3_reset_stats();
        m3_spent = true;
        r.sub++;
        return MORE;
    }
    if (r.op == M3_CONFIG && r.cs == 0 && r.run == 0 && !settings_has_owner_secret()) {
        // Not loaded (none saved, or sealed under another root secret): a save would write the
        // defaults over what's there, or make a configuration on a blank board.
        shell_printf(sh, "m3 config save: SKIP: no configuration is loaded; a save would replace "
                     "what flash holds\n");
        r.op++;
        return MORE;
    }
    const char cs_name = (char)('a' + r.cs);
    if (r.run == 0 && r.cs == 2) {         // case (c): core 1 writes PSRAM throughout
        memset(ps_mem(R_WRITER), 0, R_WRITER_N * 4);
        const char *why = load_start(C1_WRITER);
        if (why) {
            shell_printf(sh, "m3: ABORT: %s\n", why);
            return STOP;
        }
    }
    if (r.cs == 1)                         // case (b): dirty lines waiting in the cache
        psramtest_fill(ps(R_DIRTY), R_DIRTY_N, 500 + r.run);
    sha_us(r.sram, 4 * KB);                // warm
    uint32_t before = sha_us(r.sram, 4 * KB);
    uint32_t mx = 0, sum = 0, n = 0;
    bool skip = false;
    const char *why = NULL;
    m3_rc_t rc = m3_op(r.op, &mx, &sum, &n, &skip, &why);
    uint32_t after = sha_us(r.sram, 4 * KB);
    wdog_feed();
    // The PSRAM after the operation: the canary, case (b)'s block, a write and read back.
    uint32_t bad = psramtest_check(ps(R_CANARY), R_CANARY_N, 0x3333);
    if (bad == R_CANARY_N && r.cs == 1)
        bad = psramtest_check(ps(R_DIRTY), R_DIRTY_N, 500 + r.run) == R_DIRTY_N ? R_CANARY_N : 0;
    volatile uint32_t *probe = ps(R_CANARY + 64 * KB - 4);
    uint32_t keep = *probe;
    *probe = 0xa5a5a5a5u;
    bool rw = *probe == 0xa5a5a5a5u;
    *probe = keep;
    if (rc != M3_OK) {
        shell_printf(sh, "m3: %s: %s case %c run %u: %s\n", rc == M3_STOP ? "STOP" : "ABORT",
                     m3_names[r.op], cs_name, (unsigned)r.run + 1, why);
        return STOP;
    }
    if (bad != R_CANARY_N || !rw) {
        shell_printf(sh, "m3: STOP: %s case %c run %u: the PSRAM %s after the operation\n",
                     m3_names[r.op], cs_name, (unsigned)r.run + 1,
                     rw ? "lost data" : "can't be written");
        return STOP;
    }
    if (skip)
        r.skipped++;
    else {
        psramtest_stat_add(&r.off_max, mx);
        psramtest_stat_add(&r.off_sum, sum);
        psramtest_stat_add(&r.ops, n);
        psramtest_stat_add(&r.before, before);
        psramtest_stat_add(&r.after, after);
    }
    if (++r.run < M3_RUNS)
        return MORE;
    // The case is done.
    const char *writer = "";
    char id[24] = "";
    if (r.op == M3_JEDEC)
        snprintf(id, sizeof(id), ", id %02x%02x%02x", r.jedec[0], r.jedec[1], r.jedec[2]);
    if (r.cs == 2) {
        load_stop();                      // first: a pass may finish meanwhile
        uint32_t done = c1_done;
        uint32_t wbad = psramtest_check_writer(ps(R_WRITER), R_WRITER_N, done);
        if (wbad != R_WRITER_N) {
            shell_printf(sh, "m3: STOP: %s case c: core 1's writes are damaged at word %u "
                         "(after %u passes)\n", m3_names[r.op], (unsigned)wbad, (unsigned)done);
            return STOP;
        }
        writer = ", core 1's writes intact";
    }
    shell_printf(sh, "m3 %s case %c: %u runs, %u ops each, off longest min %u avg %u max %u us, "
                 "off total avg %u us, sha 4 KB before %u us after %u us, psram ok%s%s%s%s\n",
                 m3_names[r.op], cs_name, (unsigned)r.off_max.n, (unsigned)psramtest_stat_avg(&r.ops),
                 (unsigned)r.off_max.min, (unsigned)psramtest_stat_avg(&r.off_max),
                 (unsigned)r.off_max.max, (unsigned)psramtest_stat_avg(&r.off_sum),
                 (unsigned)psramtest_stat_avg(&r.before), (unsigned)psramtest_stat_avg(&r.after),
                 writer, id, r.op == M3_SETUP ? " (an upper bound: all of the XIP setup)" : "",
                 r.skipped ? " (runs that met a full sector left out)" : "");
    // Averages, not the single longest run: one slow erase shouldn't decide it.
    uint32_t avg = psramtest_stat_avg(&r.off_max);
    if (r.cs == 0)
        r.base_avg[r.op] = avg;
    else if (avg > r.base_avg[r.op] + 3000) {
        shell_printf(sh, "m3: STOP: %s case %c's longest interrupts-off time averages %u us, %u us "
                     "over case a's\n", m3_names[r.op], cs_name, (unsigned)avg,
                     (unsigned)(avg - r.base_avg[r.op]));
        return STOP;
    }
    m3_reset_stats();
    r.run = 0;
    if (++r.cs < 3)
        return MORE;
    r.cs = 0;
    return ++r.op < M3_OPS ? MORE : DONE;
}

// --- M4: the shared cache -------------------------------------------------------------------------

static step_t m4_step(shell_t *sh) {
    static const c1_mode_t modes[] = {C1_STOP, C1_STREAM, C1_CHASE};
    if (r.sub >= 3) {
        shell_printf(sh, "m4 next, by hand: 'psram load stream', then 'psram load chase', each "
                     "with an SSH transfer's speed and 'load' measured from another session;\n");
        shell_printf(sh, "m4 stop if 'load' shows a main-loop pass over 1 s or the session drops "
                     "(docs/design/psram.md §8)\n");
        return DONE;
    }
    c1_mode_t m = modes[r.sub++];
    if (m != C1_STOP) {
        const char *why = load_start(m);
        if (why) {
            shell_printf(sh, "m4: ABORT: %s\n", why);
            return STOP;
        }
    }
    psramtest_fill(words(r.sram), SRAM_BUF / 4, 9);
    uint64_t us = 0;
    for (int i = 0; i < 8; i++)
        us += sha_us(r.sram, SRAM_BUF / 2);
    load_stop();
    shell_printf(sh, "m4 core 0 sha-256 with core 1 %s: %u KB/s\n", mode_name(m),
                 (unsigned)psramtest_kbps(8 * SRAM_BUF / 2, us));
    return MORE;
}

// --- the job -------------------------------------------------------------------------------------

static step_t (*const steps[4])(shell_t *sh) = {m1_step, m2_step, m3_step, m4_step};

static bool psram_job(shell_t *sh, void *arg, bool cancel) {
    (void)arg;
    if (cancel) {
        shell_eprintf(sh, "psram test: stopped by hand in m%u\n", r.m + 1);
        end_run();
        return false;
    }
    if (!shell_job_room(sh, STEP_ROOM))
        return true;
    while (r.m < 4 && !(r.want & (1u << r.m)))
        r.m++;
    if (r.m >= 4) {
        shell_printf(sh, "psram test: done\n");
        end_run();
        return false;
    }
    step_t s = steps[r.m](sh);
    if (s == STOP) {
        shell_job_failed(sh);
        end_run();
        return false;
    }
    if (s == DONE) {
        r.m++;
        r.sub = 0;
    }
    return true;
}

static void status(shell_t *sh) {
    shell_printf(sh, "PSRAM %s, %u KB; pool %u KB free, largest %u KB; core 1: %s\n",
                 psram_is_available() ? "set up" : "NOT set up", (unsigned)(psram_get_size() / KB),
                 (unsigned)(heap_pool_free(HEAP_POOL_PSRAM) / KB),
                 (unsigned)(heap_pool_largest_free(HEAP_POOL_PSRAM) / KB),
                 c1_mode == C1_STOP ? "free" : mode_name(c1_mode));
}

void psram_command(shell_t *sh, char *args) {
    // Root's, on any channel, the bare status too (the word is SHELL_ROOT: shell_dispatch() refuses
    // it first; this is the second layer).
    if (!shell_is_root(sh)) {
        shell_refuse_root(sh, "psram");
        return;
    }
    char *w1 = args ? strtok(args, " ") : NULL, *w2 = w1 ? strtok(NULL, " ") : NULL;
    if (!w1) {
        status(sh);
        return;
    }
    if (!psram_is_available() || !heap_pool_ready(HEAP_POOL_PSRAM)) {
        shell_eprintf(sh, "psram: the PSRAM isn't set up\n");
        shell_job_failed(sh);
        return;
    }
    if (!strcmp(w1, "load") && w2) {
        c1_mode_t m = !strcmp(w2, "stream") ? C1_STREAM : !strcmp(w2, "chase") ? C1_CHASE : C1_STOP;
        if (m == C1_STOP && strcmp(w2, "off")) {
            shell_eprintf(sh, "usage: psram load stream|chase|off\n");
            shell_job_failed(sh);
            return;
        }
        if (running) {
            shell_eprintf(sh, "psram: a test is running\n");
            shell_job_failed(sh);
            return;
        }
        load_stop();
        const char *why = m == C1_STOP ? NULL : area_take();
        if (!why && m != C1_STOP)
            why = load_start(m);
        if (why) {
            area_drop_if_idle();
            shell_eprintf(sh, "psram load: %s\n", why);
            shell_job_failed(sh);
            return;
        }
        status(sh);
        return;
    }
    unsigned want = 0;
    if (!strcmp(w1, "test") && w2)
        want = !strcmp(w2, "all") ? 0xf : !strcmp(w2, "m1") ? 1 : !strcmp(w2, "m2") ? 2
               : !strcmp(w2, "m3") ? 4 : !strcmp(w2, "m4") ? 8 : 0;
    if (!want) {
        shell_eprintf(sh, "usage: psram [test m1|m2|m3|m4|all | load stream|chase|off]\n");
        shell_job_failed(sh);
        return;
    }
    if (running || c1_mode != C1_STOP) {
        shell_eprintf(sh, "psram: %s\n", running ? "a test is running"
                      : "core 1 has a load: psram load off first");
        shell_job_failed(sh);
        return;
    }
    if ((want & 4) && m3_spent) {
        shell_eprintf(sh, "psram test: m3 has run since boot (each run erases flash about 120 "
                      "times): reboot to run it again\n");
        shell_job_failed(sh);
        return;
    }
    const char *why = hold_core1(&test_kind);
    if (why) {
        shell_eprintf(sh, "psram test: %s\n", why);
        shell_job_failed(sh);
        return;
    }
    why = area_take();
    if (why) {
        release_core1();
        shell_eprintf(sh, "psram test: %s\n", why);
        shell_job_failed(sh);
        return;
    }
    memset(&r, 0, sizeof(r));
    r.want = want;
    ring_made = false;                     // M1's pattern and M2's stream overwrite it
    r.sram = heap_alloc_reserved(HEAP_HEALTH, SRAM_BUF);
    if (!r.sram) {
        release_core1();
        area_drop_if_idle();
        shell_eprintf(sh, "psram test: no memory for its 32 KB buffer\n");
        shell_job_failed(sh);
        return;
    }
    running = true;
    shell_printf(sh, "psram test: %s%s%s%s (Ctrl-C stops it; the network waits during each step)\n",
                 want & 1 ? "m1 " : "", want & 2 ? "m2 " : "", want & 4 ? "m3 " : "",
                 want & 8 ? "m4" : "");
    shell_run_job(sh, psram_job, NULL);
}
