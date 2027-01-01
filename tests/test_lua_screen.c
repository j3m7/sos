// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for sos.screen without the shell: its Lua side (src/lua/lua_screen.c) in a real Lua
// state, over a core 0 made of the real rows and keys (src/script/script_screen_view.c) instead of
// requests, and the rows as the frame driver gets them rendered.

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"

#include "edit/screen.h"
#include "files/openfiles_abi.h"
#include "lua/lua_screen.h"
#include "script/script_screen_view.h"
#include "shell/keys.h"
#include "test.h"

// --- core 0, as the requests reach it ------------------------------------------------------------

static lsv_t view;
static int rows = 24, cols = 80;
static const char *open_why;            // the open is refused with this
static int opens, draws, frames, closes, key_asks;
static size_t last_draw_len;
static uint32_t last_ms;
static const char *key_why;             // the key request fails with this
static int key_rows;                    // the size a key answer gives, when not 0 (a resize)

static int fake_open(int *r, int *c, const char **why) {
    opens++;
    if (open_why) {
        *why = open_why;
        return -1;
    }
    *r = rows;
    *c = cols;
    return 0;
}

static int fake_draw(const uint8_t *data, size_t len, const char **why) {
    draws++;
    last_draw_len = len;
    CHECK(len <= SOS_SCREEN_DATA);
    bool end;
    if (lsv_draw(&view, data, len, rows, cols, &end)) {
        *why = "refused";
        return -1;
    }
    frames += end;
    return 0;
}

static int fake_key(uint32_t ms, uint32_t *keys, int *r, int *c, const char **why) {
    key_asks++;
    last_ms = ms;
    *r = key_rows ? key_rows : rows;
    *c = cols;
    if (key_why) {
        *why = key_why;
        return -1;
    }
    return lsv_take(&view, keys, SOS_SCREEN_KEYS_MAX);
}

static void fake_close(void) {
    closes++;
}

static const lua_screen_ops_t ops = {fake_open, fake_draw, fake_key, fake_close};

static void reset(void) {
    lsv_free(&view);
    memset(&view, 0, sizeof(view));
    rows = 24;
    cols = 80;
    open_why = key_why = NULL;
    key_rows = 0;
    opens = draws = frames = closes = key_asks = 0;
}

// An allocator that leaves new memory dirty, as a heap that was used before does: word k of an n-word
// block holds n - k, so the last words of a block are small and fall in order (1, 2, ...).
static bool dirty;
static void *dirty_alloc(void *ud, void *ptr, size_t osize, size_t nsize) {
    (void)ud;
    if (nsize == 0) {
        free(ptr);
        return NULL;
    }
    size_t old = ptr ? osize : 0;
    uint8_t *p = realloc(ptr, nsize);
    if (p && nsize > old) {
        size_t n = nsize / 4;
        for (size_t k = (old + 3) / 4; k < n; k++) {
            uint32_t v = (uint32_t)(n - k);
            memcpy(p + 4 * k, &v, 4);
        }
    }
    return p;
}

// Run `code` with sos.screen as `screen`. The result is the global `out` as a string, or
// "raised: <message>".
static char result[1024];
static const char *run(const char *code) {
    lua_State *L = dirty ? lua_newstate(dirty_alloc, NULL, 0) : luaL_newstate();
    luaL_requiref(L, LUA_GNAME, luaopen_base, 1);
    luaL_requiref(L, LUA_STRLIBNAME, luaopen_string, 1);
    luaL_requiref(L, LUA_TABLIBNAME, luaopen_table, 1);
    lua_pop(L, 3);
    lua_screen_push(L, &ops);
    lua_setglobal(L, "screen");
    if (luaL_dostring(L, code) != LUA_OK) {
        snprintf(result, sizeof(result), "raised: %s", lua_tostring(L, -1));
    } else {
        lua_getglobal(L, "out");
        const char *out = lua_tostring(L, -1);
        snprintf(result, sizeof(result), "%s", out ? out : "(nil)");
    }
    lua_close(L);
    return result;
}

// Row r (from 0) as the frame driver would send it, after its positioning and erase.
static char shown[SCREEN_ROW_BYTES];
static const char *row(int r, int width) {
    size_t n = lsv_render(&view, r, width, shown);
    CHECK(n <= SCREEN_ROW_BYTES_FOR(width));
    char head[16];
    size_t start = screen_row_start(r, head);    // (its NUL would land in the row)
    shown[n] = '\0';
    return shown + start;
}

// --- tests ---------------------------------------------------------------------------------------

TEST(open_gives_the_size_and_close_gives_it_back) {
    reset();
    rows = 30;
    cols = 100;
    CHECK(!strcmp(run("local s = screen.open() local r, c = s:size() s:close() "
                      "out = r .. 'x' .. c .. ' ' .. tostring(s)"),
                  "30x100 screen (closed)"));
    CHECK_EQ(opens, 1);
    CHECK_EQ(closes, 1);
    // Closed twice: once.
    reset();
    run("local s = screen.open() s:close() s:close()");
    CHECK_EQ(closes, 1);
}

TEST(a_refused_open_is_nil_and_why) {
    reset();
    open_why = "nobody to ask: the script runs in a pipe or a shell script";
    CHECK(!strcmp(run("local s, why = screen.open() out = tostring(s) .. '|' .. why"),
                  "nil|nobody to ask: the script runs in a pipe or a shell script"));
    CHECK_EQ(closes, 0);
}

TEST(one_screen_at_a_time) {
    reset();
    CHECK(!strcmp(run("local a = screen.open() local b, why = screen.open() out = why"),
                  "a screen is already open"));
    CHECK_EQ(opens, 1);
    // After a close, another.
    reset();
    CHECK(!strcmp(run("local a = screen.open() a:close() local b = screen.open() "
                      "out = tostring(b)"),
                  "screen (24 x 80)"));
}

TEST(the_screen_is_closed_when_a_close_variable_goes_and_not_by_the_collector) {
    reset();
    run("local s = screen.open()");
    CHECK_EQ(closes, 0);                // lua_close() collects it: core 0 closes it at the end
    reset();
    run("do local s <close> = screen.open() end out = 'after'");
    CHECK_EQ(closes, 1);
    CHECK(!strcmp(result, "after"));
}

// Collected while open: no request from the finalizer (it may run between another request and
// its answer); the close is sent before the next open.
TEST(a_collected_screen_is_closed_at_the_next_open) {
    reset();
    CHECK(!strcmp(run("local function f() local s = screen.open() end f() collectgarbage() "
                      "out = 'closes ' .. (select(2, screen.open()) or 'ok')"),
                  "closes ok"));
    CHECK_EQ(opens, 2);
    CHECK_EQ(closes, 1);                // the owed one, before the second open
}

TEST(a_closed_screen_refuses_its_methods) {
    reset();
    CHECK(strstr(run("local s = screen.open() s:close() s:row(1, 'x')"), "the screen is closed"));
    CHECK(strstr(run("local s = screen.open() s:close() s:key(0)"), "the screen is closed"));
}

TEST(rows_go_out_at_the_flush) {
    reset();
    run("local s = screen.open() s:row(1, 'hello') s:row(3, 'third') "
        "out = tostring(s:flush())");
    CHECK(!strcmp(result, "true"));
    CHECK_EQ(draws, 1);
    CHECK_EQ(frames, 1);
    CHECK(!strcmp(row(0, 80), "hello"));
    CHECK(!strcmp(row(1, 80), ""));
    CHECK(!strcmp(row(2, 80), "third"));
    // Nothing set since: the flush sends nothing.
    reset();
    run("local s = screen.open() s:flush() s:flush()");
    CHECK_EQ(draws, 0);
}

TEST(a_row_set_twice_shows_the_last) {
    reset();
    run("local s = screen.open() s:row(1, 'first') s:row(1, 'second') s:flush()");
    CHECK(!strcmp(row(0, 80), "second"));
}

TEST(a_row_off_the_screen_is_ignored) {
    reset();
    rows = 5;
    CHECK(!strcmp(run("local s = screen.open() s:row(6, 'x') out = tostring(s:flush())"),
                  "true"));
    CHECK_EQ(draws, 0);
    CHECK(strstr(run("local s = screen.open() s:row(0, 'x')"), "rows count from 1"));
}

TEST(spans_switch_attributes) {
    reset();
    run("local s = screen.open() "
        "s:row(1, {'Span ', {'0.500', 'reverse'}, ' m'}) "
        "s:row(2, {{'x', 'bold red on_blue'}, 'y'}) "
        "s:row(3, {{'u', 'underline dim'}}) "
        "s:row(4, {1, ' ', 2.5}) s:flush()");
    CHECK(!strcmp(row(0, 80), "Span \x1b[0;7m0.500\x1b[0m m"));
    CHECK(!strcmp(row(1, 80), "\x1b[0;1;31;44mx\x1b[0my"));
    CHECK(!strcmp(row(2, 80), "\x1b[0;2;4mu\x1b[m"));
    CHECK(!strcmp(row(3, 80), "1 2.5"));
    // The same attributes twice: no switch between them; an empty span: none at all.
    reset();
    run("local s = screen.open() s:row(1, {{'a', 'bold'}, {'b', 'bold'}, {'', 'red'}, 'c'}) "
        "s:flush()");
    CHECK(!strcmp(row(0, 80), "\x1b[0;1mab\x1b[0mc"));
}

TEST(a_bad_span_is_an_error) {
    reset();
    CHECK(strstr(run("local s = screen.open() s:row(1, {{'x', 'blink'}})"),
                 "unknown attribute 'blink'"));
    CHECK(strstr(run("local s = screen.open() s:row(1, {true})"),
                 "row 1, item 1: a string or {text, attributes}"));
    CHECK(strstr(run("local s = screen.open() s:row(1, {{}})"),
                 "row 1, item 1: a string or {text, attributes}"));
    CHECK(strstr(run("local s = screen.open() s:row(1, true)"), "string or table expected"));
}

TEST(a_row_cannot_move_the_cursor_or_change_the_terminal) {
    reset();
    run("local s = screen.open() s:row(1, 'a\\27[2Jb\\nc\\0d\\re') s:flush()");
    // Each control shows as '?' in its column; the escape's other bytes are text.
    CHECK(!strcmp(row(0, 80), "a?[2Jb?c?d?e"));
}

TEST(a_row_is_cut_at_the_screens_width) {
    reset();
    run("local s = screen.open() s:row(1, string.rep('x', 100)) "
        "s:row(2, {{string.rep('y', 30), 'reverse'}}) s:flush()");
    CHECK_EQ(strlen(row(0, 20)), 20u);
    CHECK(!strcmp(row(1, 20), "\x1b[0;7myyyyyyyyyyyyyyyyyyyy\x1b[m"));
    // A wide character that would cross the edge: a space in its place.
    reset();
    run("local s = screen.open() s:row(1, string.rep('a', 19) .. '\\u{4e2d}') s:flush()");
    CHECK(!strcmp(row(0, 20), "aaaaaaaaaaaaaaaaaaa "));
}

TEST(switches_crowding_a_row_stop_it_short_of_the_scratch) {
    // A switch before every column, at the narrowest screen: it ends early, never past its
    // scratch (row() checks).
    reset();
    run("local s = screen.open() local t = {} "
        "for i = 1, 40 do t[#t + 1] = {'\\u{e9}', i % 2 == 0 and 'bold red on_cyan underline "
        "reverse dim' or 'dim'} end s:row(1, t) s:flush()");
    const char *r = row(0, SCREEN_COLS_MIN);
    CHECK(strlen(r) > 0);
    CHECK(!strcmp(r + strlen(r) - 3, "\x1b[m"));
}

TEST(many_rows_go_out_in_several_draws) {
    reset();
    rows = 60;
    cols = 200;
    run("local s = screen.open() for r = 1, 60 do s:row(r, string.rep(string.char(64 + r % 26), "
        "150)) end s:flush()");
    CHECK(draws >= 3);
    CHECK_EQ(frames, 1);                // only the last ends the frame
    for (int r = 0; r < 60; r++) {
        const char *t = row(r, 200);
        CHECK_EQ(strlen(t), 150u);
        CHECK_EQ(t[0], (char)(64 + (r + 1) % 26));
    }
}

TEST(a_row_longer_than_a_request_is_cut) {
    reset();
    run("local s = screen.open() s:row(1, string.rep('z', 10000)) s:flush()");
    CHECK_EQ(frames, 1);
    CHECK(last_draw_len <= SOS_SCREEN_DATA);
    CHECK_EQ(strlen(row(0, 400)), 400u);
}

TEST(the_cursor) {
    reset();
    run("local s = screen.open() s:cursor(3, 7) s:flush()");
    CHECK(view.cshown && view.crow == 2 && view.ccol == 6);
    CHECK_EQ(draws, 1);                 // a cursor alone is a change
    run("local s = screen.open() s:cursor(3, 7) s:cursor() s:flush()");
    CHECK(!view.cshown);
    CHECK(strstr(run("local s = screen.open() s:cursor(0, 1)"), "rows count from 1"));
}

static void type(const char *bytes) {
    for (const char *p = bytes; *p; p++)
        lsv_key(&view, (unsigned char)*p);
}

TEST(keys_have_names) {
    reset();
    type("a\r\t\x7f\x01Z");
    lsv_key(&view, KEY_UP);
    lsv_key(&view, KEY_SHIFT_WORD_LEFT);
    lsv_key(&view, KEY_PGDN);
    type("\xc3\xa9\xe4\xb8\xad");
    lsv_resized(&view);
    CHECK(!strcmp(run("local s = screen.open() local t = {} "
                      "for i = 1, 12 do t[i] = s:key(0) end out = table.concat(t, ',')"),
                  "a,enter,tab,backspace,C-a,Z,up,S-C-left,pgdn,\xc3\xa9,\xe4\xb8\xad,resize"));
    CHECK_EQ(key_asks, 1);              // one answer carried them all
}

// A key answer fills the object's keys[] to the brim: it has SOS_SCREEN_KEYS_MAX slots, and kn is
// capped at that, so the read loop (keys[ki++] while ki < kn) is driven right to the last slot.
// Under the test binary's sanitiser a read one past the end would show here. l_key's clamp holds
// kn and ki to the same range from the other side, should they ever arrive out of it (#1442).
// The view's ring must reach the object's buffer for one answer to fill it.
_Static_assert(LSV_KEYS >= SOS_SCREEN_KEYS_MAX, "the ring must be able to fill a key answer");
TEST(a_full_key_buffer_stays_in_bounds) {
    reset();
    for (int i = 0; i < SOS_SCREEN_KEYS_MAX; i++)
        lsv_key(&view, 'a');
    // Each s:key(0) returns one; count them until nil. One answer carries the whole buffer.
    char want[16];
    snprintf(want, sizeof(want), "%d", SOS_SCREEN_KEYS_MAX);
    CHECK(!strcmp(run("local s = screen.open() local n = 0 "
                      "while s:key(0) do n = n + 1 end out = tostring(n)"),
                  want));
    CHECK_EQ(key_asks, 2);              // the full answer, then an empty one for the nil
}

TEST(a_key_waits_as_long_as_asked) {
    reset();
    CHECK(!strcmp(run("local s = screen.open() out = tostring(s:key(0.25))"), "nil"));
    CHECK_EQ(last_ms, 250u);
    run("local s = screen.open() s:key()");
    CHECK_EQ(last_ms, SOS_SCREEN_FOREVER);
    run("local s = screen.open() s:key(-1)");
    CHECK_EQ(last_ms, 0u);
    run("local s = screen.open() s:key(1e12)");
    CHECK_EQ(last_ms, 24u * 3600u * 1000u);
}

// Keys without a name don't stretch a limited wait: the next ask doesn't wait again.
TEST(unnamed_keys_do_not_stretch_a_timeout) {
    reset();
    lsv_key(&view, 0x1c);               // Ctrl and backslash: no name
    CHECK(!strcmp(run("local s = screen.open() out = tostring(s:key(5))"), "nil"));
    CHECK_EQ(key_asks, 2);
    CHECK_EQ(last_ms, 0u);
}

TEST(a_key_flushes_first) {
    reset();
    type("q");
    CHECK(!strcmp(run("local s = screen.open() s:row(1, 'menu') out = s:key()"), "q"));
    CHECK_EQ(frames, 1);
    CHECK(!strcmp(row(0, 80), "menu"));
}

// The keys left over from the last answer start at none, whatever the memory held (#1442: a
// state that had freed memory gave a count and an index left in it, and a key read outside them).
TEST(a_new_screen_has_no_keys_waiting_in_used_memory) {
    reset();
    dirty = true;
    const char *out = run("local s = screen.open() s:row(1, 'menu') out = tostring(s:key(0))");
    dirty = false;
    CHECK(!strcmp(out, "nil"));
    CHECK_EQ(frames, 1);
    CHECK(!strcmp(row(0, 80), "menu"));
}

TEST(a_failed_key_is_nil_and_why) {
    reset();
    key_why = "interrupted";
    CHECK(!strcmp(run("local s = screen.open() local k, why = s:key() "
                      "out = tostring(k) .. '|' .. why"),
                  "nil|interrupted"));
}

TEST(the_size_follows_the_terminal) {
    reset();
    key_rows = 40;
    lsv_resized(&view);
    CHECK(!strcmp(run("local s = screen.open() local r0 = s:size() local k = s:key(0) "
                      "local r, c = s:size() out = r0 .. ' ' .. k .. ' ' .. r .. 'x' .. c"),
                  "24 resize 40x80"));
}

TEST(keys_the_script_does_not_get) {
    reset();
    type("\x80");                       // a stray continuation byte
    type("\xc3");                       // a character cut short by another key
    type("b");
    lsv_key(&view, 0);                  // NUL
    type("c");
    CHECK(!strcmp(run("local s = screen.open() out = s:key(0) .. s:key(0) .. "
                      "tostring(s:key(0))"),
                  "bcnil"));
    // A full queue drops what comes after, and says so.
    reset();
    for (int i = 0; i < LSV_KEYS + 10; i++)
        lsv_key(&view, 'k');
    uint32_t k[LSV_KEYS + 10];
    CHECK(view.lost && lsv_full(&view));
    CHECK_EQ(lsv_take(&view, k, LSV_KEYS + 10), LSV_KEYS);
    CHECK(!lsv_full(&view));
}

// Core 0 keeps only what the screen can show: rows past it, and bytes past what its columns hold.
TEST(rows_keep_only_what_the_screen_shows) {
    reset();
    rows = 5;
    cols = 20;
    run("local s = screen.open() s:row(5, string.rep('w', 3000)) s:flush()");
    CHECK_EQ((size_t)view.row[4].cap, LSV_ROW_MAX(20));
    CHECK_EQ(strlen(row(4, 20)), 20u);
    bool end;
    const uint8_t past[] = {SOS_SCREEN_DRAW_END, 0, 0, 0, 0, 9, 0, 1, 0, 'a'};
    CHECK_EQ(lsv_draw(&view, past, sizeof(past), 5, 20, &end), 0);
    CHECK(view.row[9].text == NULL);
}

TEST(a_malformed_draw_is_refused) {
    reset();
    bool end;
    const uint8_t cut[] = {SOS_SCREEN_DRAW_END, 0, 0, 0, 0, 0, 0, 10, 0, 'a'};
    CHECK_EQ(lsv_draw(&view, cut, sizeof(cut), 24, 80, &end), SOS_EINVAL);
    CHECK(!end);
    CHECK_EQ(lsv_draw(&view, cut, 3, 24, 80, &end), SOS_EINVAL);
    // A flag that isn't known, before any row.
    const uint8_t flag[] = {SOS_SCREEN_DRAW_END | 0x80, 0, 0, 0, 0, 2, 0, 1, 0, 'a'};
    CHECK_EQ(lsv_draw(&view, flag, sizeof(flag), 24, 80, &end), SOS_EINVAL);
    CHECK(!end && !view.row[2].text);
    // A row past the most rows a screen has: ignored.
    const uint8_t far[] = {SOS_SCREEN_DRAW_END, 0, 0, 0, 0, 0xff, 0xff, 1, 0, 'a'};
    CHECK_EQ(lsv_draw(&view, far, sizeof(far), 24, 80, &end), 0);
    CHECK(end);
}

// Every key of keys.h has a number of its own that tasks get, and a name in Lua, or is the full-screen host's.
TEST(no_key_is_lost) {
    uint32_t seen[KEYS_PAST_LAST - KEY_UP];
    int n = 0;
    for (int key = KEY_UP; key < KEYS_PAST_LAST; key++) {
        uint32_t code = lsv_key_code(key);
        if (key == KEY_CURSOR_POS || key == KEY_ATTACHED || key == KEY_LOCKED || key == KEY_RESIZED) {
            CHECK_EQ(code, 0);
            continue;
        }
        char name[16] = "";
        CHECK(code >= 0x100 && code < SOS_KEY_CHAR);
        CHECK(lua_screen_key_name(code, name) && name[0]);
        for (int i = 0; i < n; i++)
            CHECK(seen[i] != code);
        seen[n++] = code;
    }
    CHECK_EQ(n, 28);
}

TEST_MAIN(
    RUN(no_key_is_lost);
    RUN(open_gives_the_size_and_close_gives_it_back);
    RUN(a_refused_open_is_nil_and_why);
    RUN(one_screen_at_a_time);
    RUN(the_screen_is_closed_when_a_close_variable_goes_and_not_by_the_collector);
    RUN(a_collected_screen_is_closed_at_the_next_open);
    RUN(a_closed_screen_refuses_its_methods);
    RUN(rows_go_out_at_the_flush);
    RUN(a_row_set_twice_shows_the_last);
    RUN(a_row_off_the_screen_is_ignored);
    RUN(spans_switch_attributes);
    RUN(a_bad_span_is_an_error);
    RUN(a_row_cannot_move_the_cursor_or_change_the_terminal);
    RUN(a_row_is_cut_at_the_screens_width);
    RUN(switches_crowding_a_row_stop_it_short_of_the_scratch);
    RUN(many_rows_go_out_in_several_draws);
    RUN(a_row_longer_than_a_request_is_cut);
    RUN(the_cursor);
    RUN(keys_have_names);
    RUN(a_full_key_buffer_stays_in_bounds);
    RUN(a_key_waits_as_long_as_asked);
    RUN(unnamed_keys_do_not_stretch_a_timeout);
    RUN(a_key_flushes_first);
    RUN(a_new_screen_has_no_keys_waiting_in_used_memory);
    RUN(a_failed_key_is_nil_and_why);
    RUN(the_size_follows_the_terminal);
    RUN(keys_the_script_does_not_get);
    RUN(rows_keep_only_what_the_screen_shows);
    RUN(a_malformed_draw_is_refused);
    lsv_free(&view);
)
