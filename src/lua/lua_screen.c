// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// sos.screen's Lua side: the screen object, rows packed for core 0, keys' names. See lua_screen.h.

#include "lua/lua_screen.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "lauxlib.h"
#include "core/core1_statics.h"
#include "shell/keys.h"

#define SCREEN_META "sos.screen"
#define KEY_WAIT_MAX_MS (24u * 3600u * 1000u)  // the longest timeout s:key() takes as one

typedef struct {
    const lua_screen_ops_t *ops;
    bool open;
    int rows, cols;
    int crow, ccol;                     // the cursor (from 0), if shown
    bool cshown;
    bool dirty;                         // rows or the cursor set since the last flush
    size_t len;                         // bytes in buf: the header's room, then rows
    uint8_t buf[SCRIPT_SCREEN_DATA];
    uint32_t keys[SCRIPT_SCREEN_KEYS_MAX]; // the last answer's keys not given out yet
    int kn, ki;
} scr_t;

// A screen is open (core 0 holds one at a time).
CORE1_STATIC_LUA static bool screen_open;
// A screen object was collected while open: its close goes to core 0 before the next open (a
// finalizer runs inside any allocation, while another request's answer may still be read, so it
// sends nothing itself). Core 0 also closes it when the script ends.
CORE1_STATIC_LUA static const lua_screen_ops_t *close_owed;

static scr_t *check_open(lua_State *L) {
    scr_t *s = luaL_checkudata(L, 1, SCREEN_META);
    if (!s->open)
        luaL_error(L, "the screen is closed");
    return s;
}

static void put16(uint8_t *p, unsigned v) {
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)(v >> 8);
}

// What is in buf goes to core 0; `end`: the frame is complete.
static int send(scr_t *s, bool end, const char **why) {
    s->buf[0] = (uint8_t)((end ? SCRIPT_SCREEN_DRAW_END : 0) | (s->cshown ? SCRIPT_SCREEN_DRAW_CURSOR : 0));
    put16(s->buf + 1, (unsigned)s->crow);
    put16(s->buf + 3, (unsigned)s->ccol);
    int r = s->ops->draw(s->buf, s->len, why);
    s->len = SCRIPT_SCREEN_HEAD;
    if (end)
        s->dirty = false;
    return r;
}

// Push nil and why: what a failed request returns to the script.
static int fail(lua_State *L, const char *why) {
    lua_pushnil(L);
    lua_pushstring(L, why ? why : "the screen failed");
    return 2;
}

// --- attributes ----------------------------------------------------------------------------------

static const char *const colours[] = {"black", "red", "green", "yellow", "blue", "magenta", "cyan",
                                      "white", NULL};

static int colour(const char *w, size_t n) {
    for (int i = 0; colours[i]; i++)
        if (strlen(colours[i]) == n && !memcmp(colours[i], w, n))
            return i + 1;
    return 0;
}

// The words of an attribute string as SCRIPT_SCREEN_A_* bits; an unknown word raises an error.
static unsigned parse_attrs(lua_State *L, const char *a) {
    unsigned v = 0;
    while (*a) {
        while (*a == ' ')
            a++;
        const char *w = a;
        while (*a && *a != ' ')
            a++;
        size_t n = (size_t)(a - w);
        if (!n)
            break;
        int c;
        if (n == 4 && !memcmp(w, "bold", 4))
            v |= SCRIPT_SCREEN_A_BOLD;
        else if (n == 3 && !memcmp(w, "dim", 3))
            v |= SCRIPT_SCREEN_A_DIM;
        else if (n == 9 && !memcmp(w, "underline", 9))
            v |= SCRIPT_SCREEN_A_UNDERLINE;
        else if (n == 7 && !memcmp(w, "reverse", 7))
            v |= SCRIPT_SCREEN_A_REVERSE;
        else if ((c = colour(w, n)) != 0)
            v = (v & ~(0xfu << SCRIPT_SCREEN_A_FG_SHIFT)) | ((unsigned)c << SCRIPT_SCREEN_A_FG_SHIFT);
        else if (n > 3 && !memcmp(w, "on_", 3) && (c = colour(w + 3, n - 3)) != 0)
            v = (v & ~(0xfu << SCRIPT_SCREEN_A_BG_SHIFT)) | ((unsigned)c << SCRIPT_SCREEN_A_BG_SHIFT);
        else
            luaL_error(L, "unknown attribute '%s'", lua_pushlstring(L, w, n));
    }
    return v;
}

// --- rows ----------------------------------------------------------------------------------------

typedef struct {
    luaL_Buffer b;
    unsigned attr;                      // what the text added last is shown with
} rowbuf_t;

static void add_text(rowbuf_t *rb, const char *t, size_t n, unsigned attr) {
    if (!n)
        return;
    if (attr != rb->attr) {
        luaL_addchar(&rb->b, SCRIPT_SCREEN_ATTR);
        luaL_addchar(&rb->b, (char)(attr & 0xff));
        luaL_addchar(&rb->b, (char)(attr >> 8));
        rb->attr = attr;
    }
    for (size_t i = 0; i < n; i++)      // a NUL would read as a switch: shown as '?' (DEL)
        luaL_addchar(&rb->b, t[i] ? t[i] : 0x7f);
}

// s:row(r, spans): the row's text, its attributes switched in place.
static int l_row(lua_State *L) {
    scr_t *s = check_open(L);
    lua_Integer r = luaL_checkinteger(L, 2);
    luaL_argcheck(L, r >= 1, 2, "rows count from 1");
    int t = lua_type(L, 3);
    luaL_argexpected(L, t == LUA_TSTRING || t == LUA_TNUMBER || t == LUA_TTABLE, 3,
                     "string or table");
    if (r > s->rows)
        return 0;                       // off the screen (it just got smaller)
    // The buffer may take stack slots, and what is pushed between its calls must be popped
    // before the next: each item's text is held by the spans table (a number's is copied). The
    // tables are read raw, so no __index can hand out a string nothing else holds.
    rowbuf_t rb = {.attr = 0};
    luaL_buffinit(L, &rb.b);
    size_t n;
    char num[LUA_N2SBUFFSZ];
    if (t != LUA_TTABLE) {
        const char *text = lua_tolstring(L, 3, &n);
        add_text(&rb, text, n, 0);
    } else {
        lua_Integer items = (lua_Integer)lua_rawlen(L, 3);
        for (lua_Integer i = 1; i <= items; i++) {
            int it = lua_rawgeti(L, 3, i);
            unsigned attr = 0;
            if (it == LUA_TTABLE) {
                lua_rawgeti(L, -1, 2);
                const char *a = lua_tostring(L, -1);
                attr = a ? parse_attrs(L, a) : 0;
                lua_pop(L, 1);
                it = lua_rawgeti(L, -1, 1);
                lua_remove(L, -2);          // the item: its text is held by it, and it by spans
            }
            if (it != LUA_TSTRING && it != LUA_TNUMBER)
                return luaL_error(L, "row %d, item %d: a string or {text, attributes}", (int)r,
                                  (int)i);
            const char *text = lua_tolstring(L, -1, &n);
            if (it == LUA_TNUMBER) {        // its string is only on the stack: copied
                n = n < sizeof(num) ? n : sizeof(num) - 1;
                memcpy(num, text, n);
                text = num;
            }
            lua_pop(L, 1);
            add_text(&rb, text, n, attr);
        }
    }
    luaL_pushresult(&rb.b);
    const char *row = lua_tolstring(L, -1, &n);
    size_t most = SCRIPT_SCREEN_DATA - SCRIPT_SCREEN_HEAD - SCRIPT_SCREEN_ROW_HEAD;
    if (n > most)
        n = most;                       // wider than any terminal: cut
    if (s->len + SCRIPT_SCREEN_ROW_HEAD + n > SCRIPT_SCREEN_DATA) {
        const char *why = NULL;
        if (send(s, false, &why) < 0)
            return luaL_error(L, "%s", why ? why : "the screen failed");
    }
    put16(s->buf + s->len, (unsigned)(r - 1));
    put16(s->buf + s->len + 2, (unsigned)n);
    memcpy(s->buf + s->len + SCRIPT_SCREEN_ROW_HEAD, row, n);
    s->len += SCRIPT_SCREEN_ROW_HEAD + n;
    s->dirty = true;
    return 0;
}

// s:cursor(r, c) shows the cursor there; s:cursor() hides it.
static int l_cursor(lua_State *L) {
    scr_t *s = check_open(L);
    if (lua_isnoneornil(L, 2)) {
        s->cshown = false;
    } else {
        lua_Integer r = luaL_checkinteger(L, 2), c = luaL_checkinteger(L, 3);
        luaL_argcheck(L, r >= 1 && r <= 0xffff, 2, "rows count from 1");
        luaL_argcheck(L, c >= 1 && c <= 0xffff, 3, "columns count from 1");
        s->crow = (int)(r - 1);
        s->ccol = (int)(c - 1);
        s->cshown = true;
    }
    s->dirty = true;
    return 0;
}

static int l_flush(lua_State *L) {
    scr_t *s = check_open(L);
    const char *why = NULL;
    if (s->dirty && send(s, true, &why) < 0)
        return fail(L, why);
    lua_pushboolean(L, 1);
    return 1;
}

static int l_size(lua_State *L) {
    scr_t *s = check_open(L);
    lua_pushinteger(L, s->rows);
    lua_pushinteger(L, s->cols);
    return 2;
}

// --- keys ----------------------------------------------------------------------------------------

static size_t utf8(uint32_t cp, char *out) {
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        out[0] = (char)(0xc0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3f));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xe0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3f));
        out[2] = (char)(0x80 | (cp & 0x3f));
        return 3;
    }
    out[0] = (char)(0xf0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3f));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3f));
    out[3] = (char)(0x80 | (cp & 0x3f));
    return 4;
}

static const struct {
    int key;
    const char *name;
} special[] = {
    {KEY_UP, "up"},
    {KEY_DOWN, "down"},
    {KEY_RIGHT, "right"},
    {KEY_LEFT, "left"},
    {KEY_HOME, "home"},
    {KEY_END, "end"},
    {KEY_INSERT, "insert"},
    {KEY_DELETE, "delete"},
    {KEY_PGUP, "pgup"},
    {KEY_PGDN, "pgdn"},
    {KEY_WORD_LEFT, "C-left"},
    {KEY_WORD_RIGHT, "C-right"},
    {KEY_WORD_DELETE, "M-d"},
    {KEY_WORD_BACKSPACE, "M-backspace"},
    {KEY_CTRL_HOME, "C-home"},
    {KEY_CTRL_END, "C-end"},
    {KEY_SHIFT_UP, "S-up"},
    {KEY_SHIFT_DOWN, "S-down"},
    {KEY_SHIFT_RIGHT, "S-right"},
    {KEY_SHIFT_LEFT, "S-left"},
    {KEY_SHIFT_HOME, "S-home"},
    {KEY_SHIFT_END, "S-end"},
    {KEY_SHIFT_PGUP, "S-pgup"},
    {KEY_SHIFT_PGDN, "S-pgdn"},
    {KEY_SHIFT_WORD_LEFT, "S-C-left"},
    {KEY_SHIFT_WORD_RIGHT, "S-C-right"},
    {KEY_SHIFT_CTRL_HOME, "S-C-home"},
    {KEY_SHIFT_CTRL_END, "S-C-end"},
};

bool lua_screen_key_name(uint32_t k, char *out) {
    if (k == SCRIPT_SCREEN_RESIZE) {
        strcpy(out, "resize");
        return true;
    }
    if (k >= SCRIPT_SCREEN_CHAR && k < SCRIPT_SCREEN_CHAR + 0x110000u) {
        out[utf8(k - SCRIPT_SCREEN_CHAR, out)] = '\0';
        return true;
    }
    if (k >= 0x100) {
        for (size_t i = 0; i < sizeof(special) / sizeof(special[0]); i++)
            if ((uint32_t)special[i].key == k) {
                strcpy(out, special[i].name);
                return true;
            }
        return false;
    }
    switch (k) {
    case '\r':
    case '\n':
        strcpy(out, "enter");
        return true;
    case '\t':
        strcpy(out, "tab");
        return true;
    case 0x7f:
    case 0x08:
        strcpy(out, "backspace");
        return true;
    case 0x1b:
        strcpy(out, "esc");
        return true;
    default:
        break;
    }
    if (k >= 1 && k <= 26) {
        snprintf(out, 16, "C-%c", (char)('a' + k - 1));
        return true;
    }
    if (k >= 0x20 && k < 0x7f) {
        out[0] = (char)k;
        out[1] = '\0';
        return true;
    }
    return false;                       // NUL, the rest of the controls, a stray byte
}

// s:key([timeout]): the next key's name; nil when the time is up; nil and why if it can't.
static int l_key(lua_State *L) {
    scr_t *s = check_open(L);
    uint32_t ms = SCRIPT_SCREEN_FOREVER;
    if (!lua_isnoneornil(L, 2)) {
        lua_Number t = luaL_checknumber(L, 2);
        if (!(t > 0))
            ms = 0;                     // (NaN too)
        else if (t * 1000 >= (lua_Number)KEY_WAIT_MAX_MS)
            ms = KEY_WAIT_MAX_MS;
        else
            ms = (uint32_t)ceil(t * 1000);
    }
    // Belt and braces: whatever kn and ki hold, the loop below reads only keys[0 .. KEYS_MAX).
    // l_open zeroes them and the answer (below) caps kn, so this never fires now; it keeps a
    // future slip from reading a key outside the object, as #1442 did.
    if (s->kn < 0 || s->kn > SCRIPT_SCREEN_KEYS_MAX)
        s->kn = 0;
    if (s->ki < 0 || s->ki > s->kn)
        s->ki = s->kn;
    const char *why = NULL;
    if (s->ki >= s->kn && s->dirty && send(s, true, &why) < 0)
        return fail(L, why);
    char name[16];
    for (;;) {
        while (s->ki < s->kn)
            if (lua_screen_key_name(s->keys[s->ki++], name)) {
                lua_pushstring(L, name);
                return 1;
            }
        int rows = s->rows, cols = s->cols;
        int n = s->ops->key(ms, s->keys, &rows, &cols, &why);
        if (n < 0)
            return fail(L, why);
        s->rows = rows;
        s->cols = cols;
        if (n == 0) {
            lua_pushnil(L);
            return 1;
        }
        s->kn = n > SCRIPT_SCREEN_KEYS_MAX ? SCRIPT_SCREEN_KEYS_MAX : n;
        s->ki = 0;
        // Should none of them have a name, the next ask doesn't wait the whole time again: a
        // limited wait ends with what is already typed (a nil a little early beats a wait that
        // keys without names could make endless).
        if (ms != SCRIPT_SCREEN_FOREVER)
            ms = 0;
    }
}

// --- open and close ------------------------------------------------------------------------------

static void close_screen(scr_t *s) {
    if (!s->open)
        return;
    s->open = false;
    screen_open = false;
    s->ops->close();
}

static int l_close(lua_State *L) {
    close_screen(luaL_checkudata(L, 1, SCREEN_META));
    return 0;
}

// __gc: only marks it closed (see close_owed).
static int l_collect(lua_State *L) {
    scr_t *s = luaL_checkudata(L, 1, SCREEN_META);
    if (s->open) {
        s->open = false;
        screen_open = false;
        close_owed = s->ops;
    }
    return 0;
}

static int l_tostring(lua_State *L) {
    scr_t *s = luaL_checkudata(L, 1, SCREEN_META);
    if (s->open)
        lua_pushfstring(L, "screen (%d x %d)", s->rows, s->cols);
    else
        lua_pushliteral(L, "screen (closed)");
    return 1;
}

static int l_open(lua_State *L) {
    const lua_screen_ops_t *ops = lua_touserdata(L, lua_upvalueindex(1));
    if (screen_open)
        return fail(L, "a screen is already open");
    if (close_owed) {
        close_owed->close();
        close_owed = NULL;
    }
    scr_t *s = lua_newuserdatauv(L, sizeof(*s), 0);
    memset(s, 0, offsetof(scr_t, buf));  // (buf and keys need no clearing: len and kn say what is in them)
    s->kn = s->ki = 0;                  // after buf: not cleared above, and the memory may hold anything
    s->ops = ops;
    s->len = SCRIPT_SCREEN_HEAD;
    luaL_setmetatable(L, SCREEN_META);
    const char *why = NULL;
    if (ops->open(&s->rows, &s->cols, &why) < 0)
        return fail(L, why);
    s->open = true;
    screen_open = true;
    return 1;
}

static const luaL_Reg screen_methods[] = {
    {"row", l_row},     {"cursor", l_cursor}, {"flush", l_flush}, {"size", l_size},
    {"key", l_key},     {"close", l_close},   {NULL, NULL},
};

void lua_screen_push(lua_State *L, const lua_screen_ops_t *ops) {
    screen_open = false;                // a new state: nothing of the last one's is open
    close_owed = NULL;
    if (luaL_newmetatable(L, SCREEN_META)) {
        luaL_newlib(L, screen_methods);
        lua_setfield(L, -2, "__index");
        lua_pushcfunction(L, l_close);
        lua_setfield(L, -2, "__close");
        lua_pushcfunction(L, l_collect);
        lua_setfield(L, -2, "__gc");
        lua_pushcfunction(L, l_tostring);
        lua_setfield(L, -2, "__tostring");
    }
    lua_pop(L, 1);
    lua_createtable(L, 0, 1);
    lua_pushlightuserdata(L, (void *)(uintptr_t)ops);
    lua_pushcclosure(L, l_open, 1);
    lua_setfield(L, -2, "open");
}
