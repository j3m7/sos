// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/lua/lua_file.c, io.open in Lua, with the real interpreter in a script's 128 KB, over
// src/script/script_files.c and the calls it serves, with the file layer's card in memory. Only the mailbox
// between them is not there.

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"

#include "files/path.h"
#include "fs/fs_mem.h"
#include "lua/lua_file.h"
#include "lua/lua_lfs.h"
#include "lua/lua_os.h"
#include "script/script_core1.h"
#include "script/script_files.h"
#include "script/script_held.h"

#include "holds_count.h"
#include "test.h"

static openfiles_t *files;               // the script's

static fs_cred_t ANN = {.uid = 1000, .gid = 1000};
static unsigned leave_at;                      // she becomes somebody else at that call; 0: never
static char out[8192], err[512];
static size_t out_len;
static uint8_t payload[SCRIPT_REQ_DATA];
static unsigned calls[SOS_CALL_CLOSEDIR + 1];
static unsigned stop_at, asked;                 // Ctrl-C at that call; 0: never
static bool stop;

static script_told_t told = {.job = {.data = payload, .cwd = "/home"}};
script_told_t *script_me = &told;
static const char *why;

static bool at_end;
static uint32_t wrote, uneven;                 // bytes written since the start, and pieces that ended off a sector
bool script_call_at_end(void) { return at_end; }
const char *script_error(void) { return why; }

bool script_path_to(char to[SCRIPT_REQ_PATH_MAX], const char *p) {
    int n = snprintf(to, SCRIPT_REQ_PATH_MAX, "%s%s", *p == '/' ? "" : "/home/", p);
    return n > 0 && n < SCRIPT_REQ_PATH_MAX;
}

static script_held_t held;
static unsigned lists, list_fails_at;           // pages asked for; the one that fails (0: none)
static unsigned list_closes;                    // directories core 0 was told to let go of

script_result_t script_list(const char *path, uint64_t *place, uint32_t *id, const uint8_t **data, uint32_t *len,
                            int64_t *count) {
    if (++asked == stop_at)
        stop = true;
    char whole[SCRIPT_REQ_PATH_MAX];
    CHECK(path_resolve("/", path, whole, sizeof(whole)));       // as serve_list(), script_host.c
    held.who = &ANN;
    int r = ++lists == list_fails_at ? FS_IO : script_held_list(&held, whole, place, id, 0, 0, payload,
                                                              sizeof(payload), len, count);
    why = r == SCRIPT_HELD_FILE_CHANGED ? "changed" : r ? fs_strerror((fs_err_t)r) : NULL;
    *data = payload;
    return r ? SCRIPT_FAILED : SCRIPT_OK;
}

void script_list_close(const char *path) {
    list_closes++;
    char whole[SCRIPT_REQ_PATH_MAX];
    if (held.kind == SCRIPT_HELD_DIR && path_resolve("/", path, whole, sizeof(whole)) && !strcmp(held.path, whole))
        script_held_release(&held);
}

script_result_t script_call(const script_call_t *c, const void *data, size_t len, int32_t *value,
                            const uint8_t **got, uint32_t *got_len) {
    CHECK(len <= SCRIPT_REQ_DATA && c->number < sizeof(calls) / sizeof(calls[0]));
    calls[c->number]++;
    if (++asked == stop_at)
        stop = true;
    if (asked == leave_at)
        ANN.uid = ANN.gid = 1001;
    script_held_release(&held);                 // as held_before(), script_host.c
    if (data != payload)
        memcpy(payload, data, len);
    openfiles_req_t q = {.number = c->number, .len = (uint32_t)len};
    memcpy(q.arg, c->arg, sizeof(q.arg));
    openfiles_ans_t a;
    while (!script_files_serve(&files, &ANN, &q, payload, &a, &why, NULL, NULL)) {}
    CHECK(a.value >= 0 || why);
    *got = payload;
    *got_len = a.len;
    at_end = a.end;
    if (c->number == SOS_CALL_WRITE && a.value > 0) {
        wrote += (uint32_t)a.value;
        uneven += wrote % 512 != 0;
    }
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

static const char *piped[4], *typed[4];         // what comes in, a piece at a time
static unsigned piped_at, typed_at;
static const char REFUSED[] = "refused";         // known by its address: a compiler may give two equal texts one
static bool input_fails;

script_result_t script_stdin(uint32_t want, const uint8_t **data, uint32_t *len) {
    why = "input failed";
    *len = 0;
    if (input_fails)
        return SCRIPT_FAILED;
    const char *s = piped[piped_at] ? piped[piped_at++] : "";
    CHECK(strlen(s) <= want);
    *len = (uint32_t)strlen(s);
    memcpy(payload, s, *len);
    *data = payload;
    return SCRIPT_OK;
}

script_result_t script_ask_here(const char **line, size_t *len) {
    *line = NULL;
    *len = 0;
    if (!typed[0])
        return SCRIPT_FAILED;                   // nobody to ask
    CHECK(typed_at < 4);
    const char *s = typed[typed_at++];
    if (s == REFUSED)
        return SCRIPT_FAILED;
    if (s) {
        *len = strlen(s);
        memcpy(payload, s, *len);
        *line = (const char *)payload;
    }
    return SCRIPT_OK;
}

void script_print(const char *s, size_t len) {
    if (len < sizeof(out) - out_len) {
        memcpy(out + out_len, s, len);
        out_len += len;
        out[out_len] = '\0';
    }
}

static char err_out[512];           // what went to stderr, which is in `out` too, where it came
void script_print_err(const char *s, size_t len) {
    size_t n = strlen(err_out);
    snprintf(err_out + n, sizeof(err_out) - n, "%.*s", (int)len, s);
    script_print(s, len);
}

static int64_t clock_now;                      // 0: not set
static uint32_t chance;
static int left_with;

script_result_t script_time(int64_t *t) { *t = clock_now; return clock_now ? SCRIPT_OK : SCRIPT_FAILED; }
script_result_t script_random(void *to, size_t len) { memcpy(to, &chance, len); chance += chance != 7; return SCRIPT_OK; }

static int leave(lua_State *L, int status) { left_with = status; return luaL_error(L, "left"); }
static uint64_t ran_us(void) { return 1500000; }

static const char *late;                        // a file somebody else makes meanwhile

static int l_late(lua_State *L) {
    (void)L;
    CHECK_EQ(fs_mem_put(late, "", 0), FS_OK);
    return 0;
}

static int libraries(lua_State *L) {
    static const lua_os_ops_t os = {stopped_check, leave, ran_us};
    lua_os_push(L, &os);
    lua_setglobal(L, "os");
    luaL_requiref(L, LUA_GNAME, luaopen_base, 1);
    luaL_requiref(L, LUA_TABLIBNAME, luaopen_table, 1);
    luaL_requiref(L, LUA_STRLIBNAME, luaopen_string, 1);
    luaL_requiref(L, LUA_MATHLIBNAME, luaopen_math, 1);
    lua_file_push(L, stopped_check);
    lua_setglobal(L, "io");
    luaL_requiref(L, "lfs", lua_lfs_open, 1);
    lua_register(L, "print", l_print);
    lua_register(L, "late", l_late);
    return 0;
}

static unsigned left_open;                      // files core 0 closed after the script

// As lua_core1.c's run_job() and then script_host.c's files_end(). True: no error.
static bool run(const char *src) {
    out_len = 0;
    out[0] = err[0] = '\0';
    used = most = left_open = asked = wrote = uneven = lists = 0;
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
    if (!lua_file_end(L, end, sizeof(end)) && ok) {
        ok = false;
        snprintf(err, sizeof(err), "%s", end);
    }
    lua_close(L);
    CHECK_EQ(used, 0);
    script_held_release(&held);
    const char *bad;
    while (script_files_close_one(&files, &bad))
        left_open++;
    CHECK(!files && holds_out == 0 && fs_mem_open_files() == 0);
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
    FAILS("io.open('a'):read('x')", "invalid format");
    FAILS("io.open('a'):read(-1)", "negative");
    FAILS("local f = io.open('a') f:close() f:read()", "closed file");
    FAILS("local f = io.open('a') local n = f:lines() f:close() n()", "already closed");
    FAILS("io.open('a').read({})", "io.file expected");
    PRINTS("local n = 0 for k in pairs(io) do n = n + 1 end print(n, io.popen, io.tmpfile)", "12 nil nil\n");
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
    CHECK(calls[SOS_CALL_WRITE] <= 15);
    PRINTS("local n = 0 for l in io.open('a'):lines(10) do n = n + 1 end print(n)", "5000\n");
    CHECK(calls[SOS_CALL_READ] <= 50);
    PRINTS("print(#io.open('a'):read('a'))", "50000\n");
    CHECK(calls[SOS_CALL_READ] <= 14);
    // A large file line by line stays small.
    PRINTS("local f = io.open('l', 'w') for i = 1, 30000 do f:write('line ', i, '\\n') end f:close() "
           "local n = 0 for l in io.open('l'):lines() do n = n + #l end print(n)", "288894\n");
    CHECK(most < 60 * 1024);
}

// Every piece ends where a sector does, but the last, whatever the script's lengths: the card's layer would
// read a shared sector back.
TEST(pieces) {
    static const unsigned lengths[] = {1, 7, 100, 125, 128, 512, 1000, 1023, 1024, 1025, 3000, 4000, 4096, 5000, 9999};
    char src[256];
    for (unsigned i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
        unsigned n = lengths[i], times = 60000 / n + 1;
        setup();
        snprintf(src, sizeof(src), "local s, f = ('x'):rep(%u), io.open('a', 'w') for i = 1, %u do f:write(s) end "
                 "f:close() print(io.open('a'):seek('end'))", n, times);
        char size[16];
        snprintf(size, sizeof(size), "%u\n", n * times);
        PRINTS(src, size);
        CHECK(uneven <= 1);
        CHECK(calls[SOS_CALL_WRITE] <= 60000 / 4096 + 6);
    }
    // Appended to: the end is asked for once, and only when there is much to write.
    setup();
    give("/home/a", "0123456789");
    PRINTS("local f = io.open('a', 'a') f:write('ab') f:close()", "");
    CHECK_EQ(calls[SOS_CALL_LSEEK], 0);
    PRINTS("local f = io.open('a', 'a') for i = 1, 500 do f:write(('y'):rep(100)) end f:close() "
           "print(io.open('a'):seek('end'))", "50012\n");
    CHECK_EQ(calls[SOS_CALL_LSEEK], 2);
    CHECK(calls[SOS_CALL_WRITE] <= 16);
}

// No request only to learn that there is no more; but a file that grew is read on.
TEST(ends) {
    setup();
    give("/home/a", "one\ntwo\n");
    PRINTS("print(io.open('a'):read('a'))", "one\ntwo\n\n");
    CHECK_EQ(calls[SOS_CALL_READ], 1);
    PRINTS("local n = 0 for l in io.open('a'):lines() do n = n + 1 end print(n)", "2\n");
    CHECK_EQ(calls[SOS_CALL_READ], 1);
    PRINTS("local f = io.open('a', 'a+') print(f:read('a', 'l')) f:write('three') f:seek('cur', -5) print(f:read('a', 'a'))"
           " print(f:read(1), f:read(0), f:read('a'))", "one\ntwo\n nil\nthree \nnil nil \n");
    // A failure after part was read is said, never taken for the end.
    char big[9000];
    memset(big, 'z', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    unsigned said = 0;
    for (unsigned nth = 1; nth < 12; nth++) {
        setup();
        give("/home/a", big);
        fs_mem_fail_from(FS_MEM_READ, nth, FS_IO);
        CHECK(run("local s, why = io.open('a'):read('a') print(s and #s or 'failed')"));
        CHECK(!strcmp(out, "failed\n") || !strcmp(out, "8999\n"));
        said += out[0] == 'f';
        fs_mem_fail(FS_MEM_READ, 0, FS_OK);
    }
    CHECK(said >= 2);
}

// The same reads, writes and moves by chance as with Lua's own io on this computer: the same answers.
#define CHANCE "local io, name, seed = ... math.randomseed(seed) local R = math.random local sum = 0 " \
    "local function note(...) local t = table.pack(...) for i = 1, t.n do local s = tostring(t[i]) " \
    "  for k = 1, #s, 37 do sum = (sum * 31 + s:byte(k)) % 1000003 end sum = (sum * 31 + #s) % 1000003 end end " \
    "local sizes = {1, 5, 60, 300, 1023, 1024, 1025, 2500, 4095, 4096, 4097, 9000} " \
    "local function text() local s = string.char(R(97, 122)):rep(sizes[R(#sizes)]) return R(3) == 1 and s or s .. '\\n' end " \
    "for _, mode in ipairs{'w', 'r+', 'a+', 'w+', 'r', 'a', 'r+'} do local f = assert(io.open(name, mode)) " \
    "  local r, w = mode:find('[r+]'), mode ~= 'r' local last " \
    "  for i = 1, 60 do local k = R(8) " \
    "    if k == 1 then note(f:seek('set', R(0, 20000))) last = nil " \
    "    elseif k == 2 then local at, _, e = f:seek('end', -R(0, 500)) note(at, e) last = nil " \
    "    elseif k == 3 then if last == 'r' or not w then note(f:seek('cur')) end " \
    "    elseif k <= 5 and w then if last == 'r' then f:seek('cur', 0) end last = 'w' for j = 1, R(4) do f:write(text()) end " \
    "    elseif r then if last == 'w' then f:seek('cur', 0) end last = 'r' " \
    "      for j = 1, R(4) do note(f:read(({'l', 'L', 0, 1, 700, 1024, 5000})[R(7)])) end if R(20) == 1 then note(f:read('a')) end end " \
    "    if R(12) == 1 and last ~= 'r' then f:flush() end end f:close() end " \
    "local f = io.open(name) note(f:read('a')) f:close() return sum"

// Numbers, good and bad ones run together, and what each leaves for the next read.
#define NUMBERS "local io, name, seed = ... math.randomseed(seed) local R = math.random local sum = 0 " \
    "local parts = {'0', '1', '12', '0x', '0X1f', '.', '.5', 'e', 'e5', 'E-3', 'p4', '-', '+', ' ', '\\n', '\\t ', 'a', 'f', 'nan', 'inf', " \
    "  '9223372036854775807', '9223372036854775808', ('7'):rep(150), '1e400', 'x', ','} " \
    "local f = assert(io.open(name, 'w')) for i = 1, 400 do f:write(parts[R(#parts)]) end f:close() f = io.open(name) " \
    "for i = 1, 2000 do local v = f:read('n') local rest = f:read(R(0, 1)) " \
    "  local s = tostring(v) .. math.type(v or 0) .. tostring(rest) " \
    "  for k = 1, #s do sum = (sum * 31 + s:byte(k)) % 1000003 end if not rest then break end end f:close() " \
    "f = io.open(name, 'w') f:write('3 4.5 x') f:close() local n = 0 " \
    "for a, b in io.lines(name, 'n', 'n') do n = n + a + (b or 0) end assert(n == 7.5) return sum"

static lua_Integer by_chance(lua_CFunction open_io, const char *name, int seed, const char *script) {
    lua_State *L = lua_newstate(take, NULL, 1);
    lua_pushcfunction(L, libraries);
    CHECK_EQ(lua_pcall(L, 0, 0, 0), LUA_OK);
    if (luaL_loadstring(L, script) != LUA_OK)
        printf("%s\n", lua_tostring(L, -1));
    if (open_io)
        luaL_requiref(L, "own", open_io, 0);
    else
        lua_getglobal(L, "io");
    lua_pushstring(L, name);
    lua_pushinteger(L, seed);
    int r = lua_pcall(L, 3, 1, 0);
    if (r != LUA_OK)
        printf("seed %d: %s\n", seed, lua_tostring(L, -1));
    CHECK_EQ(r, LUA_OK);
    lua_Integer sum = lua_tointeger(L, -1);
    char end[160];
    CHECK(lua_file_end(L, end, sizeof(end)));
    lua_close(L);
    const char *bad;
    while (script_files_close_one(&files, &bad)) {}
    return sum;
}

TEST(as_luas_own) {
    char name[] = "/tmp/sos-lua-file-XXXXXX";
    int fd = mkstemp(name);
    CHECK(fd >= 0);
    close(fd);
    limit = 4096 * 1024;
    for (int seed = 1; seed <= 25; seed++) {
        setup();
        limit = 4096 * 1024;
        lua_Integer own = by_chance(luaopen_io, name, seed, CHANCE), ours = by_chance(NULL, "/home/a", seed, CHANCE);
        if (own != ours)
            printf("seed %d\n", seed);
        CHECK_EQ(ours, own);
    }
    for (int seed = 1; seed <= 100; seed++) {
        setup();
        limit = 4096 * 1024;
        lua_Integer own = by_chance(luaopen_io, name, seed, NUMBERS), ours = by_chance(NULL, "/home/a", seed, NUMBERS);
        if (own != ours)
            printf("numbers, seed %d\n", seed);
        CHECK_EQ(ours, own);
    }
    unlink(name);
    limit = 128 * 1024;
}

static void comes_in(const char *const from_pipe[4], const char *const from_person[4]) {
    memset(piped, 0, sizeof(piped));
    memset(typed, 0, sizeof(typed));
    if (from_pipe)
        memcpy(piped, from_pipe, sizeof(piped));
    if (from_person)
        memcpy(typed, from_person, sizeof(typed));
    piped_at = typed_at = 0;
    input_fails = false;
}
#define L4(...) (const char *const[4]){__VA_ARGS__}

TEST(streams) {
    setup();
    comes_in(L4("one\ntw", "o\n3 rest", "\nend"), L4("never"));
    PRINTS("print(io.read(), io.read('L'), io.read('n'), io.read(2), io.read(0)) print(io.read('a')) print(io.read('a'), io.read())",
           "one two\n 3  r \nest\nend\n nil\n");
    CHECK_EQ(typed_at, 0);                      // nobody is asked after a pipe
    comes_in(L4("a\nb\n"), NULL);
    PRINTS("for l in io.lines() do io.write('[', l, ']') end print(io.read())", "[a][b]nil\n");
    comes_in(NULL, L4("ann", "", "42 x"));
    PRINTS("print(io.read()) print(#io.read()) print(io.read('n', 'l')) print(io.read(), io.stdin:read())",
           "ann\n0\n42  x\nnil nil\n");
    CHECK_EQ(typed_at, 4);                      // the end is not asked for twice
    comes_in(NULL, L4(REFUSED, "later"));
    PRINTS("print(io.read()) print(io.read())", "nil\nlater\n");     // a refusal is not the end
    PRINTS("print(io.stdin, io.stdout, io.stderr) io.write('x') io.flush() io.output('fl') io.write('kept') io.flush() "
           "print(io.close(), io.open('fl'):read('a')) print(io.input())",
           "file (stdin) file (stdout) file (stderr)\nxtrue kept\nfile (stdin)\n");
    FAILS("io.close(nil)", "bad argument #1");
    FAILS("io.lines('none')", ":1: none: no such file");
    comes_in(NULL, NULL);
    PRINTS("print(io.read(), io.read('a'), io.read(5))", "nil  nil\n");
    comes_in(NULL, NULL);
    input_fails = true;
    PRINTS("print(io.read())", "nil stdin: input failed 5\n");
    FAILS("for l in io.lines() do end", "input failed");
    comes_in(NULL, NULL);
    PRINTS("io.write('a', 1, 2.5) io.stdout:write('b'):write('c\\n') io.stderr:write('e\\n') io.stdout:flush() "
           "print(io.stdout:setvbuf('no'), io.type(io.stdout), io.type(5))", "a12.5bc\ne\ntrue file nil\n");
    CHECK_STR(err_out, "e\n");                          // a message, and nothing else is
    FAILS("io.write({})", "bad argument #1");
    FAILS("io.read('x')", "bad argument #1");
    PRINTS("print(io.stdin:close()) print(io.stdout:read()) print(io.stdin:write('x')) print((io.stdin:seek())) "
           "do local f <close> = io.stdin end print(io.type(io.stdin))",
           "nil cannot close standard file\nnil stdout: not open for reading 9\nnil stdin: not open for writing 9\nnil\nfile\n");
    // Another file as the input or the output.
    PRINTS("io.output('a') io.write('x\\ny\\n') io.close() print(io.type(io.output())) print(pcall(io.write, 'z')) "
           "io.output(io.stdout) io.input('a') print(io.read(), io.read(), io.read()) io.close(io.input()) print(pcall(io.read))",
           "closed file\nfalse default output file is closed\nx y nil\nfalse default input file is closed\n");
    PRINTS("for l in io.lines('a') do io.write(l, ';') end local f for l, x in io.lines('a', 1, 1) do io.write(l) end "
           "local n, _, _, h = io.lines('a') print(io.type(h)) while n() do end print(io.type(h), pcall(n))",
           "x;y;xyfile\nclosed file false file is already closed\n");
    PRINTS("for i = 1, 20 do for l in io.lines('a') do break end end print('closed each time')", "closed each time\n");
    FAILS("io.lines('none')", "none: no such file");
    FAILS("io.input('none')", "none: no such file");
    PRINTS("print(io.popen, io.tmpfile)", "nil nil\n");
}

TEST(os_files) {
    setup();
    give("/home/a", "old");
    give("/home/b", "new");
    PRINTS("print(os.rename('b', 'a')) print(os.remove('b')) print(io.open('a'):read('a'))",
           "true\nnil b: no such file 2\nnew\n");
    PRINTS("print(select('#', os.rename('none', 'a')), (select(3, os.rename('none', 'a')))) print(io.open('a'):read('a'))",
           "3 2\nnew\n");
    // One of its own that it lost hold of is not in the way.
    PRINTS("io.open('c', 'w'):write('x') print(os.rename('c', 'd')) io.open('d'):read(1) print(os.remove('d'))",
           "true\ntrue\n");
    PRINTS("local f = io.open('e', 'w') print((select(3, os.remove('e')))) f:close() print(os.remove('e'))", "16\ntrue\n");
    // One it reads is renamed and read on; one it writes isn't.
    PRINTS("local f = io.open('a') io.write(f:read(1)) print(os.rename('a', 'g')) print(f:read('a')) f:close() "
           "f = io.open('g', 'a') print((select(3, os.rename('g', 'a')))) f:close() print(os.rename('g', 'a'))",
           "ntrue\new\n16\ntrue\n");
    CHECK_EQ(fs_mkdir(&ANN, "/home/dir"), FS_OK);
    PRINTS("print(os.remove('dir')) print((select(3, os.remove('dir'))))", "true\n2\n");
    FAILS("os.remove('a\\0b')", "NUL byte");
    PRINTS("print((select(3, os.remove(('x'):rep(300)))), (select(3, os.rename('a', ('x'):rep(300)))))", "36 36\n");
    chance = 5;
    PRINTS("local a, b = os.tmpname(), os.tmpname() print(a, b) assert(io.open(a, 'w')):write('t')",
           "/home/lua_00000005 /home/lua_00000006\n");
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_SYSTEM, "/home/lua_00000005", &st), FS_OK);
    CHECK(st.size == 1 && (st.mode & 0777) == 0600);
    PRINTS("print(os.tmpname()) print(pcall(os.tmpname))",
           "/home/lua_00000007\nfalse unable to generate a unique filename\n");
    leave_at = 1;                               // nobody else's
    CHECK(run("print(os.remove('a'))") && strstr(out, "nil"));
    leave_at = 0;
    ANN.uid = ANN.gid = 1000;
    HAS("/home/a", "new");
}

// Run with LuaFileSystem 1.9.0 on Linux it prints the same, but for the errors' words (tests/lfs_same.lua).
TEST(lfs_as_the_library) {
    static char script[8192];
    FILE *f = fopen(LFS_SCRIPT, "r");
    CHECK(f != NULL);
    size_t n = f ? fread(script, 1, sizeof(script) - 1, f) : 0;
    if (f)
        fclose(f);
    script[n] = '\0';
    CHECK(n > 0 && n < sizeof(script) - 1);
    setup();
    PRINTS(script,
           "true\ntrue\nnil string 17\nnil string 2\n"
           ". .. a b.txt sub\n"
           "file 5 rw-r--r-- 1 true\ndirectory rwxr-xr-x\ntrue file\n"
           "nil cannot obtain information from file 'none' 2\nnil 20\nnil 2\n"
           "invalid attribute name 'nosuch'\ninvalid attribute name '7'\n"
           "cannot open none\ncannot open b.txt\n"
           "function userdata nil true\n. .. true\nclosed directory\nclosed directory\n"
           "nil string 39\nnil string 20\nnil string 2\n"
           "a a/x a/x/y a/x/y/z a/x/y/z/file b.txt sub\n"
           "file nil could not obtain link target 22\ntrue\nnil\n");
}

TEST(lfs_here) {
    setup();
    PRINTS("print(lfs.currentdir()) print(lfs.link, lfs.lock, lfs.touch, lfs.chdir)", "/home\nnil nil nil nil\n");
    PRINTS("print(lfs.mkdir('')) print(lfs.attributes('')) print(pcall(lfs.dir, '')) print(os.remove(''))",
           "nil no such file 2\nnil cannot obtain information from file '': no such file 2\nfalse cannot open : no such file\n"
           "nil : no such file 2\n");
    PRINTS("print((select(3, lfs.mkdir(('x'):rep(300)))))", "36\n");
    FAILS("lfs.dir('a\\0b')", "NUL byte");
    PRINTS("print(lfs.attributes('/', 'mode'))", "directory\n");
    // Many pages, in the memory of one, removed while they are given; each name once.
    for (int i = 0; i < 900; i++) {
        char path[80];
        snprintf(path, sizeof(path), "/home/a-name-of-some-length-%04d", i);
        give(path, "");
    }
    limit = 60 * 1024;
    PRINTS("local n = 0 for f in lfs.dir('.') do n = n + 1 end print(n)", "902\n");
    CHECK(lists > 5);
    PRINTS("local n = 0 for f in lfs.dir('.') do if #f > 2 then n = n + 1 assert(os.remove(f)) end end print(n) "
           "for f in lfs.dir('.') do print(f) end", "900\n.\n..\n");
    limit = 128 * 1024;
    // A loop in a loop, and a loop that adds to its own directory: each name that was there comes once.
    for (int i = 0; i < 400; i++) {
        char path[80];
        snprintf(path, sizeof(path), "/home/a-name-of-some-length-%04d", i);
        give(path, "");
    }
    PRINTS("local n, inner, seen = 0, 0, {} for f in lfs.dir('.') do assert(not seen[f]) seen[f] = true "
           "if #f > 2 and not f:find('^new') then n = n + 1 if n % 20 == 0 then for _ in lfs.dir('/home') do inner = inner + 1 break end "
           "io.open('new' .. n, 'w'):close() end end end print(n, inner)", "400 20\n");
    PRINTS("for f in lfs.dir('.') do if #f > 2 then os.remove(f) end end", "");
    // A loop left early tells core 0 at once, by a break or an error; one that ran to its end has nothing to tell.
    list_closes = 0;
    PRINTS("for f in lfs.dir('.') do end", "");
    CHECK_EQ(list_closes, 0u);
    PRINTS("for f in lfs.dir('.') do break end", "");
    CHECK_EQ(list_closes, 1u);
    PRINTS("print(pcall(function() for f in lfs.dir('.') do error('left', 0) end end))", "false left\n");
    CHECK_EQ(list_closes, 2u);
    // A directory that was left is in nobody's way, closed or not.
    PRINTS("lfs.mkdir('d') local _, d = lfs.dir('d') print(d:next()) print(lfs.rmdir('d')) "
           "lfs.mkdir('d') for f in lfs.dir('d') do break end print(lfs.rmdir('d'))", ".\ntrue\ntrue\n");
    for (int i = 0; i < 300; i++) {
        char path[80];
        snprintf(path, sizeof(path), "/home/a-name-of-some-length-%04d", i);
        give(path, "");
    }
    // Cut short is said, not taken for the end; and it stays ended.
    list_fails_at = 2;
    PRINTS("local it, d = lfs.dir('.') local ok, why repeat ok, why = pcall(it, d) until not ok print(why) print(pcall(it, d))",
           "cannot read /home/.: the card failed a read or write (sd shows the counts)\nfalse bad argument #1 to '?' (closed directory)\n");
    list_fails_at = 0;
    stop_at = 2;
    FAILS("for f in lfs.dir('.') do end", "interrupted");
    stop_at = 0;
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/home", 0700), FS_OK);
    leave_at = 1;
    CHECK(run("print((select(3, lfs.attributes('x')))) print(pcall(lfs.dir, '.'))"));
    CHECK(strstr(out, "13\nfalse") != NULL);
    leave_at = 0;
    ANN.uid = ANN.gid = 1000;
    // An empty directory is looked at again by the next listing.
    PRINTS("lfs.mkdir('q') for f in lfs.dir('q') do end", "");
    late = "/home/q/new";
    PRINTS("for f in lfs.dir('q') do end late() for f in lfs.dir('q') do print(f) end", ".\n..\nnew\n");
    // Memory that runs out at any place, and the loop gone on with after it: each name once, all of them.
    setup();
    for (int i = 0; i < 400; i++) {
        char path[80];
        snprintf(path, sizeof(path), "/home/%0*d", i % 7 == 0 || i > 200 ? 40 : 4, i);
        give(path, "");
    }
    unsigned ran_out = 0;
    for (limit = 24 * 1024; limit < 60 * 1024; limit += 128) {
        if (run("local it, d = lfs.dir('.') local n, sum, failed = 0, 0, 0 while true do "
                "local ok, f = pcall(it, d) if not ok then assert(f == 'not enough memory') failed = failed + 1 keep = nil assert(failed < 9) "
                "elseif not f then break elseif f ~= '.' and f ~= '..' then n = n + 1 sum = sum + tonumber(f) "
                "if n == 1 then keep = {} pcall(function() while true do keep[#keep + 1] = ('k'):rep(500) .. #keep end end) "
                "keep[#keep] = nil end end end print(n, sum, failed > 0)")) {
            CHECK(!strncmp(out, "400 79800 ", 10));
            ran_out += strstr(out, "true") != NULL;
        } else if (!strstr(err, "not enough memory")) {
            CHECK(limit < 28 * 1024 && strstr(err, "assertion failed"));       // too little for any page
        }
    }
    CHECK(ran_out > 20);
    limit = 128 * 1024;
}

TEST(os_rest) {
    setup();
    clock_now = 0;
    FAILS("os.time()", "the clock isn't set");
    FAILS("os.date()", "the clock isn't set");
    clock_now = 1750000000;                     // 2025-06-15 15:06:40
    PRINTS("print(os.time(), os.date('!%H:%M'), os.clock(), os.difftime(5, 3))", "1750000000 15:06 1.5 2.0\n");
    PRINTS("print(os.date()) print(os.date('%c', 0))", "Sun Jun 15 15:06:40 2025\nThu Jan  1 00:00:00 1970\n");
    strcpy(script_job.tz_name, "America/Los_Angeles");
    strcpy(script_job.tz_rule, "PST8PDT,M3.2.0,M11.1.0");
    PRINTS("print(os.date('%H:%M %Z'), os.date('!%H'), os.date('*t').hour, os.date('*t').isdst)", "08:06 PDT 15 8 true\n");
    PRINTS("local t = {year = 2024, month = 14, day = 1, hour = 25} print(os.time(t), t.year, t.month, t.day, t.hour, t.isdst)",
           "1738486800 2025 2 2 1 false\n");
    PRINTS("for i = 1, 40 do local t = os.time() + i * 799999 assert(os.time(os.date('*t', t)) == t) end", "");
    script_job.tz_name[0] = '\0';
    FAILS("os.date('%Q')", "invalid conversion");
    FAILS("os.time({year = 2024})", "missing in date table");
    PRINTS("print(os.getenv('HOME'), os.getenv('USER'), os.getenv('PATH'))", "nil nil nil\n");
    strcpy(script_job.home, "/home/ann");
    PRINTS("print(os.getenv('HOME'), os.getenv('USER'), os.getenv('PATH'))", "/home/ann ann nil\n");
    script_job.home[0] = '\0';
    PRINTS("print(os.setlocale(), os.setlocale('C'), os.setlocale('', 'time'), os.setlocale('de'))", "C C C nil\n");
    PRINTS("print(os.execute()) print(os.execute('ls'))", "false\nnil exit 127\n");
    static const struct { const char *how; int status; } ends[] = {{"", 0}, {"true", 0}, {"false", 1}, {"7, true", 7}};
    for (unsigned i = 0; i < 4; i++) {
        char src[40];
        snprintf(src, sizeof(src), "os.exit(%s)", ends[i].how);
        left_with = -1;
        FAILS(src, "left");
        CHECK_EQ(left_with, ends[i].status);
    }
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
    // One that an error hid is said at the end, whatever became of the error.
    FAILS("pcall(function() local f <close> = io.open('a', 'w') f:write(('x'):rep(900)) error('mine') end)", "a: ");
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

TEST_MAIN(RUN(write_and_read); RUN(refusals); RUN(mixed); RUN(buffer); RUN(pieces); RUN(ends); RUN(as_luas_own); RUN(streams); RUN(os_files); RUN(os_rest);
          RUN(lfs_as_the_library); RUN(lfs_here);
          RUN(forgotten); RUN(card_troubles);
          RUN(rights_change); RUN(stopped); RUN(memory_runs_out);)
