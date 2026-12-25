// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/lua/lua_file.c, io.open in Lua, with the real interpreter in a script's 128 KB, over
// src/script/script_files.c and the calls it serves, with the file layer's card in memory. Only the mailbox
// between them is not there.

#include <stdlib.h>
#include <string.h>

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"

#include "fs/fs_mem.h"
#include "lua/lua_file.h"
#include "script/script_core1.h"
#include "script/script_files.h"

#include "holds_count.h"
#include "test.h"

static fs_cred_t ANN = {.uid = 1000, .gid = 1000};
static unsigned leave_at;                      // she becomes somebody else at that call; 0: never
static char out[8192], err[512];
static size_t out_len;
static uint8_t payload[SCRIPT_REQ_DATA];
static unsigned calls[SOS_CALL_CLOSEDIR + 1];
static unsigned stop_at, asked;                 // Ctrl-C at that call; 0: never
static bool stop;

script_job_t script_job = {.data = payload, .cwd = "/home"};
static const char *why;

const char *script_error(void) { return why; }

bool script_path_to(char to[SCRIPT_REQ_PATH_MAX], const char *p) {
    int n = snprintf(to, SCRIPT_REQ_PATH_MAX, "%s%s", *p == '/' ? "" : "/home/", p);
    return n > 0 && n < SCRIPT_REQ_PATH_MAX;
}

script_result_t script_call(const script_call_t *c, const void *data, size_t len, int32_t *value,
                            const uint8_t **got, uint32_t *got_len) {
    CHECK(len <= SCRIPT_REQ_DATA && c->number < sizeof(calls) / sizeof(calls[0]));
    calls[c->number]++;
    if (++asked == stop_at)
        stop = true;
    if (asked == leave_at)
        ANN.uid = ANN.gid = 1001;
    if (data != payload)
        memcpy(payload, data, len);
    openfiles_req_t q = {.number = c->number, .len = (uint32_t)len};
    memcpy(q.arg, c->arg, sizeof(q.arg));
    openfiles_ans_t a;
    while (!script_files_serve(&ANN, &q, payload, &a, &why)) {}
    CHECK(a.value >= 0 || why);
    *got = payload;
    *got_len = a.len;
    *value = a.value < 0 ? -a.value : a.value;
    return a.value < 0 ? SCRIPT_FAILED : SCRIPT_OK;
}

// --- running a script --------------------------------------------------------------------------------

static size_t used, most, limit;

static void *take(void *ud, void *p, size_t old, size_t n) {
    (void)ud;
    old = p ? old : 0;
    if (used - old + n > limit)
        return NULL;
    void *q = NULL;
    if (n && !(q = realloc(p, n)))
        return NULL;
    if (!n)
        free(p);
    used += n - old;
    most = used > most ? used : most;
    return q;
}

static int l_print(lua_State *L) {
    for (int i = 1; i <= lua_gettop(L); i++) {
        const char *s = luaL_tolstring(L, i, NULL);
        int n = snprintf(out + out_len, sizeof(out) - out_len, "%s%s", i > 1 ? " " : "", s);
        out_len += (size_t)n < sizeof(out) - out_len ? (size_t)n : 0;
        lua_pop(L, 1);
    }
    out_len += (size_t)snprintf(out + out_len, sizeof(out) - out_len, "\n");
    return 0;
}

static void stopped_check(lua_State *L) {
    if (stop)
        luaL_error(L, "interrupted");
}

static int libraries(lua_State *L) {
    luaL_requiref(L, LUA_GNAME, luaopen_base, 1);
    luaL_requiref(L, LUA_TABLIBNAME, luaopen_table, 1);
    luaL_requiref(L, LUA_STRLIBNAME, luaopen_string, 1);
    luaL_requiref(L, LUA_MATHLIBNAME, luaopen_math, 1);
    lua_file_push(L, stopped_check);
    lua_setglobal(L, "io");
    lua_register(L, "print", l_print);
    return 0;
}

static unsigned left_open;                      // files core 0 closed after the script

// As lua_core1.c's run_job() and then script_host.c's files_end(). True: no error.
static bool run(const char *src) {
    out_len = 0;
    out[0] = err[0] = '\0';
    used = most = left_open = asked = 0;
    stop = false;
    memset(calls, 0, sizeof(calls));
    lua_State *L = lua_newstate(take, NULL, 1);
    CHECK(L != NULL);
    lua_pushcfunction(L, libraries);
    bool ok = lua_pcall(L, 0, 0, 0) == LUA_OK &&
              luaL_loadbufferx(L, src, strlen(src), "=t", "t") == LUA_OK && lua_pcall(L, 0, 0, 0) == LUA_OK;
    if (!ok)
        snprintf(err, sizeof(err), "%s", lua_tostring(L, -1));
    char end[160];
    if (!lua_file_end(end, sizeof(end)) && ok) {
        ok = false;
        snprintf(err, sizeof(err), "left open: %s", end);
    }
    lua_close(L);
    CHECK_EQ(used, 0);
    const char *bad;
    while (script_files_close_one(&bad))
        left_open++;
    CHECK(!script_files_left() && holds_out == 0 && fs_mem_open_files() == 0);
    return ok;
}

static void check_str(const char *actual, const char *expected, int line) {
    test_checks++;
    if (strcmp(actual, expected)) {
        test_failures++;
        printf("%d: %s: got \"%s\", expected \"%s\"\n", line, test_current, actual, expected);
    }
}
#define CHECK_STR(a, b) check_str(a, b, __LINE__)
#define PRINTS(src, text) do { \
        CHECK(run(src)); CHECK_STR(err, ""); CHECK_STR(out, text); } while (0)
#define FAILS(src, why) do { \
        CHECK(!run(src)); \
        if (!strstr(err, why)) CHECK_STR(err, why); else test_checks++; } while (0)

static void setup(void) {
    holds_out = 0;
    limit = 128 * 1024;
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0755), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/home"), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/home", 1000, 1000), FS_OK);
}

static void has(const char *path, const char *text, int line) {
    static char b[4096];
    size_t n = 0;
    CHECK_EQ(fs_mem_get(path, b, sizeof(b) - 1, &n), FS_OK);
    b[n < sizeof(b) ? n : 0] = '\0';
    check_str(b, text, line);
}
#define HAS(path, text) has(path, text, __LINE__)

static void give(const char *path, const char *text) {
    CHECK_EQ(fs_mem_put(path, text, strlen(text)), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, path, 1000, 1000), FS_OK);
}

// --- tests -----------------------------------------------------------------------------------------------

TEST(write_and_read) {
    setup();
    PRINTS("local f = assert(io.open('a', 'w')) print(f:write('one\\n', 2, '\\n', 2.5) == f, f) print(f:close()) print(f)",
           "true file (a)\ntrue\nfile (closed)\n");
    HAS("/home/a", "one\n2\n2.5");
    PRINTS("local f = io.open('a') print(f:read()) print(f:read('L')) print(f:read('*l', 'l')) print(f:read('a') == '') "
           "print(f:read(0), f:read(1), f:read('L'))", "one\n2\n\n2.5 nil\ntrue\nnil nil nil\n");
    PRINTS("local f = io.open('a') print(f:read(2, 0, 1, 'l', 'a')) f:seek('set', 1) print(f:read(2), f:seek()) "
           "print(f:seek('end'), f:seek('cur', -3), f:read(100), f:seek('set'), f:read(1))",
           "on  e  2\n2.5\nne 3\n9 6 2.5 0 o\n");
    PRINTS("for l in io.open('a'):lines() do print('[' .. l .. ']') end "
           "for a, b in io.open('a'):lines(1, 2) do print(a, b) end", "[one]\n[2]\n[2.5]\no ne\n\n 2\n\n2 .5\n");
    PRINTS("local f <close> = io.open('a', 'a+') f:write('!') print(f:seek('set', 0), f:read('a')) f:write('?')",
           "0 one\n2\n2.5!\n");
    HAS("/home/a", "one\n2\n2.5!?");
}

TEST(refusals) {
    setup();
    give("/home/a", "text\n");
    PRINTS("print(io.open('none')) print(io.open('/home', 'w'))",
           "nil none: no such file 2\nnil /home: is a directory 21\n");
    PRINTS("print(io.open('a'):write('x')) print(io.open('b', 'w'):read())",
           "nil a: not open for writing 9\nnil b: not open for reading 9\n");
    FAILS("io.open('a', 'rw')", "invalid mode");
    FAILS("io.open('a', '')", "invalid mode");
    FAILS("io.open('a\\0b')", "NUL");
    FAILS("io.open('a'):read('n')", "tonumber()");
    FAILS("io.open('a'):read('x')", "invalid format");
    FAILS("io.open('a'):read(-1)", "negative");
    FAILS("local f = io.open('a') f:close() f:read()", "closed file");
    FAILS("local f = io.open('a') local n = f:lines() f:close() n()", "already closed");
    FAILS("io.open('a').read({})", "io.file expected");
    PRINTS("local n = 0 for k in pairs(io) do n = n + 1 end print(n, io.popen, io.lines)", "1 nil nil\n");
    PRINTS("print(select(3, io.open(('p'):rep(300))))", "36\n");
}

// Written right after what was read ahead, and any mix against the same on a string.
TEST(mixed) {
    setup();
    limit = 1024 * 1024;
    give("/home/a", "abc\n");
    PRINTS("local f = io.open('a', 'r+') f:read() f:write('XY') print(f:seek()) f:seek('set') print(f:read('a'))",
           "6\nabc\nXY\n");
    PRINTS("local f, m, at, ok = io.open('c', 'w+'), '', 0, true math.randomseed(7) "
           "local sizes = {0, 1, 5, 700, 1023, 1024, 1025, 3000, 5000} "
           "for i = 1, 3000 do local k, n = math.random(5), sizes[math.random(#sizes)] "
           "if k < 3 then local r = f:read(n) or '' ok = ok and r == m:sub(at + 1, at + n) at = at + #r "
           "elseif k < 5 then local b = string.char(65 + i % 26):rep(n) if at < 20000 then f:write(b) "
           "m = m:sub(1, at) .. b .. m:sub(at + n + 1) at = at + n end "
           "else at = math.random(0, #m) f:seek('set', at) end "
           "if i % 10 == 0 then ok = ok and f:seek() == at end end f:close() "
           "print(ok, io.open('c'):read('a') == m)", "true true\n");
}

TEST(buffer) {
    setup();
    PRINTS("local f = io.open('a', 'w') for i = 1, 5000 do f:write('0123456789') end f:close()", "");
    CHECK(calls[SOS_CALL_WRITE] == 50);       // 1020 bytes each
    PRINTS("local n = 0 for l in io.open('a'):lines(10) do n = n + 1 end print(n)", "5000\n");
    CHECK(calls[SOS_CALL_READ] <= 50);
    PRINTS("print(#io.open('a'):read('a'))", "50000\n");
    CHECK(calls[SOS_CALL_READ] <= 14);
    // A large file line by line stays small.
    PRINTS("local f = io.open('l', 'w') for i = 1, 30000 do f:write('line ', i, '\\n') end f:close() "
           "local n = 0 for l in io.open('l'):lines() do n = n + #l end print(n)", "288894\n");
    CHECK(most < 60 * 1024);
}

// Never closed by the script.
TEST(forgotten) {
    setup();
    PRINTS("io.open('a', 'w'):write('kept')", "");
    HAS("/home/a", "kept");
    CHECK_EQ(left_open, 1);
    CHECK(!run("io.open('a', 'w'):write('also') error('x')"));
    HAS("/home/a", "also");
    PRINTS("for i = 0, 49 do io.open('f' .. i % 9, 'w'):write(i) end local n = 0 "
           "for i = 0, 8 do n = n + io.open('f' .. i):read('l') end print(n)", "405\n");
    // Lost, and in the way of the next one at once.
    PRINTS("io.open('a', 'w'):write('new') print(io.open('a', 'r+'):read('a'))", "new\n");
    // ... but not those in use.
    PRINTS("local t = {} for i = 1, 6 do t[i] = io.open('f' .. i, 'a') t[i]:write('!') end print(io.open('a')) "
           "for i = 1, 6 do t[i]:write('?') t[i]:close() end print(io.open('f1'):read('a'))",
           "nil a: too many open files 24\n46!?\n");
    PRINTS("local f = io.open('a', 'w') print(io.open('a'))", "nil a: in use by another command 16\n");
    PRINTS("collectgarbage('stop') for i = 1, 20 do io.open('a'):read() end print('ok')", "ok\n");
    PRINTS("do local f <close> = io.open('a', 'w') f:write('x') end print(io.open('a', 'r+'):read('a'))", "x\n");
    CHECK_EQ(left_open, 1);
}

TEST(card_troubles) {
    setup();
    fs_mem_set_capacity(5000);
    PRINTS("print(io.open('a', 'w'):write(('x'):rep(20000)))", "nil a: the card is full 28\n");
    fs_mem_set_capacity(100);
    FAILS("io.open('a', 'w'):write(('x'):rep(900))", "left open: a: ");        // written at the end only
    PRINTS("local f = io.open('a', 'w') f:write(('x'):rep(900)) print(select('#', f:close())) print(f)",
           "3\nfile (closed)\n");
    FAILS("local f <close> = io.open('a', 'w') f:write(('x'):rep(900))", "a: ");
    FAILS("local f <close> = io.open('a', 'w') f:write(('x'):rep(900)) error('mine')", "mine");
    FAILS("io.open('a', 'w'):write(('x'):rep(900)) collectgarbage() io.open('a')", "a: ");
    setup();
    give("/home/a", "abc\n");
    fs_mem_fail_from(FS_MEM_READ, 1, FS_IO);
    PRINTS("print(select(3, io.open('a'):read()))", "5\n");
    fs_mem_fail_from(FS_MEM_READ, 1, FS_IO);
    FAILS("for l in io.open('a'):lines() do print(l) end", "a: ");
    setup();
    fs_mem_fail(FS_MEM_WRITE, 1, FS_IO);        // the others are written all the same
    FAILS("a = io.open('a', 'w') b = io.open('b', 'w') b:write('b') a:write('a')", "left open: b: ");
    HAS("/home/a", "a");
}

TEST(rights_change) {
    setup();
    leave_at = 3;
    PRINTS("io.open('a', 'w'):close() print(select(3, io.open('b', 'w')))", "13\n");
    leave_at = 0;
    ANN.uid = ANN.gid = 1000;
}

#define BUSY "local f = io.open('a', 'w+') for i = 1, 3 do f:write(('ab\\n'):rep(900)) end f:seek('set') " \
             "for l in f:lines() do end f:seek('set') f:read('a') io.open('b', 'w'):write('x') "

TEST(stopped) {
    for (stop_at = 0;; stop_at++) {
        setup();
        unsigned at = stop_at;
        bool ok = run(BUSY);
        if (at && at > asked) {
            CHECK(ok);
            break;
        }
        CHECK(ok || strstr(err, "interrupted"));
    }
    CHECK(stop_at > 10);
    stop_at = 0;
}

TEST(memory_runs_out) {
    unsigned failed = 0;
    for (size_t cap = 24 * 1024; cap < 60 * 1024; cap += 48) {
        setup();
        limit = cap;
        failed += !run(BUSY);
    }
    CHECK(failed > 20);
    limit = 128 * 1024;
}

TEST_MAIN(RUN(write_and_read); RUN(refusals); RUN(mixed); RUN(buffer); RUN(forgotten); RUN(card_troubles);
          RUN(rights_change); RUN(stopped); RUN(memory_runs_out);)
