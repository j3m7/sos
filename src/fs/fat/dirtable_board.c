// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The directory tables on the board: see dirtable_board.h and docs/design/dir-table.md.

#include "fs/fat/dirtable_board.h"

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/heap.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "files/dirtable.h"
#include "fs/fat/dirtable_ff.h"

static void *b_alloc(size_t n) { return heap_alloc_reserved(HEAP_DIRTABLE, n); }
static void b_release(void *p) { heap_release(HEAP_DIRTABLE, p); }
// On a board with a PSRAM pool the tables are all there (psram.md §7 phase 2): from that pool
// only, never SRAM (a table it can't hold isn't made, as when SRAM is short today), with no
// reserve (the pool has none, §4.3) and deaf to SRAM's pressure (own_pool).
static void *ps_alloc(size_t n) { return heap_alloc_from(HEAP_DIRTABLE, HEAP_POOL_PSRAM, n); }
static size_t ps_largest(void) { return heap_pool_largest_free(HEAP_POOL_PSRAM); }
static size_t ps_reserve(void) { return 0; }
static uint32_t b_now(void) { return to_ms_since_boot(get_absolute_time()); }

// dirtable_drop_all() while a table is in use: crypt_off() inside a FatFs call, which §5.4 says
// no path does today. The drop waits for the call's end; the line says it happened.
static void b_busy(void) {
    log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING,
            "dirtable: tables dropped while one was in use; done at the call's end");
}

static const dirtable_env_t env = {b_alloc, b_release, heap_largest_free, heap_reserve, b_now,
                                   b_busy, false};
static const dirtable_env_t env_psram = {ps_alloc, b_release, ps_largest, ps_reserve, b_now,
                                         b_busy, true};

static uint32_t mismatches;

void dirtable_board_init(void) {
    if (!dirtable_ready())
        dirtable_init(heap_pool_ready(HEAP_POOL_PSRAM) ? &env_psram : &env);
}

void dirtable_board_poll(void) {
    if (dirtable_ready())
        dirtable_poll();
}

void dirtable_board_card_off(void) {
    if (dirtable_ready())
        dirtable_drop_all();
}

// The self-check (SOS_DIRTABLE_VERIFY, Debug images; §9.4): the scan's answer was used and every
// table dropped (dirtable_ff.c). The line is what the soak greps for.
void dirtable_ff_mismatch(const char *what, const WCHAR *name) {
    char ascii[64];
    size_t n = 0;
    for (; name && *name && n + 1 < sizeof ascii; name++)
        ascii[n++] = *name >= 0x20 && *name < 0x7F ? (char)*name : '?';
    ascii[n] = 0;
    mismatches++;
    log_msg(SOS_LOG_DAEMON | SOS_LOG_ERR,
            "dirtable self-check: the table's %s answer differs from a scan, name \"%s\"", what,
            ascii);
}

#ifdef SOS_TEST_COMMANDS
static void print_stats(shell_t *sh) {
    dirtable_stats_t m = dirtable_stats();
    dirtable_ff_stats_t f = dirtable_ff_stats();
    shell_printf(sh, "tables %u (maps %u), marks %u, %u records, %lu bytes of %u (heap now %lu, "
                 "peak %lu)\n", m.tables, m.maps, m.marks, (unsigned)m.records,
                 (unsigned long)m.bytes, (unsigned)memlimit_get(MEMLIMIT_DIRTABLE),
                 (unsigned long)heap_tag_used(HEAP_DIRTABLE),
                 (unsigned long)heap_tag_peak(HEAP_DIRTABLE));
    shell_printf(sh, "builds %lu, kept %lu, evictions %lu, drops %lu, busy drops %lu, waits %lu\n",
                 (unsigned long)m.builds, (unsigned long)m.kept, (unsigned long)m.evictions,
                 (unsigned long)m.drops, (unsigned long)m.busy_drops, (unsigned long)m.waits);
    shell_printf(sh, "lookups %lu (absent %lu, found %lu, stale %lu, collisions %lu), hints %lu, "
                 "jumps %lu\n", (unsigned long)f.lookups, (unsigned long)f.absent,
                 (unsigned long)f.hits, (unsigned long)f.stale, (unsigned long)f.collisions,
                 (unsigned long)f.hints, (unsigned long)f.seeks);
#ifdef SOS_DIRTABLE_VERIFY
    shell_printf(sh, "self-check: %lu answers checked, %lu mismatches\n",
                 (unsigned long)f.verified, (unsigned long)mismatches);
#else
    shell_printf(sh, "self-check: not in this image (Release)\n");
#endif
}

void dirtable_board_command(shell_t *sh, const char *arg) {
    if (!dirtable_ready()) {
        shell_eprintf(sh, "sd dirtable: the card's driver isn't up yet\n");
        shell_job_failed(sh);
        return;
    }
    if (!arg || !strcmp(arg, "stats")) {
        print_stats(sh);                        // also over SSH: the soak script reads it
        return;
    }
    // Switching changes what every session's file commands do: root decides.
    if ((!strcmp(arg, "on") || !strcmp(arg, "off")) && !shell_is_root(sh)) {
        shell_refuse_root(sh, "sd dirtable on|off");
        return;
    }
    if (!strcmp(arg, "on")) {
        shell_log_change(sh, "sd: directory tables on");
        dirtable_ff_enable(0, 1);
        shell_printf(sh, "directory tables on\n");
    } else if (!strcmp(arg, "off")) {
        shell_log_change(sh, "sd: directory tables off");
        dirtable_ff_enable(0, 0);               // drops the tables (dirtable_ff.h)
        shell_printf(sh, "directory tables off, and dropped\n");
    } else {
        shell_eprintf(sh, "usage: sd dirtable [on|off|stats]\n");
        shell_job_failed(sh);
    }
}
#endif
