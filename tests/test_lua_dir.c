// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// sos.dir and sos.list (src/lua/lua_dir.c, #990) with a real Lua state, over core 0's listing
// (src/lua/lua_held.c) through the file layer, as the firmware wires them. Built three ways: over
// the layer's card in memory (src/fs/fs_mem.c), over ext4 (its twin), and with LUA_TEST_FATFS
// over the FatFs backend on an exFAT image, where a directory's FAT layout is checked too. A
// page is one
// lua_held_list(), a loop ended early lets go of its directory (LR_DIR_CLOSE), a removal lets go
// of whatever is held unless it removes an entry of the directory held (lua_host.c's rule), and
// so does any other request. The script's memory is capped at 128 KB, as on the board: sos.dir
// goes through a directory of thousands of entries in the memory of a small one, where sos.list
// runs out.

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"

#include "fs/fs.h"
#ifdef LUA_TEST_FATFS
#include "ff.h"
#include "fsck_disk.h"
#include "fs/fs_fat.h"
#else
#include "fs/fs_mem.h"
#endif
#include "layer_files.h"
#include "lua/lua_bridge.h"
#include "lua/lua_dir.h"
#include "lua/lua_held.h"
#include "test.h"

#define SCRIPT_MAX (128 * 1024)                 // a script's memory (lua_mem.h's limit)

// --- core 0, as lua_host.c answers the requests ----------------------------------------------

static lua_held_t held;
static uint8_t req_data[LUA_REQ_DATA];
static int pages, closes;

static const char *page(lua_State *L, const char *path, uint32_t *resume, uint32_t *id,
                        const uint8_t **data, uint32_t *len, int64_t *count) {
    (void)L;
    pages++;
    int r = lua_held_list(&held, path, resume, id, 1, 0, req_data, LUA_REQ_DATA, len, count);
    *data = req_data;
    if (r == LUA_HELD_FILE_CHANGED)
        return "the directory was replaced while being read";
    if (r == FS_NOPATH || r == FS_NOENT)
        return "no such directory";
    return r == FS_OK ? NULL : "failed";
}

static void dir_close(lua_State *L, const char *path) {
    (void)L;
    closes++;
    if (held.kind == LUA_HELD_DIR && !strcmp(path, held.path))
        lua_held_release(&held);
}

// remove(path): sos.remove as core 0 serves it (an entry of the held directory keeps it open).
static int l_remove(lua_State *L) {
    const char *path = luaL_checkstring(L, 1);
    if (!lua_held_is_child(&held, path))
        lua_held_release(&held);
    fs_err_t err = fs_remove(&FS_SYSTEM, path);
    if (err != FS_OK)
        return luaL_error(L, "remove %s: %s", path, fs_strerror(err));
    lua_held_removed(&held, path);
    return 0;
}

// write(path): sos.write as core 0 serves it (serve_write()): the file itself, or an entry made
// in the held directory, lets go of what is held first. keep_on_write skips that, as another
// session's writes would.
static bool keep_on_write;
static int l_write(lua_State *L) {
    const char *path = luaL_checkstring(L, 1);
    if (!keep_on_write && (!strcmp(held.path, path) || lua_held_is_child(&held, path)))
        lua_held_release(&held);
    if (!layer_put_file(path, 100, 1, 0))
        return luaL_error(L, "write %s failed", path);
    return 0;
}

// other(): any other request (a read, a stat): core 0 lets go of what it holds.
static int l_other(lua_State *L) {
    (void)L;
    lua_held_release(&held);
    return 0;
}

static int l_replace(lua_State *L);

static int l_dir(lua_State *L) { return lua_dir_open(L, luaL_checkstring(L, 1)); }
static int l_list(lua_State *L) { return lua_dir_list(L, luaL_checkstring(L, 1)); }

// --- the script's capped allocator ----------------------------------------------------------

static size_t mem_used, mem_peak;

static void *capped_alloc(void *ud, void *ptr, size_t osize, size_t nsize) {
    (void)ud;
    if (!ptr)
        osize = 0;
    if (nsize == 0) {
        free(ptr);
        mem_used -= osize;
        return NULL;
    }
    if (nsize > osize && mem_used + (nsize - osize) > SCRIPT_MAX)
        return NULL;
    void *p = realloc(ptr, nsize);
    if (p) {
        mem_used = mem_used - osize + nsize;
        if (mem_used > mem_peak)
            mem_peak = mem_used;
    }
    return p;
}

static lua_State *new_state(void) {
    mem_used = mem_peak = 0;
    lua_State *L = lua_newstate(capped_alloc, NULL, 0);
    luaL_requiref(L, LUA_GNAME, luaopen_base, 1);   // assert, error, type, ipairs
    lua_pop(L, 1);
    lua_dir_init(L, page, dir_close);
    lua_newtable(L);
    lua_pushcfunction(L, l_dir);
    lua_setfield(L, -2, "dir");
    lua_pushcfunction(L, l_list);
    lua_setfield(L, -2, "list");
    lua_setglobal(L, "sos");
    lua_register(L, "remove", l_remove);
    lua_register(L, "write", l_write);
    lua_register(L, "other", l_other);
    lua_register(L, "replace", l_replace);
    return L;
}

// Run `code`; its error message, or NULL. A result left on the stack (an integer) in *result.
static char err[256];
static const char *run(lua_State *L, const char *code, lua_Integer *result) {
    lua_settop(L, 0);
    if (luaL_dostring(L, code) != LUA_OK) {
        snprintf(err, sizeof(err), "%s", lua_tostring(L, -1));
        lua_settop(L, 0);
        return err;
    }
    if (result)
        *result = lua_tointeger(L, -1);
    return NULL;
}

#ifdef LUA_TEST_FATFS
static fsck_disk_t *disk;
#endif

static void start(void) {
#ifdef LUA_TEST_FATFS
    disk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, FM_EXFAT, 1, 0);
    CHECK(disk && fsck_disk_mount(disk));
    fs_init(&fs_fat_backend);           // lua_held.c's listing goes through the layer
#else
    fs_mem_reset();
    fs_mem_set_capacity(16u << 20);
    fs_mem_set_time(1798329600);        // 2026-12-27 00:00 UTC: files made now have a time
    fs_init(fs_mem_own_lock(false));
#endif
    memset(&held, 0, sizeof(held));
    pages = closes = 0;
}

static void finish(void) {
    lua_held_release(&held);
#ifdef LUA_TEST_FATFS
    fsck_disk_unmount();
    fsck_disk_free(disk);
#endif
}

static void mkdir_ok(const char *dir) {
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, dir), FS_OK);
}

static void make_files(const char *dir, int n) {
    mkdir_ok(dir);
    for (int i = 0; i < n; i++) {
        char p[96];
        snprintf(p, sizeof(p), "%s/a-mail-like-file-name-%05d.eml", dir, i);
        CHECK(layer_put_file(p, (uint32_t)(i % 7), (uint32_t)i, 0));
    }
}

static int left_in(const char *dir) {
    return layer_entries(dir);
}

// --- tests -----------------------------------------------------------------------------------

#define COUNT_LOOP                                                                              \
    "local n, bytes = 0, 0\n"                                                                   \
    "for e in sos.dir('%s') do\n"                                                               \
    "  assert(type(e.name) == 'string' and e.dir == false)\n"                                   \
    "  n = n + 1; bytes = bytes + e.size\n"                                                     \
    "end\n"                                                                                     \
    "return n"

// A directory of thousands goes through sos.dir in the memory a small one takes; sos.list runs
// out of the 128 KB on it.
TEST(sos_dir_reads_thousands_in_fixed_memory) {
    start();
    make_files("/small", 50);
    make_files("/big", 3000);
    char code[512];
    lua_Integer n = 0;
    lua_State *L = new_state();
    snprintf(code, sizeof(code), COUNT_LOOP, "/small");
    CHECK(run(L, code, &n) == NULL);
    CHECK_EQ(n, 50);
    lua_gc(L, LUA_GCCOLLECT);
    size_t small_peak = mem_peak;
    lua_close(L);
    L = new_state();
    snprintf(code, sizeof(code), COUNT_LOOP, "/big");
    const char *e = run(L, code, &n);
    if (e)
        fprintf(stderr, "  %s\n", e);
    CHECK(e == NULL);
    CHECK_EQ(n, 3000);
    size_t big_peak = mem_peak;
    lua_close(L);
    fprintf(stderr, "  sos.dir peak: %zu bytes for 50 entries, %zu for 3000\n", small_peak,
            big_peak);
    CHECK(big_peak < small_peak + 16 * 1024);           // garbage between collections, no more
    CHECK(big_peak < SCRIPT_MAX);
    // sos.list on the same directory: every entry at once.
    L = new_state();
    e = run(L, "local t = sos.list('/big') return #t", &n);
    CHECK(e != NULL && strstr(e, "not enough memory") != NULL);
    lua_close(L);
    // ... and how many it does fit, for docs/lua.md.
    L = new_state();
    int fits = 0;
    for (int k = 100; k <= 3000; k += 100) {
        char dir[32];
        snprintf(dir, sizeof(dir), "/n%d", k);
        make_files(dir, k);
        snprintf(code, sizeof(code), "local t = sos.list('%s') return #t", dir);
        lua_gc(L, LUA_GCCOLLECT);
        if (run(L, code, &n) != NULL)
            break;
        fits = k;
        if (k >= 1500)
            break;                                      // enough to know where it lies
    }
    fprintf(stderr, "  sos.list fits %d entries of 30-byte names under 128 KB\n", fits);
    CHECK(fits >= 300);
    lua_close(L);
    finish();
}

// The common loop: remove each file as it is given. Every one goes, and the directory stays open
// throughout (removing its own entries doesn't let go of it).
TEST(a_loop_that_removes_what_it_is_given) {
    start();
    make_files("/d", 1200);
    mkdir_ok("/d/sub-a");
    mkdir_ok("/d/sub-b");
    lua_State *L = new_state();
    lua_Integer n = 0;
    const char *e = run(L, "local n = 0\n"
                           "for e in sos.dir('/d') do remove('/d/' .. e.name); n = n + 1 end\n"
                           "return n", &n);
    CHECK(e == NULL);
    CHECK_EQ(n, 1202);
    CHECK_EQ(left_in("/d"), 0);
    CHECK_EQ(held.opens, 1u);
    CHECK(pages > 5);
    CHECK_EQ(closes, 0);                                // ran to the end: nothing to let go
    lua_close(L);
    // The same with another request between entries (the directory let go and opened again by
    // its place each time): still every one, once.
    make_files("/e", 900);
    L = new_state();
    e = run(L, "local n, seen = 0, {}\n"
               "for e in sos.dir('/e') do\n"
               "  assert(not seen[e.name]); seen[e.name] = true\n"
               "  other(); remove('/e/' .. e.name); n = n + 1\n"
               "end\n"
               "return n", &n);
    CHECK(e == NULL);
    CHECK_EQ(n, 900);
    CHECK_EQ(left_in("/e"), 0);
    lua_close(L);
    finish();
}

// A loop that writes a file per entry into the directory it lists, from a fresh small one (over
// FatFs its entries contiguous, with no FAT chain: obj.stat 2). Each write lets go of the
// directory, so the growth is seen when it opens again by its place: every original once, no
// error. Kept open, FatFs's DIR goes by the size it opened with and fails past it (FR_INT_ERR),
// which reopens it too.
TEST(a_loop_that_writes_into_its_directory) {
    for (int w = 0; w < 2; w++) {
        start();
        keep_on_write = w == 1;
        mkdir_ok("/c");
        for (int i = 0; i < 200; i++) {
            char p[96];
            snprintf(p, sizeof(p), "/c/a-mail-like-file-name-%05d.eml", i);
            CHECK(layer_put_file(p, 0, (uint32_t)i, 0));
        }
#ifdef LUA_TEST_FATFS
        DIR d;
        CHECK_EQ(f_opendir(&d, "/c"), FR_OK);
        CHECK_EQ(d.obj.stat, 2);
        f_closedir(&d);
#endif
        lua_State *L = new_state();
        lua_Integer n = 0;
        const char *e = run(L, "local n, seen = 0, {}\n"
                               "for e in sos.dir('/c') do\n"
                               "  if e.size == 0 then                   -- not a .bak\n"
                               "    assert(not seen[e.name], e.name); seen[e.name] = true\n"
                               "    write('/c/' .. e.name .. '.bak'); n = n + 1\n"
                               "  end\n"
                               "end\n"
                               "return n", &n);
        // Without the release (w 1: as when another session makes the entries) the kept DIR
        // fails past its size, and that error reopens it by place (lua_held.c): the same result.
        if (e)
            fprintf(stderr, "  %s\n", e);
        CHECK(e == NULL);
        CHECK_EQ(n, 200);
        CHECK_EQ(left_in("/c"), 400);
        lua_close(L);
        keep_on_write = false;
        finish();
    }
}

// A loop that ends early, by break or by an error in its body, lets go of the directory at once
// (it can then be renamed); one that runs to its end sends nothing.
TEST(an_early_end_lets_go_of_the_directory) {
    start();
    make_files("/d", 400);
    lua_State *L = new_state();
    lua_Integer n = 0;
    CHECK(run(L, "local n = 0 for e in sos.dir('/d') do n = n + 1 if n == 3 then break end end "
                 "return n", &n) == NULL);
    CHECK_EQ(n, 3);
    CHECK_EQ(closes, 1);
    CHECK(held.kind == LUA_HELD_NONE && !held.open);
    CHECK_EQ(fs_rename(&FS_SYSTEM, "/d", "/d2", 0), FS_OK);
    const char *e = run(L, "for e in sos.dir('/d2') do error('body failed') end", NULL);
    CHECK(e != NULL && strstr(e, "body failed") != NULL);
    CHECK_EQ(closes, 2);
    CHECK(held.kind == LUA_HELD_NONE);
    closes = 0;
    CHECK(run(L, "local n = 0 for e in sos.dir('/d2') do n = n + 1 end return n", &n) == NULL);
    CHECK_EQ(n, 400);
    CHECK_EQ(closes, 0);
    lua_close(L);
    finish();
}

// Errors raise "<path>: <why>": a missing directory (at sos.dir), one replaced during the loop.
TEST(failures_raise) {
    start();
    lua_State *L = new_state();
    const char *e = run(L, "for e in sos.dir('/none') do end", NULL);
    CHECK(e != NULL && strstr(e, "/none: no such directory") != NULL);
    CHECK(run(L, "local t, why = sos.list('/none') assert(t == nil and why) return 0", NULL)
          == NULL);
    make_files("/d", 300);
    CHECK(layer_put_file("/filler", 128 * 1024, 1, 0));
    // Replaced after the first page: removed, a file takes its clusters, made again.
    e = run(L, "local n = 0\n"
               "for e in sos.dir('/d') do\n"
               "  n = n + 1\n"
               "  if n == 1 then replace() end\n"
               "end", NULL);
    CHECK(e != NULL && strstr(e, "/d: the directory was replaced while being read") != NULL);
    lua_close(L);
    finish();
}

// replace(): /d removed (its files first), another file on its clusters (its inode over ext4),
// /d made again.
static int l_replace(lua_State *L) {
    (void)L;
    lua_held_release(&held);
    fs_dir_t d;
    static fs_stat_t st;
    char p[300];
    for (;;) {                          // the first entry each time: no listing changed under it
        CHECK_EQ(fs_opendir(&d, &FS_SYSTEM, "/d"), FS_OK);
        bool more = fs_readdir(&d, &st) == FS_OK && st.name[0];
        fs_closedir(&d);
        if (!more)
            break;
        snprintf(p, sizeof(p), "/d/%s", st.name);
        CHECK_EQ(fs_remove(&FS_SYSTEM, p), FS_OK);
    }
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/d"), FS_OK);
    CHECK(layer_put_file("/taker", 64 * 1024, 2, 0));
    make_files("/d", 300);
    return 0;
}

// Nested loops each keep their own place: the inner one lets go of the outer's directory every
// time, and the outer one goes on where it was.
TEST(nested_loops_keep_their_places) {
    start();
    make_files("/a", 250);
    make_files("/b", 40);
    lua_State *L = new_state();
    lua_Integer n = 0;
    const char *e = run(L, "local n, seen = 0, {}\n"
                           "for a in sos.dir('/a') do\n"
                           "  assert(not seen[a.name]); seen[a.name] = true\n"
                           "  for b in sos.dir('/b') do n = n + 1 end\n"
                           "  for b in sos.dir('/b') do break end\n"
                           "end\n"
                           "return n", &n);
    if (e)
        fprintf(stderr, "  %s\n", e);
    CHECK(e == NULL);
    CHECK_EQ(n, 250 * 40);
    lua_close(L);
    finish();
}

TEST(sos_list_gives_every_entry) {
    start();
    make_files("/d", 300);                              // several pages, within its limit
    mkdir_ok("/d/sub");
    lua_State *L = new_state();
    lua_Integer n = 0;
    CHECK(run(L, "local t = sos.list('/d') local dirs, seen = 0, {}\n"
                 "for _, e in ipairs(t) do assert(not seen[e.name]); seen[e.name] = true\n"
                 "  if e.dir then dirs = dirs + 1 end end\n"
                 "assert(dirs == 1) return #t", &n) == NULL);
    CHECK_EQ(n, 301);
    lua_close(L);
    finish();
}

TEST_MAIN(
    RUN(sos_dir_reads_thousands_in_fixed_memory);
    RUN(a_loop_that_removes_what_it_is_given);
    RUN(a_loop_that_writes_into_its_directory);
    RUN(an_early_end_lets_go_of_the_directory);
    RUN(failures_raise);
    RUN(nested_loops_keep_their_places);
    RUN(sos_list_gives_every_entry);
)
