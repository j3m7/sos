// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_MEMLIMIT_H
#define SOS_MEMLIMIT_H

// The memory limits phase 2 of docs/design/psram.md raises by experiment (§7, "Tunable limits in
// test builds"): Lua's heap, the paths tar remembers, gzip's deflate settings, and lwext4's
// cache and budget in the ext4 build (read at each mount). A release build uses the defaults
// below as compiled constants (memlimit_get() is inline and folds to them). A test build
// (-DSOS_TEST_COMMANDS=ON) can change them at run time with `mem limit` (memlimit.c): in RAM
// only, never saved, back to the defaults at the next boot. Each user reads its limit when it
// starts (a script, a tar, gzip's encoder for each file it compresses), so a running one keeps
// the limit it started with.
//
// A limit that sizes a fixed array (tar's hash blocks) has the array sized for the _MAX in a
// test build and for the default otherwise.
//
// Pure C: the host tests build it (tests/test_memlimit.c).

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    MEMLIMIT_LUA,           // bytes a script may allocate (script_job.mem_limit)
    MEMLIMIT_LUA_PSRAM,     // the same for a script in PSRAM (psram.md §6)
    MEMLIMIT_TAR_PATHS,     // paths `tar x` remembers (files/extract.h), a multiple of 512
    MEMLIMIT_GZIP_WINDOW,   // deflate's window in bytes, a power of two (files/gzw.c)
    MEMLIMIT_GZIP_MEM,      // deflate's memLevel, 1 to 9 (files/gzw.c)
    MEMLIMIT_EXT4_CACHE,    // lwext4's cache threshold in blocks, read at mount (fs/ext4_card.c)
    MEMLIMIT_EXT4_BUDGET,   // bytes lwext4 may hold (fs/ext4_mem.h), set at mount
    MEMLIMIT_EDIT_TEXT,     // bytes of text the editor may hold (edit/editor.h), read at its open
    MEMLIMIT_COUNT
} memlimit_t;

// The Pico 2 W's, for what a mounted card keeps, in PSRAM on the Plus 2 W: also for a Plus 2 W whose PSRAM
// wasn't found, where it comes from the same SRAM (memlimit_for()). tar's paths need none: a run takes them
// from SRAM only while the reserve stays free, and gives them back.
#define MEMLIMIT_EXT4_CACHE_SMALL     8u
#define MEMLIMIT_EXT4_BUDGET_SMALL    (64u * 1024u)

// In SRAM. On the Plus 2 W this is an arena taken whole (docs/design/lua-arena.md §5.2): 128 KB
// wouldn't start beside three SSH sessions; and scripts go to PSRAM there unless `lua -s`.
#if defined(SOS_BOARD_PLUS2) && SOS_BOARD_PLUS2
#define MEMLIMIT_LUA_DEFAULT          (64u * 1024u)
#else
#define MEMLIMIT_LUA_DEFAULT          (128u * 1024u)
#endif
#define MEMLIMIT_LUA_MIN              (16u * 1024u)
#define MEMLIMIT_LUA_MAX              (8u * 1024u * 1024u)
#define MEMLIMIT_LUA_PSRAM_DEFAULT    (2u * 1024u * 1024u)  // the user's pick from #1169 (§8.1)
#define MEMLIMIT_TAR_PATHS_STEP       512u        // tar's hash block (4 KB of hashes)
// Per board (#1171): the Pico 2 W keeps 4,096 (32 KB of SRAM while a run lasts); on the Plus 2 W
// the blocks are HEAP_BULK, in PSRAM, and 16,384 (128 KB of PSRAM) is the user's pick from dev-3's
// figures: 16,384 paths cost no time against 4,096 (psram.md §8.1). Past it the card's own file
// count is the limit: SOS's ext4 has an inode per 256 KB, about 30,000 on an 8 GB card.
// files/extract.h sizes its array of blocks for the board's default (a test build: for
// MEMLIMIT_TAR_PATHS_MAX).
#if defined(SOS_BOARD_PLUS2) && SOS_BOARD_PLUS2
#define MEMLIMIT_TAR_PATHS_DEFAULT    16384u
#else
#define MEMLIMIT_TAR_PATHS_DEFAULT    4096u
#endif
#define MEMLIMIT_TAR_PATHS_MIN        512u
#define MEMLIMIT_TAR_PATHS_MAX        65536u
#define MEMLIMIT_GZIP_WINDOW_DEFAULT  4096u       // windowBits 12
#define MEMLIMIT_GZIP_WINDOW_MIN      512u        // windowBits 9: zlib's least for gzip
#define MEMLIMIT_GZIP_WINDOW_MAX      32768u      // windowBits 15
#define MEMLIMIT_GZIP_MEM_DEFAULT     6u
#define MEMLIMIT_GZIP_MEM_MIN         1u
#define MEMLIMIT_GZIP_MEM_MAX         9u
// The ext4 build's per board (docs/design/ext4.md §5.4, decisions 8 and 12): the Pico 2 W keeps an
// 8-block cache in SRAM within a 64 KB budget; the Plus 2 W a 64-block cache in PSRAM (256 KB at
// 4 KB blocks), with room beside it for the journal's and directories' blocks. SOS_BOARD_PLUS2 is
// 0 or 1 on every firmware source (cmake/board.cmake); the host builds take the Pico 2 W's.
#if defined(SOS_BOARD_PLUS2) && SOS_BOARD_PLUS2
#define MEMLIMIT_EXT4_CACHE_DEFAULT   64u
#define MEMLIMIT_EXT4_BUDGET_DEFAULT  (512u * 1024u)
#else
#define MEMLIMIT_EXT4_CACHE_DEFAULT   MEMLIMIT_EXT4_CACHE_SMALL
#define MEMLIMIT_EXT4_BUDGET_DEFAULT  MEMLIMIT_EXT4_BUDGET_SMALL
#endif
#define MEMLIMIT_EXT4_CACHE_MIN       2u
#define MEMLIMIT_EXT4_CACHE_MAX       256u
#define MEMLIMIT_EXT4_BUDGET_MIN      (32u * 1024u)
#define MEMLIMIT_EXT4_BUDGET_MAX      (4u * 1024u * 1024u)
// The editor's text (#1167 put a file's text in the Plus 2 W's pool, by path): 128 KB on every
// board, the user's pick from dev-3's figures (psram.md §8.1, phase 5): a save of a large file
// holds the main loop (3.1 s for 1.5 MB), so a larger cap waits for saves in steps. It caps
// the largest file accepted and the text typed in: an open allocates the file's size plus at most
// 32 KB of room (fsedit.c), not the limit, so a larger figure costs only for a larger file.
#define MEMLIMIT_EDIT_TEXT_DEFAULT    (128u * 1024u)
#define MEMLIMIT_EDIT_TEXT_MIN        (16u * 1024u)
#define MEMLIMIT_EDIT_TEXT_MAX        (2u * 1024u * 1024u)

static inline uint32_t memlimit_default(memlimit_t id) {
    switch (id) {
    case MEMLIMIT_LUA:         return MEMLIMIT_LUA_DEFAULT;
    case MEMLIMIT_LUA_PSRAM:   return MEMLIMIT_LUA_PSRAM_DEFAULT;
    case MEMLIMIT_TAR_PATHS:   return MEMLIMIT_TAR_PATHS_DEFAULT;
    case MEMLIMIT_GZIP_WINDOW: return MEMLIMIT_GZIP_WINDOW_DEFAULT;
    case MEMLIMIT_GZIP_MEM:    return MEMLIMIT_GZIP_MEM_DEFAULT;
    case MEMLIMIT_EXT4_CACHE:  return MEMLIMIT_EXT4_CACHE_DEFAULT;
    case MEMLIMIT_EXT4_BUDGET: return MEMLIMIT_EXT4_BUDGET_DEFAULT;
    case MEMLIMIT_EDIT_TEXT:   return MEMLIMIT_EDIT_TEXT_DEFAULT;
    default:                   return 0;
    }
}

#ifdef SOS_TEST_COMMANDS

// The limit now: the default until `mem limit` changed it.
uint32_t memlimit_get(memlimit_t id);

// What `mem limit` lists and takes.
typedef struct {
    const char *name;       // as typed: "lua", "lua-psram", "tar", "gzip-window", "gzip-mem",
                            // "ext4-cache", "ext4-budget", "edit"
    const char *unit;       // "bytes", "paths", "level", "blocks"
    uint32_t def, min, max;
} memlimit_info_t;

const memlimit_info_t *memlimit_info(memlimit_t id);

// Set the limit called `name` to `value`. False, with why (no newline), for an unknown name or
// a value out of range or off its steps. "default" as the value isn't handled here: pass
// memlimit_info()'s def.
bool memlimit_set(const char *name, uint32_t value, memlimit_t *id, const char **why);

// `mem limit`'s value: digits, with K or M for KiB or MiB. MEMLIMIT_PARSED with *out set;
// MEMLIMIT_TOO_LARGE for a number past every limit's range (more than 8 MiB, whatever its
// digits); MEMLIMIT_NOT_A_NUMBER otherwise (NULL, empty, other characters).
typedef enum { MEMLIMIT_PARSED, MEMLIMIT_NOT_A_NUMBER, MEMLIMIT_TOO_LARGE } memlimit_parse_t;
memlimit_parse_t memlimit_parse(const char *s, uint32_t *out);

// Whether a limit differs from its default (`mem` marks those).
bool memlimit_changed(memlimit_t id);

// All back to the defaults (the tests; `mem limit reset`).
void memlimit_reset(void);

#else

static inline uint32_t memlimit_get(memlimit_t id) {
    return memlimit_default(id);
}

#endif

// The limit on a board with or without a PSRAM pool (heap_pool_ready()): without one, the Pico 2 W's in
// place of a default. Another set by hand (`mem limit`, test
// builds) counts on both; the default's own value can't be told from none set.
static inline uint32_t memlimit_default_for(memlimit_t id, bool psram) {
    if (!psram && id == MEMLIMIT_EXT4_CACHE)
        return MEMLIMIT_EXT4_CACHE_SMALL;
    if (!psram && id == MEMLIMIT_EXT4_BUDGET)
        return MEMLIMIT_EXT4_BUDGET_SMALL;
    return memlimit_default(id);
}
static inline uint32_t memlimit_for(memlimit_t id, bool psram) {
    uint32_t v = memlimit_get(id);
    return v != memlimit_default(id) ? v : memlimit_default_for(id, psram);
}

#endif
