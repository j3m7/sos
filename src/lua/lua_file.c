// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Lua's io (lua_file.h).

#include "lua/lua_file.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "lauxlib.h"

#include "core/core1_statics.h"
#include "files/openfiles_abi.h"
#include "script/script_core1.h"

#define HANDLE "io.file"                    // registry: the handles' metatable
#define BUFFER 1024u                        // a file's to begin with
#define ROOM   SOS_IO_MAX                   // once a script goes on through it
#define WHY sizeof(((script_ans_t *)0)->error)
#define NUMERAL 200                         // the longest number read, as in Lua's io
#define FORMATS 16                          // f:lines()'s most

typedef struct file {
    struct file *next;                      // in `files`, while it is open
    int32_t fd;
    bool reads, writes;
    bool appends;                           // every write goes to the end
    bool dirty;                             // buf[0..len) is to be written; else buf[at..len) was read ahead
    bool lost;                              // its handle is gone
    bool ended;                             // what is in buf is all there is: the next fill() needn't ask
    bool on;                                // it filled buf once and goes on from there: ROOM is worth it
    bool tight;                             // no memory for ROOM
    bool placed;                            // `place` is known
    bool piped, asks, over;                 // the input: something came from a pipe; none does, the person is
                                            // asked; it has ended
    uint32_t place;                         // core 0's place in the file, its low bits: pieces end on multiples
                                            // of `room`, since the card layer reads what a piece shares
    uint32_t at, len, room;
    uint8_t *buf;                           // `first`, or ROOM bytes that are the registry's at `first`
    uint8_t first[BUFFER];
    char name[];
} file_t;

// The files are the registry's, so what a lost one holds can still be written; a handle only points there.
typedef struct {
    file_t *f;                              // NULL: closed, or not needed yet (std)
    enum { A_FILE, STDIN, STDOUT, STDERR } std;
} handle_t;

static const char *const defaults[] = {"input", "output"};     // their addresses are the registry's keys

CORE1_STATIC_LUA static file_t *files;
CORE1_STATIC_LUA static bool any_lost;
CORE1_STATIC_LUA static void (*stopped)(lua_State *L);

// --- calls: a failure's words are script_error()'s, *e its number ---------------------------------------

static bool call(uint32_t number, uint32_t a, uint32_t b, const void *data, size_t len, int32_t *value,
                 const uint8_t **got, uint32_t *got_len) {
    const uint8_t *g;
    uint32_t n;
    bool ok = script_call(&(script_call_t){number, {a, b}}, data ? data : script_job.data, len, value, &g, &n) ==
              SCRIPT_OK;
    if (got) {
        *got = g;
        *got_len = n;
    }
    return ok;
}

// NULL, or why not. L NULL: at the end, where nothing may raise.
static const char *put(lua_State *L, file_t *f, const uint8_t *data, size_t len, int32_t *e) {
    while (len) {
        size_t n = len < SCRIPT_REQ_DATA ? len : SCRIPT_REQ_DATA;
        if (!call(SOS_CALL_WRITE, (uint32_t)f->fd, 0, data, n, e, NULL, NULL))
            return script_error();
        if (*e <= 0) {
            *e = SOS_ENOSPC;
            return "card full";
        }
        f->place += (uint32_t)*e;
        data += *e;
        len -= (size_t)*e;
        if (L && len)
            stopped(L);
    }
    return NULL;
}

static bool seek(file_t *f, int64_t offset, uint32_t whence, int64_t *at, int32_t *e) {
    const uint8_t *g;
    uint32_t n;
    script_call_t c = {SOS_CALL_LSEEK,
                       {(uint32_t)f->fd, whence, (uint32_t)offset, (uint32_t)((uint64_t)offset >> 32)}};
    if (script_call(&c, script_job.data, 0, e, &g, &n) != SCRIPT_OK)
        return false;
    memcpy(at, g, sizeof(*at));
    f->place = (uint32_t)*at;
    f->placed = !f->appends || whence == SOS_SEEK_END;
    return true;
}

// Nothing in the buffer, and core 0's place in the file is the script's. A failed write's data is dropped:
// the script has been told.
static const char *settle(lua_State *L, file_t *f, int32_t *e) {
    uint32_t len = f->len, ahead = f->len - f->at;
    bool dirty = f->dirty;
    f->at = f->len = 0;
    f->dirty = f->ended = f->on = false;
    if (dirty)
        return put(L, f, f->buf, len, e);
    int64_t at;
    return !ahead || seek(f, -(int64_t)ahead, SOS_SEEK_CUR, &at, e) ? NULL : script_error();
}

static void unlink_file(file_t *f) {
    for (file_t **p = &files; *p; p = &(*p)->next) {
        if (*p == f) {
            *p = f->next;
            break;
        }
    }
}

// Written, closed and forgotten, whatever fails; the first failure, copied to `why`.
static bool shut(lua_State *L, file_t *f, int32_t *e, char *why, size_t cap) {
    const char *w = NULL;
    unlink_file(f);
    if (f->dirty)
        w = put(NULL, f, f->buf, f->len, e);
    if (w)
        snprintf(why, cap, "%s", w);
    int32_t value;
    if (!call(SOS_CALL_CLOSE, (uint32_t)f->fd, 0, NULL, 0, &value, NULL, NULL) && !w) {
        w = script_error();
        *e = value;
        snprintf(why, cap, "%s", w);
    }
    lua_pushnil(L);                         // the slot is there: nothing is allocated
    lua_rawsetp(L, LUA_REGISTRYINDEX, f);
    if (f->buf != f->first) {
        lua_pushnil(L);
        lua_rawsetp(L, LUA_REGISTRYINDEX, f->first);
    }
    return !w;
}

// The files whose handles are gone. A failure is raised here: nobody else will hear of it.
static bool close_lost(lua_State *L) {
    bool any = false;
    while (any_lost) {
        file_t *f = files;
        while (f && !f->lost)
            f = f->next;
        if (!f) {
            any_lost = false;
            break;
        }
        char why[WHY];
        int32_t e;
        lua_pushstring(L, f->name);         // `f` is freed later
        if (!shut(L, f, &e, why, sizeof(why)))
            luaL_error(L, "%s: %s", lua_tostring(L, -1), why);
        lua_pop(L, 1);
        any = true;
    }
    return any;
}

// --- handles ----------------------------------------------------------------------------------------------

static int failed(lua_State *L, const char *name, const char *why, int32_t e) {
    luaL_pushfail(L);
    lua_pushfstring(L, "%s: %s", name, why);
    lua_pushinteger(L, e);
    return 3;
}

static file_t *new_file(lua_State *L, const char *name) {
    size_t len = strlen(name) + 1;
    file_t *f = lua_newuserdatauv(L, sizeof(*f) + len, 0);
    memset(f, 0, offsetof(file_t, first));
    f->buf = f->first;
    f->room = BUFFER;
    memcpy(f->name, name, len);
    lua_rawsetp(L, LUA_REGISTRYINDEX, f);
    return f;
}

static handle_t *handle_at(lua_State *L, int arg) {
    handle_t *h = luaL_checkudata(L, arg, HANDLE);
    if (!h->f && !h->std)
        luaL_error(L, "attempt to use a closed file");
    return h;
}

static const char *std_name(const handle_t *h) {
    return h->std == STDIN ? "stdin" : h->std == STDOUT ? "stdout" : "stderr";
}

// A standard stream gets a buffer at its first use here: most scripts never read from one.
static file_t *file_of(lua_State *L, handle_t *h) {
    if (!h->f) {
        h->f = new_file(L, std_name(h));
        h->f->fd = -1;
        h->f->reads = h->std == STDIN;
    }
    return h->f;
}

static file_t *file_at(lua_State *L, int arg) { return file_of(L, handle_at(L, arg)); }

static int f_close(lua_State *L) {
    handle_t *h = handle_at(L, 1);
    if (h->std) {
        luaL_pushfail(L);
        lua_pushliteral(L, "cannot close standard file");
        return 2;
    }
    file_t *f = h->f;
    lua_pushstring(L, f->name);             // before anything is done: it may run out of memory
    h->f = NULL;
    char why[WHY];
    int32_t e;
    if (!shut(L, f, &e, why, sizeof(why)))
        return failed(L, lua_tostring(L, -1), why, e);
    lua_pushboolean(L, 1);
    return 1;
}

// A <close> variable's end. What couldn't be written is an error, or kept for the end if there is one already.
static int f_scope_end(lua_State *L) {
    handle_t *h = luaL_checkudata(L, 1, HANDLE);
    bool error = !lua_isnoneornil(L, 2);
    lua_settop(L, 1);
    if (h->std || !h->f || f_close(L) != 3)
        return 0;
    lua_pop(L, 1);
    if (!error)
        return lua_error(L);
    lua_rawsetp(L, LUA_REGISTRYINDEX, (const void *)&files);      // for lua_file_end(): nobody has heard of it
    return 0;
}

static int f_lost(lua_State *L) {
    handle_t *h = luaL_checkudata(L, 1, HANDLE);
    if (h->f && !h->std) {
        h->f->lost = any_lost = true;
        h->f = NULL;
    }
    return 0;
}

static int f_tostring(lua_State *L) {
    handle_t *h = luaL_checkudata(L, 1, HANDLE);
    if (h->f || h->std)
        lua_pushfstring(L, "file (%s)", h->f ? h->f->name : std_name(h));
    else
        lua_pushliteral(L, "file (closed)");
    return 1;
}

// --- reading ------------------------------------------------------------------------------------------------

static int take_room(lua_State *L) {
    lua_newuserdatauv(L, ROOM, 0);
    lua_rawsetp(L, LUA_REGISTRYINDEX, lua_touserdata(L, 1));
    return 0;
}

// The buffer is empty. A larger one for a script that goes on, if there is memory.
static void grow(lua_State *L, file_t *f) {
    if (!f->on || f->room == ROOM || f->tight)
        return;
    lua_pushcfunction(L, take_room);
    lua_pushlightuserdata(L, f->first);
    f->tight = lua_pcall(L, 1, 0, 0) != LUA_OK;
    if (!f->tight) {
        lua_rawgetp(L, LUA_REGISTRYINDEX, f->first);
        f->buf = lua_touserdata(L, -1);
        f->room = ROOM;
    }
    lua_pop(L, 1);
}

// The script's input: what is piped into it, else lines the person at its shell types, until there is
// nobody to ask. Its end is said again at every read.
static bool get_input(lua_State *L, file_t *f, uint32_t most, const uint8_t **got, uint32_t *n) {
    *n = 0;
    *got = script_job.data;
    if (f->over)
        return true;
    if (!f->asks) {
        if (script_stdin(most, got, n) != SCRIPT_OK)
            return false;
        f->piped = f->piped || *n;
        f->asks = !f->piped && !*n;
    }
    if (f->asks) {
        const char *line;
        size_t len;
        bool answered = script_ask_here(&line, &len) == SCRIPT_OK;
        stopped(L);
        if (!answered)
            return true;                    // nobody to ask, or not now (a screen is open): asked again next time
        if (line) {
            len = len < most ? len : most - 1;
            script_job.data[len] = '\n';
            *got = script_job.data;
            *n = (uint32_t)len + 1;
        }
    }
    f->over = !*n;
    return true;
}

// Up to `want` bytes of the file, good until the next request; false: a failure.
static bool get(lua_State *L, file_t *f, uint32_t want, const uint8_t **got, uint32_t *n, int32_t *e) {
    if (f->fd < 0) {
        *e = SOS_EIO;
        return get_input(L, f, want, got, n);
    }
    if (!call(SOS_CALL_READ, (uint32_t)f->fd, want, NULL, 0, e, got, n))
        return false;
    *n = *n < want ? *n : want;
    f->ended = script_call_at_end();
    f->place += *n;
    return true;
}

// More read ahead, none being left; false: a failure. *end: there is no more. That is said once without
// asking: a file that grew meanwhile is read on by the next call.
static bool fill(lua_State *L, file_t *f, bool *end, int32_t *e) {
    const uint8_t *got;
    uint32_t n;
    stopped(L);
    f->at = f->len = 0;
    if (f->ended) {
        f->ended = false;
        *end = true;
        return true;
    }
    grow(L, f);
    // Someone who seeks between reads gets the small piece again, whatever the buffer's size.
    if (!get(L, f, f->on ? f->room : BUFFER, &got, &n, e))
        return false;
    f->on = true;
    memcpy(f->buf, got, n);
    f->len = n;
    *end = !n;
    if (*end)
        f->ended = false;
    return true;
}

// One format's value on the stack: 1; 0: the end, nothing pushed; -1: a failure.
static int read_line(lua_State *L, file_t *f, bool keep, int32_t *e) {
    luaL_Buffer b;
    bool any = false, end = false;
    luaL_buffinit(L, &b);
    for (;;) {
        if (f->at == f->len && !fill(L, f, &end, e))
            return -1;
        if (end)
            break;
        const uint8_t *from = f->buf + f->at, *nl = memchr(from, '\n', f->len - f->at);
        size_t n = nl ? (size_t)(nl - from) + 1 : f->len - f->at;
        luaL_addlstring(&b, (const char *)from, nl && !keep ? n - 1 : n);
        f->at += (uint32_t)n;
        any = true;
        if (nl)
            break;
    }
    luaL_pushresult(&b);
    if (!any)
        lua_pop(L, 1);
    return any;
}

static int read_bytes(lua_State *L, file_t *f, size_t want, int32_t *e) {
    luaL_Buffer b;
    bool any = false, end = false;
    if (!want) {
        if (f->at == f->len && !fill(L, f, &end, e))
            return -1;
        if (!end)
            lua_pushliteral(L, "");
        return !end;
    }
    luaL_buffinit(L, &b);
    while (want) {
        size_t n = f->len - f->at;
        if (n) {
            n = n < want ? n : want;
            luaL_addlstring(&b, (const char *)f->buf + f->at, n);
            f->at += (uint32_t)n;
        } else if (want < BUFFER) {
            if (!fill(L, f, &end, e))
                return -1;
        } else {                            // a large piece needs no buffer
            const uint8_t *got;
            uint32_t len = 0;
            stopped(L);
            if (!f->ended && !get(L, f, want < SOS_IO_MAX ? (uint32_t)want : SOS_IO_MAX, &got, &len, e))
                return -1;
            n = len;
            if (n)
                luaL_addlstring(&b, (const char *)got, n);
            end = !n;
            if (end)
                f->ended = false;
        }
        if (end)
            break;
        any = any || n;
        want -= n;
    }
    luaL_pushresult(&b);
    if (!any)
        lua_pop(L, 1);
    return any;
}

// --- a number, by the rules of Lua's own io ---

typedef struct {
    lua_State *L;
    file_t *f;
    int c;                                  // the next byte; -1: the end; -2: a failure
    int n;
    char text[NUMERAL + 1];
} number_t;

static void look(number_t *r, int32_t *e) {
    bool end = false;
    if (r->f->at == r->f->len && !fill(r->L, r->f, &end, e))
        r->c = -2;
    else
        r->c = end ? -1 : r->f->buf[r->f->at];
}

// The next byte is taken into the text; false: it is too long, and no number.
static bool take(number_t *r, int32_t *e) {
    if (r->n == NUMERAL) {
        r->n = 0;
        return false;
    }
    r->text[r->n++] = (char)r->c;
    r->f->at++;
    look(r, e);
    return true;
}

static bool take_one_of(number_t *r, const char *two, int32_t *e) {
    return r->c > 0 && strchr(two, r->c) && take(r, e);
}

static int take_digits(number_t *r, bool hex, int32_t *e) {
    int n = 0;
    while (r->c > 0 && (hex ? isxdigit(r->c) : isdigit(r->c)) && take(r, e))
        n++;
    return n;
}

static int read_number(lua_State *L, file_t *f, int32_t *e) {
    number_t r = {.L = L, .f = f};
    int digits = 0;
    bool hex = false;
    look(&r, e);
    while (r.c > 0 && isspace(r.c)) {
        f->at++;
        look(&r, e);
    }
    take_one_of(&r, "+-", e);
    if (take_one_of(&r, "0", e)) {
        hex = take_one_of(&r, "xX", e);
        digits = !hex;
    }
    digits += take_digits(&r, hex, e);
    if (take_one_of(&r, ".", e))
        digits += take_digits(&r, hex, e);
    if (digits > 0 && take_one_of(&r, hex ? "pP" : "eE", e)) {
        take_one_of(&r, "+-", e);
        take_digits(&r, false, e);
    }
    if (r.c == -2)
        return -1;
    r.text[r.n] = '\0';
    return lua_stringtonumber(L, r.text) != 0;
}

static void check_formats(lua_State *L, int first, int last) {
    for (int i = first; i <= last; i++) {
        if (lua_type(L, i) == LUA_TNUMBER) {
            luaL_argcheck(L, luaL_checkinteger(L, i) >= 0, i, "negative size");
            continue;
        }
        const char *p = luaL_checkstring(L, i);
        p += *p == '*';
        luaL_argcheck(L, *p == 'n' || *p == 'l' || *p == 'L' || *p == 'a', i, "invalid format");
    }
}

// The formats at first..last, or a line; the results, the last one nil at the end of the file.
static int read_all(lua_State *L, file_t *f, int first, int last) {
    static const char line[] = "l";
    int32_t e = 0;
    int n = 0, got = 1;
    if (!f->reads)
        return failed(L, f->name, "not open for reading", SOS_EBADF);
    luaL_checkstack(L, last - first + 1 + LUA_MINSTACK, "too many arguments");
    if (f->dirty) {
        const char *why = settle(L, f, &e);
        if (why)
            return failed(L, f->name, why, e);
    }
    do {
        int i = first + n++;
        if (i <= last && lua_type(L, i) == LUA_TNUMBER) {
            got = read_bytes(L, f, (size_t)lua_tointeger(L, i), &e);
        } else {
            const char *p = i <= last ? lua_tostring(L, i) : line;
            p += *p == '*';
            if (*p == 'a') {
                got = read_bytes(L, f, SIZE_MAX, &e);
                if (!got) {
                    lua_pushliteral(L, "");
                    got = 1;
                }
            } else {
                got = *p == 'n' ? read_number(L, f, &e) : read_line(L, f, *p == 'L', &e);
            }
        }
    } while (got == 1 && first + n <= last);
    if (got < 0)
        return failed(L, f->name, script_error(), e);
    if (!got)
        luaL_pushfail(L);
    return n;
}

static int f_read(lua_State *L) {
    file_t *f = file_at(L, 1);
    int last = lua_gettop(L);
    check_formats(L, 2, last);
    return read_all(L, f, 2, last);
}

#define CLOSES 0x100                        // with a count of formats: io.lines(name)'s, closed at the end

// The iterator: upvalues are the handle, how many formats (and CLOSES), and they.
static int next_line(lua_State *L) {
    handle_t *h = lua_touserdata(L, lua_upvalueindex(1));
    int n = (int)lua_tointeger(L, lua_upvalueindex(2)) & ~CLOSES;
    if (!h->f && !h->std)
        return luaL_error(L, "file is already closed");
    lua_settop(L, 0);
    luaL_checkstack(L, n, "too many arguments");
    for (int i = 1; i <= n; i++)
        lua_pushvalue(L, lua_upvalueindex(2 + i));
    int got = read_all(L, file_of(L, h), 1, n);
    if (lua_isnil(L, -got) && got == 3 && lua_type(L, -2) == LUA_TSTRING && lua_isinteger(L, -1)) {
        return luaL_error(L, "%s", lua_tostring(L, -2));                // a loop has nobody to look at a second value
    }
    if (lua_isnil(L, -got) && lua_tointeger(L, lua_upvalueindex(2)) & CLOSES) {
        lua_settop(L, 0);
        lua_pushvalue(L, lua_upvalueindex(1));
        f_close(L);                         // it was only read
        lua_pushnil(L);
        return 1;
    }
    return got;
}

// Of the handle at 1, with the formats after it.
static int lines_of(lua_State *L, int closes) {
    int n = lua_gettop(L) - 1;
    luaL_argcheck(L, n <= FORMATS, FORMATS + 2, "too many arguments");
    check_formats(L, 2, n + 1);
    lua_pushinteger(L, n | closes);
    lua_insert(L, 2);
    lua_pushcclosure(L, next_line, n + 2);
    return 1;
}

static int f_lines(lua_State *L) {
    handle_at(L, 1);
    return lines_of(L, 0);
}

// --- writing, moving ----------------------------------------------------------------------------------------

// `len` bytes more to write. What goes to core 0 ends where a piece of the file does, so that none is read
// back to be completed; the rest stays in the buffer. NULL, or why not: then nothing is kept.
static const char *add(lua_State *L, file_t *f, const uint8_t *s, size_t len, int32_t *e) {
    const char *why = NULL;
    while (!why) {
        if (!f->len && len)
            grow(L, f);
        uint32_t whole = f->room - f->place % f->room;     // from `place` to the piece's end
        bool full = f->len >= whole, long_one = !f->len && len >= whole;
        if ((full || long_one) && !f->placed) {
            int64_t at;                     // appended to: only the end says where
            why = seek(f, 0, SOS_SEEK_END, &at, e) ? NULL : script_error();
        } else if (full) {
            stopped(L);
            why = put(NULL, f, f->buf, whole, e);
            f->len -= whole;
            memmove(f->buf, f->buf + whole, f->len);
            f->on = true;
        } else if (long_one) {
            size_t n = SOS_IO_MAX - f->place % SOS_IO_MAX;
            if (n > len)
                n = len - (f->place + (uint32_t)len) % f->room;
            stopped(L);
            why = put(NULL, f, s, n, e);
            f->on = true;
            s += n;
            len -= n;
        } else {
            uint32_t n = len < whole - f->len ? (uint32_t)len : whole - f->len;
            if (!n)
                break;
            memcpy(f->buf + f->len, s, n);
            f->len += n;
            f->dirty = true;                // now: a stop may be raised before the rest is in
            s += n;
            len -= n;
        }
    }
    if (why)
        f->len = 0;
    f->dirty = f->len;
    return why;
}

// The texts after the handle at 1.
static int f_write(lua_State *L) {
    handle_t *h = handle_at(L, 1);
    int32_t e = 0;
    int last = lua_gettop(L);
    if (h->std == STDOUT || h->std == STDERR) {
        for (int i = 2; i <= last; i++) {
            size_t len;
            const char *s = luaL_checklstring(L, i, &len);
            (h->std == STDERR ? script_print_err : script_print)(s, len);
        }
        lua_settop(L, 1);
        return 1;
    }
    file_t *f = file_of(L, h);
    if (!f->writes)
        return failed(L, f->name, "not open for writing", SOS_EBADF);
    for (int i = 2; i <= last; i++) {
        size_t len;
        const char *s = luaL_checklstring(L, i, &len), *why = NULL;
        if (!len)
            continue;
        if (!f->dirty && (f->len || f->ended)) {
            why = settle(L, f, &e);         // it was read from
            f->placed = f->placed && !f->appends;
        }
        if (!why)
            why = add(L, f, (const uint8_t *)s, len, &e);
        if (why)
            return failed(L, f->name, why, e);
    }
    lua_settop(L, 1);
    return 1;
}

static int f_flush(lua_State *L) {
    file_t *f = handle_at(L, 1)->f;         // none: a standard stream's, with nothing to write
    int32_t e;
    const char *why = f && f->dirty ? settle(L, f, &e) : NULL;
    if (why)
        return failed(L, f->name, why, e);
    lua_settop(L, 1);
    return 1;
}

static int f_seek(lua_State *L) {
    static const char *const names[] = {"set", "cur", "end", NULL};
    static const uint32_t whence[] = {SOS_SEEK_SET, SOS_SEEK_CUR, SOS_SEEK_END};
    handle_t *h = handle_at(L, 1);
    file_t *f = h->f;
    int how = luaL_checkoption(L, 2, "cur", names);
    int64_t to = luaL_optinteger(L, 3, 0), at;
    int32_t e;
    uint32_t ahead = 0;
    if (h->std)
        return failed(L, "standard file", "can't be moved in", SOS_EINVAL);
    if (whence[how] == SOS_SEEK_CUR && !to && !f->dirty) {
        ahead = f->len - f->at;             // only asked where it is: what was read ahead stays
    } else {
        const char *why = settle(L, f, &e);
        if (why)
            return failed(L, f->name, why, e);
    }
    if (!seek(f, to, whence[how], &at, &e))
        return failed(L, f->name, script_error(), e);
    lua_pushinteger(L, (lua_Integer)(at - ahead));
    return 1;
}

bool lua_file_close_lost(lua_State *L) {
    lua_gc(L, LUA_GCCOLLECT);               // it makes no request
    return close_lost(L);
}

// How much is held back is for lua_file.c to say: taken, and no more.
static int f_setvbuf(lua_State *L) {
    static const char *const modes[] = {"no", "full", "line", NULL};
    handle_at(L, 1);
    luaL_checkoption(L, 2, NULL, modes);
    lua_pushboolean(L, true);
    return 1;
}

// --- io.open -----------------------------------------------------------------------------------------------

static bool flags_of(const char *mode, uint32_t *flags) {
    bool plus = mode[0] && mode[1] == '+';
    if (mode[0] && strcmp(mode + 1 + plus, "") && strcmp(mode + 1 + plus, "b"))
        return false;
    *flags = plus ? SOS_O_RDWR : mode[0] == 'r' ? SOS_O_RDONLY : SOS_O_WRONLY;
    switch (mode[0]) {
    case 'r': return true;
    case 'w': *flags |= SOS_O_CREAT | SOS_O_TRUNC; return true;
    case 'a': *flags |= SOS_O_CREAT | SOS_O_APPEND; return true;
    default: return false;
    }
}

// A handle on the stack: 1; or failed()'s three.
static int open_file(lua_State *L, const char *name, uint32_t flags) {
    char path[SCRIPT_REQ_PATH_MAX];
    int32_t fd;
    const char *why = lua_file_path(path, name, &fd);
    if (why)
        return failed(L, name, why, fd);
    stopped(L);
    close_lost(L);
    handle_t *h = lua_newuserdatauv(L, sizeof(*h), 0);
    *h = (handle_t){0};
    luaL_setmetatable(L, HANDLE);
    file_t *f = new_file(L, name);          // before the call: this may run out of memory
    bool ok = call(SOS_CALL_OPEN, flags, 0666, path, strlen(path), &fd, NULL, NULL);
    if (!ok && (fd == SOS_EBUSY || fd == SOS_EMFILE || fd == SOS_ENFILE)) {
        if (lua_file_close_lost(L))         // one may be in the way
            ok = call(SOS_CALL_OPEN, flags, 0666, path, strlen(path), &fd, NULL, NULL);
    }
    if (!ok) {
        lua_pushnil(L);
        lua_rawsetp(L, LUA_REGISTRYINDEX, f);
        return failed(L, name, script_error(), fd);
    }
    f->fd = fd;
    f->reads = (flags & (SOS_O_WRONLY | SOS_O_RDWR)) != SOS_O_WRONLY;
    f->writes = (flags & (SOS_O_WRONLY | SOS_O_RDWR)) != SOS_O_RDONLY;
    f->appends = flags & SOS_O_APPEND;
    f->placed = !f->appends;
    f->next = files;
    files = f;
    h->f = f;
    return 1;
}

void lua_file_stopped(lua_State *L) { stopped(L); }

const char *lua_file_path(char path[SCRIPT_REQ_PATH_MAX], const char *name, int32_t *e) {
    *e = *name ? SOS_ENAMETOOLONG : SOS_ENOENT;
    if (!*name)
        return "no such file";
    return script_path_to(path, name) ? NULL : "path too long";
}

bool lua_file_ask(lua_State *L, uint32_t number, uint32_t a, const char *path, size_t len, int32_t *value) {
    stopped(L);
    if (call(number, a, 0, path, len, value, NULL, NULL))
        return true;
    return *value == SOS_EBUSY && lua_file_close_lost(L) && call(number, a, 0, path, len, value, NULL, NULL);
}

const char *lua_file_name(lua_State *L, int arg) {
    size_t len;
    const char *name = luaL_checklstring(L, arg, &len);
    luaL_argcheck(L, strlen(name) == len, arg, "the path contains a NUL byte");
    return name;
}

static int io_open(lua_State *L) {
    const char *name = lua_file_name(L, 1), *mode = luaL_optstring(L, 2, "r");
    uint32_t flags = 0;
    luaL_argcheck(L, flags_of(mode, &flags), 2, "invalid mode");
    return open_file(L, name, flags);
}

// --- the rest of io -----------------------------------------------------------------------------------------

// The default input (0) or output (1), put at 1 with the arguments after it.
static void default_first(lua_State *L, int which) {
    lua_rawgetp(L, LUA_REGISTRYINDEX, (const void *)&defaults[which]);
    handle_t *h = lua_touserdata(L, -1);
    if (!h->f && !h->std)
        luaL_error(L, "default %s file is closed", defaults[which]);
    lua_insert(L, 1);
}

static int io_read(lua_State *L) {
    default_first(L, 0);
    int last = lua_gettop(L);
    lua_remove(L, 1);                       // the formats' places are the caller's, for the errors
    lua_rawgetp(L, LUA_REGISTRYINDEX, (const void *)&defaults[0]);
    file_t *f = file_at(L, last);
    check_formats(L, 1, last - 1);
    return read_all(L, f, 1, last - 1);
}

static int io_write(lua_State *L) {
    for (int i = 1; i <= lua_gettop(L); i++)
        luaL_checkstring(L, i);
    default_first(L, 1);
    return f_write(L);
}

// io.input and io.output: with a name, that file opened; with a file, that one; the one there is then.
static int io_default(lua_State *L, int which, uint32_t flags) {
    if (!lua_isnoneornil(L, 1)) {
        if (lua_type(L, 1) == LUA_TSTRING || lua_type(L, 1) == LUA_TNUMBER) {
            if (open_file(L, lua_file_name(L, 1), flags) != 1) {
                return luaL_error(L, "%s", lua_tostring(L, -2));
            }
        } else {
            handle_at(L, 1);
            lua_settop(L, 1);
        }
        lua_rawsetp(L, LUA_REGISTRYINDEX, (const void *)&defaults[which]);
    }
    lua_rawgetp(L, LUA_REGISTRYINDEX, (const void *)&defaults[which]);
    return 1;
}

static int io_input(lua_State *L) { return io_default(L, 0, SOS_O_RDONLY); }
static int io_output(lua_State *L) { return io_default(L, 1, SOS_O_WRONLY | SOS_O_CREAT | SOS_O_TRUNC); }

static int io_flush(lua_State *L) {
    lua_settop(L, 0);
    default_first(L, 1);
    return f_flush(L);
}

static int io_close(lua_State *L) {
    if (lua_isnone(L, 1)) {                 // nil is a mistake, not the default
        lua_settop(L, 0);
        default_first(L, 1);
    }
    return f_close(L);
}

// With a name, the file is closed at its end, or by the loop when that is left (the fourth value).
static int io_lines(lua_State *L) {
    if (lua_isnoneornil(L, 1)) {
        if (lua_gettop(L))
            lua_remove(L, 1);
        default_first(L, 0);
        return lines_of(L, 0);
    }
    if (open_file(L, lua_file_name(L, 1), SOS_O_RDONLY) != 1) {
        return luaL_error(L, "%s", lua_tostring(L, -2));
    }
    lua_replace(L, 1);
    lines_of(L, CLOSES);
    lua_pushnil(L);
    lua_pushnil(L);
    lua_getupvalue(L, -3, 1);
    return 4;
}

static int io_type(lua_State *L) {
    luaL_checkany(L, 1);
    const handle_t *h = luaL_testudata(L, 1, HANDLE);
    if (h)
        lua_pushstring(L, h->f || h->std ? "file" : "closed file");
    else
        luaL_pushfail(L);
    return 1;
}

// A stream's handle, at `name` in the table on top, and as the default `which` (-1: none).
static void add_stream(lua_State *L, const char *name, int std, int which) {
    handle_t *h = lua_newuserdatauv(L, sizeof(*h), 0);
    h->f = NULL;
    h->std = std;
    luaL_setmetatable(L, HANDLE);
    if (which >= 0) {
        lua_pushvalue(L, -1);
        lua_rawsetp(L, LUA_REGISTRYINDEX, (const void *)&defaults[which]);
    }
    lua_setfield(L, -2, name);
}

void lua_file_push(lua_State *L, void (*stop)(lua_State *L)) {
    static const luaL_Reg methods[] = {
        {"read", f_read},   {"write", f_write}, {"lines", f_lines}, {"seek", f_seek},
        {"flush", f_flush}, {"close", f_close}, {"setvbuf", f_setvbuf}, {NULL, NULL},
    };
    static const luaL_Reg meta[] = {
        {"__close", f_scope_end}, {"__gc", f_lost}, {"__tostring", f_tostring}, {NULL, NULL},
    };
    static const luaL_Reg io[] = {
        {"close", io_close}, {"flush", io_flush}, {"input", io_input}, {"lines", io_lines}, {"open", io_open},
        {"output", io_output}, {"read", io_read}, {"type", io_type}, {"write", io_write}, {NULL, NULL},
    };
    stopped = stop;
    files = NULL;
    any_lost = false;
    luaL_newmetatable(L, HANDLE);
    luaL_setfuncs(L, meta, 0);
    luaL_newlib(L, methods);
    lua_setfield(L, -2, "__index");
    lua_pop(L, 1);
    luaL_newlib(L, io);
    add_stream(L, "stdin", STDIN, 0);
    add_stream(L, "stdout", STDOUT, 1);
    add_stream(L, "stderr", STDERR, -1);
}

bool lua_file_end(lua_State *L, char *why, size_t cap) {
    bool ok = lua_rawgetp(L, LUA_REGISTRYINDEX, (const void *)&files) != LUA_TSTRING;    // allocates nothing
    if (!ok)
        snprintf(why, cap, "%s", lua_tostring(L, -1));
    lua_pop(L, 1);
    for (file_t *f = files; f; f = f->next) {
        int32_t e;
        const char *w = f->dirty ? put(NULL, f, f->buf, f->len, &e) : NULL;
        f->dirty = false;
        if (w && ok)
            snprintf(why, cap, "a file it left open: %s: %s", f->name, w);
        ok = ok && !w;
    }
    files = NULL;
    return ok;
}
