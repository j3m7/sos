// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/lua/lua_stdin.c: sos.stdin's table, read() passed through and lines() over
// it, with a real Lua state and a fake read that hands out chunks (lines split across them, a
// "\r\n", a last line without "\n") and can fail partway.

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"

#include "lua/lua_stdin.h"
#include "test.h"

static const char *const *chunks;   // what read() hands out, one per call; NULL ends
static int next_chunk;
static bool fail_at_end;            // the end is a failure (nil, "input failed")

static int fake_read(lua_State *L) {
    lua_Integer n = luaL_optinteger(L, 1, 4096);
    CHECK(n >= 1 && n <= 4096);
    const char *c = chunks[next_chunk];
    if (!c) {
        lua_pushnil(L);
        if (!fail_at_end)
            return 1;
        lua_pushstring(L, "input failed");
        return 2;
    }
    next_chunk++;
    lua_pushstring(L, c);
    return 1;
}

// sos.lines's chunk reader (#698) over a fake file: `file` (or, with gen_size, a generated one:
// 64-byte lines), `file_id` its inode. Its mark (script_file_mark_t) is that, generation 3, its
// size and time 5. After `replace_after` chunks the file changes as `replace_how` says: another
// inode (renamed over it), another generation, another time (rewritten in place), or 4096 bytes
// more and another time (appended to). It is checked by script_held.c's rules; `stale_expects`
// counts chunks whose expected mark isn't the one the previous chunk gave. `missing`: no such
// file.
static const char *file;
static size_t gen_size;
static uint32_t file_id;
static int chunk_calls, replace_after;
static enum { REPLACE_INO, REPLACE_GEN, REPLACE_TIME, REPLACE_APPEND } replace_how;
static bool missing, appended;
static script_file_mark_t last_mark;
static int stale_expects;

static script_file_mark_t fake_mark(void) {
    bool after = replace_after && chunk_calls > replace_after;
    if (after && replace_how == REPLACE_INO)
        file_id = 99;
    if (after && replace_how == REPLACE_APPEND && !appended) {
        gen_size += 4096;
        appended = true;
    }
    size_t size = gen_size ? gen_size : file ? strlen(file) : 0;
    bool redated = after && (replace_how == REPLACE_TIME || replace_how == REPLACE_APPEND);
    return (script_file_mark_t){file_id, after && replace_how == REPLACE_GEN ? 4 : 3,
                             (uint32_t)size, redated ? 6 : 5, 0, 0};    // owner, mode: none compared
}

static char gen_byte(size_t off) {
    return off % 64 == 63 ? '\n' : (char)('a' + off / 64 % 26);
}

// The fake file's bytes at `off`, checked against `expect` (all 0: none): 0 and up to 4096 bytes
// in buf and its mark in *mark, or -1 and why in *err.
static int fake_bytes(lua_Integer off, const script_file_mark_t *expect, char *buf, size_t *n,
                      script_file_mark_t *mark, const char **err) {
    chunk_calls++;
    if (missing) {
        *err = "no such file";
        return -1;
    }
    static const script_file_mark_t none;
    *mark = fake_mark();
    bool check = memcmp(expect, &none, sizeof(none)) != 0;
    if (check && memcmp(expect, &last_mark, sizeof(last_mark)))
        stale_expects++;
    last_mark = *mark;
    if (check && (expect->ino != mark->ino || expect->gen != mark->gen ||
                  mark->size < expect->size ||
                  (mark->size == expect->size && mark->mtime != expect->mtime))) {
        *err = "the file was replaced or cut while being read";
        return -1;
    }
    size_t size = gen_size ? gen_size : strlen(file);
    *n = (size_t)off >= size ? 0 : size - (size_t)off < 4096 ? size - (size_t)off : 4096;
    for (size_t i = 0; i < *n; i++)
        buf[i] = gen_size ? gen_byte((size_t)off + i) : file[off + (lua_Integer)i];
    return 0;
}

static int fake_chunk(lua_State *L) {
    const char *path = luaL_checkstring(L, 1);
    lua_Integer off = luaL_checkinteger(L, 2);
    script_file_mark_t expect = lua_mark_check(L, 3), mark;
    CHECK(!strcmp(path, "/f.txt"));
    char buf[4096];
    size_t n;
    const char *err;
    if (fake_bytes(off, &expect, buf, &n, &mark, &err) < 0) {
        lua_pushnil(L);
        lua_pushstring(L, err);
        return 2;
    }
    lua_pushlstring(L, buf, n);
    lua_mark_push(L, &mark);
    return 3;
}

// sos.read's raw chunk (lua_read_chunk_fn): the path at 1, the bytes in a static buffer.
static int fake_range_chunk(lua_State *L, uint32_t off, script_file_mark_t *mark,
                            const char **data, size_t *len) {
    CHECK(!strcmp(luaL_checkstring(L, 1), "/f.txt"));
    static char buf[4096];
    const char *err;
    script_file_mark_t expect = *mark;
    static const script_file_mark_t none, fresh = {.mode = SCRIPT_MARK_FRESH};
    CHECK(memcmp(&expect, &none, sizeof(none)));    // a range's first chunk says so (#1674)
    if (!memcmp(&expect, &fresh, sizeof(fresh)))
        expect = none;
    if (fake_bytes(off, &expect, buf, len, mark, &err) < 0) {
        lua_pushnil(L);
        lua_pushstring(L, err);
        return -1;
    }
    *data = buf;
    return 0;
}

static int fake_whole(lua_State *L) {
    lua_pushstring(L, "WHOLE");
    return 1;
}

// An allocator that keeps the peak: mem_mark() starts a measurement, mem_peak() is how far
// above the mark the heap went since.
static size_t heap_now, heap_peak;
static size_t heap_taken;                       // all that was ever allocated: what is copied shows

static void *count_alloc(void *ud, void *p, size_t osize, size_t nsize) {
    (void)ud;
    if (p)
        heap_now -= osize;
    if (!nsize) {
        free(p);
        return NULL;
    }
    void *q = realloc(p, nsize);
    if (q) {
        heap_now += nsize;
        heap_taken += nsize;
    } else if (p)
        heap_now += osize;
    if (heap_now > heap_peak)
        heap_peak = heap_now;
    return q;
}

static size_t heap_mark;

static int mem_mark(lua_State *L) {
    (void)L;
    heap_mark = heap_peak = heap_now;
    return 0;
}

static int mem_peak(lua_State *L) {
    lua_pushinteger(L, (lua_Integer)(heap_peak - heap_mark));
    return 1;
}

// Run `code` with sos.stdin set up over `in`; the result is the global `out` as a string (or the
// error message when it raised one, with *raised set).
static char result[512];
static const char *run(const char *code, const char *const *in, bool fails, bool *raised) {
    chunks = in;
    next_chunk = 0;
    fail_at_end = fails;
    heap_now = heap_peak = heap_taken = 0;
    lua_State *L = lua_newstate(count_alloc, NULL, 0);
    lua_register(L, "mem_mark", mem_mark);
    lua_register(L, "mem_peak", mem_peak);
    luaL_requiref(L, LUA_GNAME, luaopen_base, 1);
    luaL_requiref(L, LUA_STRLIBNAME, luaopen_string, 1);
    luaL_requiref(L, LUA_TABLIBNAME, luaopen_table, 1);
    lua_pop(L, 3);
    lua_newtable(L);
    lua_stdin_push(L, fake_read);
    lua_setfield(L, -2, "stdin");
    lua_lines_push(L, fake_chunk);
    lua_setfield(L, -2, "lines");
    lua_read_push(L, fake_whole, fake_range_chunk);
    lua_setfield(L, -2, "read");
    lua_setglobal(L, "sos");
    int r = luaL_dostring(L, code);
    *raised = r != LUA_OK;
    if (*raised)
        snprintf(result, sizeof(result), "%s", lua_tostring(L, -1));
    else {
        lua_getglobal(L, "out");
        snprintf(result, sizeof(result), "%s", lua_tostring(L, -1) ? lua_tostring(L, -1) : "(nil)");
    }
    lua_close(L);
    return result;
}

static const char *const lines_code =
    "local t = {} for l in sos.stdin.lines() do t[#t + 1] = '[' .. l .. ']' end "
    "out = table.concat(t)";

TEST(lines_join_chunks_and_keep_the_last_line) {
    static const char *const in[] = {"ab", "c\nde", "f\n\ng\r\n", "last", NULL};
    bool raised;
    CHECK(!strcmp(run(lines_code, in, false, &raised), "[abc][def][][g\r][last]"));
    CHECK(!raised);
    static const char *const none[] = {NULL};
    CHECK(!strcmp(run("out = tostring(sos.stdin.lines()())", none, false, &raised), "nil"));
}

TEST(read_passes_through_and_ends_with_nil) {
    static const char *const in[] = {"xyz", NULL};
    bool raised;
    CHECK(!strcmp(run("local a = sos.stdin.read(10) local b = sos.stdin.read() "
                      "out = a .. tostring(b)", in, false, &raised), "xyznil"));
    static const char *const empty[] = {NULL};
    CHECK(!strcmp(run("local s, e = sos.stdin.read() out = tostring(s) .. ',' .. tostring(e)",
                      empty, true, &raised), "nil,input failed"));
}

// A failed input raises from lines(): the loop doesn't end as if the data were complete.
TEST(lines_raise_when_the_input_failed) {
    static const char *const in[] = {"one\ntw", NULL};
    bool raised;
    const char *r = run(lines_code, in, true, &raised);
    CHECK(raised);
    CHECK(strstr(r, "input failed") != NULL);
}

static const char *run_file(const char *code, const char *content, bool *raised) {
    static const char *const none[] = {NULL};
    file = content;
    gen_size = 0;
    file_id = 7;
    chunk_calls = replace_after = stale_expects = 0;
    replace_how = REPLACE_INO;
    missing = appended = false;
    memset(&last_mark, 0, sizeof(last_mark));
    return run(code, none, false, raised);
}

static const char *const flines_code =
    "local t = {} for l in sos.lines('/f.txt') do t[#t + 1] = '[' .. l .. ']' end "
    "out = table.concat(t)";

// sos.lines (#698): stdin's line rules, over chunks; an empty file has none.
TEST(file_lines_follow_the_line_rules) {
    bool raised;
    CHECK(!strcmp(run_file(flines_code, "abc\ndef\n\ng\r\nlast", &raised), "[abc][def][][g\r][last]"));
    CHECK(!raised);
    CHECK(!strcmp(run_file(flines_code, "", &raised), ""));
    CHECK(!raised);
    CHECK(!strcmp(run_file(flines_code, "one\n", &raised), "[one]"));
    // Lines across chunk boundaries: 4095 x's, then "\n", then a line that starts a chunk.
    static char big[4096 + 8];
    memset(big, 'x', 4095);
    strcpy(big + 4095, "\nyz");
    CHECK(!strcmp(run_file("local t = {} for l in sos.lines('/f.txt') do t[#t + 1] = #l end "
                           "out = table.concat(t, ',')", big, &raised), "4095,2"));
}

TEST(file_lines_raise_on_a_missing_file_a_long_line_and_a_bad_path) {
    bool raised;
    missing = true;
    file = "";
    static const char *const none[] = {NULL};
    const char *r = run(flines_code, none, false, &raised);
    CHECK(raised && strstr(r, "/f.txt: no such file"));
    missing = false;
    static char longline[LUA_LINE_CAP + 5000];
    memset(longline, 'y', sizeof(longline) - 1);
    longline[sizeof(longline) - 1] = '\0';
    char tail[LUA_LINE_CAP + 5100];
    snprintf(tail, sizeof(tail), "%s\nafter\n", longline);
    r = run_file(flines_code, tail, &raised);
    CHECK(raised && strstr(r, "a line longer than 16384 bytes"));
    r = run_file("sos.lines(3)", "", &raised);
    CHECK(raised && strstr(r, "string expected"));
}

// Replaced between chunks: an error, and no line holds bytes of both files.
TEST(file_lines_refuse_a_file_replaced_midway) {
    bool raised;
    file = NULL;
    run_file("", "", &raised);                  // reset the counters
    gen_size = 3 * 4096;
    file_id = 7;
    replace_after = 2;
    static const char *const none[] = {NULL};
    const char *r = run("n = 0 for l in sos.lines('/f.txt') do assert(#l == 63) n = n + 1 end",
                        none, false, &raised);
    CHECK(raised && strstr(r, "replaced or cut"));
}

// The whole mark goes from chunk to chunk (#1270), both of its integers: another generation, or
// another time, is refused too.
TEST(file_lines_carry_the_whole_mark) {
    static const char *const none[] = {NULL};
    for (int how = REPLACE_GEN; how <= REPLACE_TIME; how++) {
        bool raised;
        file = NULL;
        run_file("", "", &raised);
        gen_size = 3 * 4096;
        replace_after = 2;
        replace_how = how;
        const char *r = run("n = 0 for l in sos.lines('/f.txt') do n = n + 1 end", none, false,
                            &raised);
        CHECK(raised && strstr(r, "replaced or cut"));
    }
}

// Appended to between chunks: read on, through sos.lines and through sos.read's range, each
// chunk carrying the previous one's mark (the append's), not the first's.
TEST(an_append_between_chunks_is_read_on) {
    static const char *const none[] = {NULL};
    bool raised;
    file = NULL;
    run_file("", "", &raised);
    gen_size = 3 * 4096;
    replace_after = 1;
    replace_how = REPLACE_APPEND;
    const char *r = run("n = 0 for l in sos.lines('/f.txt') do n = n + 1 end out = n", none,
                        false, &raised);
    CHECK(!raised);
    CHECK(!strcmp(r, "256"));                   // 4 x 4096 bytes of 64-byte lines
    CHECK_EQ(stale_expects, 0);
    run_file("", "", &raised);
    gen_size = 3 * 4096;
    replace_after = 1;
    replace_how = REPLACE_APPEND;
    r = run("out = #sos.read('/f.txt', 0, 32768)", none, false, &raised);
    CHECK(!raised);
    CHECK(!strcmp(r, "16384"));
    CHECK_EQ(stale_expects, 0);
}

// A file far larger than a script's memory, in constant memory: 1 MB of 64-byte lines.
TEST(file_lines_read_a_big_file_in_constant_memory) {
    bool raised;
    run_file("", "", &raised);
    gen_size = 1 << 20;
    file_id = 7;
    static const char *const none[] = {NULL};
    const char *r = run("local n, most = 0, 0 "
                        "for l in sos.lines('/f.txt') do n = n + 1 "
                        "  if #l ~= 63 then error('bad line') end "
                        "  local kb = collectgarbage('count') if kb > most then most = kb end end "
                        "out = n .. (most < 256 and ' flat' or (' grew to ' .. most .. ' KB'))",
                        none, false, &raised);
    CHECK(!raised);
    CHECK(!strcmp(r, "16384 flat"));
    CHECK_EQ(chunk_calls, (1 << 20) / 4096 + 1);
}

// Lines of 0 to 300 bytes over 20 chunks, the last without its "\n". Each comes back whole, from a
// file, and from stdin in pieces of other sizes.
TEST(lines_of_every_length_come_back_whole) {
    static char text[20 * 4096 + 1];
    size_t at = 0;
    for (unsigned n = 0; at < sizeof(text) - 1; n++) {
        for (unsigned k = 0; k < n * 37 % 301 && at < sizeof(text) - 1; k++)
            text[at++] = (char)('a' + (n + k) % 26);
        if (at < sizeof(text) - 1)
            text[at++] = '\n';
    }
    text[at - 1] = 'z';
    static char piece[256][1024];
    static const char *in[257];
    size_t off = 0;
    int pieces = 0;
    for (; off < at; pieces++) {
        CHECK(pieces < 256);
        size_t n = (size_t)(pieces * 211 % 1000 + 1);
        if (n > at - off)
            n = at - off;
        memcpy(piece[pieces], text + off, n);
        piece[pieces][n] = '\0';
        in[pieces] = piece[pieces];
        off += n;
    }
    in[pieces] = NULL;
    file = text;
    file_id = 7;
    gen_size = 0;
    chunk_calls = replace_after = 0;
    missing = false;
    bool raised;
    const char *r = run("local a, b = {}, {} for l in sos.lines('/f.txt') do a[#a + 1] = l end "
                        "for l in sos.stdin.lines() do b[#b + 1] = l end "
                        "local whole = {} for i = 0, 19 do "
                        "  whole[#whole + 1] = sos.read('/f.txt', i * 4096, 4096) end "
                        "whole = table.concat(whole) "
                        "out = tostring(table.concat(a, '\\n') == whole) .. "
                        "  tostring(table.concat(b, '\\n') == whole)", in, false, &raised);
    CHECK(!raised);
    CHECK(!strcmp(r, "truetrue"));
}

// Going through a file copies each byte a few times, not the rest of its chunk at every line.
TEST(file_lines_copy_no_more_than_they_give) {
    bool raised;
    run_file("", "", &raised);
    gen_size = 1 << 20;
    file_id = 7;
    static const char *const none[] = {NULL};
    const char *r = run("local n = 0 for l in sos.lines('/f.txt') do n = n + 1 end out = n", none,
                        false, &raised);
    CHECK(!raised);
    CHECK(!strcmp(r, "16384"));
    CHECK(heap_taken < 8u << 20);               // 2.6 MB; 35 with a copy at every line
}

// sos.read(path, offset [, n]) (#698), over a generated 10000-byte file.
static const char *run_gen(const char *code, size_t size, int replace, bool *raised) {
    run_file("", "", raised);
    gen_size = size;
    file_id = 7;
    chunk_calls = 0;
    replace_after = replace;
    static const char *const none[] = {NULL};
    return run(code, none, false, raised);
}

TEST(read_ranges) {
    bool raised;
    CHECK(!strcmp(run_gen("out = sos.read('/f.txt')", 10000, 0, &raised), "WHOLE"));
    // 10 bytes from 60: "aaa\nbbbbbb" (line 0 is a's, its "\n" at 63).
    CHECK(!strcmp(run_gen("out = sos.read('/f.txt', 60, 10)", 10000, 0, &raised),
                  "aaa\nbbbbbb"));
    // A chunk starts at the offset: 20 bytes from 4090 is one request (line 63's "\n", then
    // line 64's m's).
    CHECK(!strcmp(run_gen("local s = sos.read('/f.txt', 4090, 20) out = #s .. ':' .. "
                          "s:sub(6, 7)", 10000, 0, &raised), "20:\nm"));
    CHECK_EQ(chunk_calls, 1);
    // 5000 bytes from 100: two requests, joined at the right place (byte 4196 is line 65's).
    CHECK(!strcmp(run_gen("local s = sos.read('/f.txt', 100, 5000) out = #s .. ':' .. "
                          "s:sub(4097, 4097)", 10000, 0, &raised), "5000:n"));
    CHECK_EQ(chunk_calls, 2);
    // The default n: the rest of the file (under 32 KB); at and past the end: "".
    CHECK(!strcmp(run_gen("out = #sos.read('/f.txt', 1000)", 10000, 0, &raised), "9000"));
    CHECK(!strcmp(run_gen("out = '[' .. sos.read('/f.txt', 10000) .. ']'", 10000, 0, &raised),
                  "[]"));
    CHECK(!strcmp(run_gen("out = '[' .. sos.read('/f.txt', 50000, 5) .. ']'", 10000, 0,
                          &raised), "[]"));
    // n 0: "" after one request (which would say "no such file").
    CHECK(!strcmp(run_gen("out = '[' .. sos.read('/f.txt', 5, 0) .. ']'", 10000, 0, &raised),
                  "[]"));
    CHECK_EQ(chunk_calls, 1);
    // At most 32 KB however much is asked for or there is.
    CHECK(!strcmp(run_gen("out = #sos.read('/f.txt', 0)", 200000, 0, &raised), "32768"));
    CHECK_EQ(chunk_calls, 8);
    const char *r = run_gen("sos.read('/f.txt', 0, 32769)", 10000, 0, &raised);
    CHECK(raised && strstr(r, "bad argument #3"));
    r = run_gen("sos.read('/f.txt', -1)", 10000, 0, &raised);
    CHECK(raised && strstr(r, "bad argument #2"));
    r = run_gen("sos.read('/f.txt', 1.5)", 10000, 0, &raised);
    CHECK(raised && strstr(r, "bad argument #2"));
    r = run_gen("sos.read({}, 0)", 10000, 0, &raised);
    CHECK(raised && strstr(r, ":1: bad argument #1 to 'read' (string expected, got table)"));
    r = run_gen("sos.read('/f.txt', 0, 32769)", 10000, 0, &raised);
    CHECK(raised && strstr(r, ":1: bad argument #3 to 'read' (from 0 to 32768 bytes)"));
}

// A whole 32 KB range costs twice its size at most (the buffer, then the string): no pieces
// waiting for the collector, so it fits the script's 128 KB with room to spare.
TEST(read_range_memory_is_twice_n_at_most) {
    bool raised;
    const char *r = run_gen("collectgarbage() collectgarbage('stop') mem_mark() "
                            "local s = sos.read('/f.txt', 0) local p = mem_peak() "
                            "out = #s .. (p <= 2 * 32768 + 512 and ' ok' or (' peak ' .. p))",
                            200000, 0, &raised);
    CHECK(!raised);
    CHECK(!strcmp(r, "32768 ok"));
}

TEST(read_range_failures_return_nil_and_why) {
    bool raised;
    // Replaced between two chunks of one range: nil and why, not a spliced string.
    CHECK(!strcmp(run_gen("local s, e = sos.read('/f.txt', 0, 12000) "
                          "out = tostring(s) .. ',' .. e", 20000, 1, &raised),
                  "nil,the file was replaced or cut while being read"));
    // Rewritten in place (#1270): the mark's time differs, the same answer.
    static const char *const none[] = {NULL};
    run_file("", "", &raised);
    gen_size = 20000;
    replace_after = 1;
    replace_how = REPLACE_TIME;
    CHECK(!strcmp(run("local s, e = sos.read('/f.txt', 0, 12000) out = tostring(s) .. ',' .. e",
                      none, false, &raised),
                  "nil,the file was replaced or cut while being read"));
    run_file("", "", &raised);
    missing = true;
    CHECK(!strcmp(run("local s, e = sos.read('/f.txt', 0) out = tostring(s) .. ',' .. e", none,
                      false, &raised), "nil,no such file"));
    missing = false;
}

TEST_MAIN(
    RUN(read_ranges);
    RUN(read_range_memory_is_twice_n_at_most);
    RUN(read_range_failures_return_nil_and_why);
    RUN(file_lines_follow_the_line_rules);
    RUN(file_lines_raise_on_a_missing_file_a_long_line_and_a_bad_path);
    RUN(file_lines_refuse_a_file_replaced_midway);
    RUN(file_lines_carry_the_whole_mark);
    RUN(an_append_between_chunks_is_read_on);
    RUN(lines_of_every_length_come_back_whole);
    RUN(file_lines_copy_no_more_than_they_give);
    RUN(file_lines_read_a_big_file_in_constant_memory);
    RUN(lines_join_chunks_and_keep_the_last_line);
    RUN(read_passes_through_and_ends_with_nil);
    RUN(lines_raise_when_the_input_failed);
)
