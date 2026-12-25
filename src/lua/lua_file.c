// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// io.open and its handles (lua_file.h).

#include "lua/lua_file.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "lauxlib.h"

#include "core/core1_statics.h"
#include "files/openfiles_abi.h"
#include "script/script_core1.h"

#define HANDLE "io.file"                    // registry: the handles' metatable
#define BUFFER 1024u
#define WHY sizeof(((script_ans_t *)0)->error)
#define FORMATS 16                          // f:lines()'s most

typedef struct file {
    struct file *next;                      // in `files`, while it is open
    int32_t fd;
    bool reads, writes;
    bool dirty;                             // buf[0..len) is to be written; else buf[at..len) was read ahead
    bool lost;                              // its handle is gone
    uint32_t at, len;
    uint8_t buf[BUFFER];
    char name[];
} file_t;

// The files are the registry's, so what a lost one holds can still be written; a handle only points there.
typedef struct { file_t *f; } handle_t;     // NULL: closed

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
    return true;
}

// Nothing in the buffer, and core 0's place in the file is the script's. A failed write's data is dropped:
// the script has been told.
static const char *settle(lua_State *L, file_t *f, int32_t *e) {
    uint32_t len = f->len, ahead = f->len - f->at;
    bool dirty = f->dirty;
    f->at = f->len = 0;
    f->dirty = false;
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

static file_t *file_at(lua_State *L, int arg) {
    handle_t *h = luaL_checkudata(L, arg, HANDLE);
    if (!h->f)
        luaL_error(L, "attempt to use a closed file");
    return h->f;
}

static int f_close(lua_State *L) {
    file_t *f = file_at(L, 1);
    lua_pushstring(L, f->name);             // before anything is done: it may run out of memory
    ((handle_t *)lua_touserdata(L, 1))->f = NULL;
    char why[WHY];
    int32_t e;
    if (!shut(L, f, &e, why, sizeof(why)))
        return failed(L, lua_tostring(L, -1), why, e);
    lua_pushboolean(L, 1);
    return 1;
}

// A <close> variable's end. What couldn't be written is an error, unless there is one already.
static int f_scope_end(lua_State *L) {
    handle_t *h = luaL_checkudata(L, 1, HANDLE);
    bool error = !lua_isnoneornil(L, 2);
    lua_settop(L, 1);
    if (h->f && f_close(L) == 3 && !error) {
        lua_pop(L, 1);
        return lua_error(L);
    }
    return 0;
}

static int f_lost(lua_State *L) {
    handle_t *h = luaL_checkudata(L, 1, HANDLE);
    if (h->f) {
        h->f->lost = any_lost = true;
        h->f = NULL;
    }
    return 0;
}

static int f_tostring(lua_State *L) {
    handle_t *h = luaL_checkudata(L, 1, HANDLE);
    if (h->f)
        lua_pushfstring(L, "file (%s)", h->f->name);
    else
        lua_pushliteral(L, "file (closed)");
    return 1;
}

// --- reading ------------------------------------------------------------------------------------------------

// More read ahead, none being left; false: a failure. *end: there is no more.
static bool fill(lua_State *L, file_t *f, bool *end, int32_t *e) {
    const uint8_t *got;
    uint32_t n;
    stopped(L);
    f->at = f->len = 0;
    if (!call(SOS_CALL_READ, (uint32_t)f->fd, BUFFER, NULL, 0, e, &got, &n))
        return false;
    n = n < BUFFER ? n : BUFFER;
    memcpy(f->buf, got, n);
    f->len = n;
    *end = !n;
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
            uint32_t len;
            stopped(L);
            if (!call(SOS_CALL_READ, (uint32_t)f->fd, want < SOS_IO_MAX ? (uint32_t)want : SOS_IO_MAX, NULL, 0,
                      e, &got, &len))
                return -1;
            n = len < want ? len : want;
            luaL_addlstring(&b, (const char *)got, n);
            end = !n;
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

static void check_formats(lua_State *L, int first, int last) {
    for (int i = first; i <= last; i++) {
        if (lua_type(L, i) == LUA_TNUMBER) {
            luaL_argcheck(L, luaL_checkinteger(L, i) >= 0, i, "negative size");
            continue;
        }
        const char *p = luaL_checkstring(L, i);
        p += *p == '*';
        if (*p == 'n')
            luaL_argerror(L, i, "\"n\" isn't there: use tonumber() on a line");
        luaL_argcheck(L, *p == 'l' || *p == 'L' || *p == 'a', i, "invalid format");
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
                got = read_line(L, f, *p == 'L', &e);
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

// The iterator: upvalues are the handle, how many formats, and they.
static int next_line(lua_State *L) {
    handle_t *h = lua_touserdata(L, lua_upvalueindex(1));
    int n = (int)lua_tointeger(L, lua_upvalueindex(2));
    if (!h->f)
        return luaL_error(L, "file is already closed");
    lua_settop(L, 0);
    luaL_checkstack(L, n, "too many arguments");
    for (int i = 1; i <= n; i++)
        lua_pushvalue(L, lua_upvalueindex(2 + i));
    int got = read_all(L, h->f, 1, n);
    if (lua_isnil(L, -got) && got == 3 && lua_type(L, -2) == LUA_TSTRING && lua_isinteger(L, -1)) {
        lua_pop(L, 1);
        return lua_error(L);                // a loop has nobody to look at a second value
    }
    return got;
}

static int f_lines(lua_State *L) {
    file_at(L, 1);
    int n = lua_gettop(L) - 1;
    luaL_argcheck(L, n <= FORMATS, FORMATS + 2, "too many arguments");
    check_formats(L, 2, n + 1);
    lua_pushinteger(L, n);
    lua_insert(L, 2);
    lua_pushcclosure(L, next_line, n + 2);
    return 1;
}

// --- writing, moving ----------------------------------------------------------------------------------------

static int f_write(lua_State *L) {
    file_t *f = file_at(L, 1);
    int32_t e = 0;
    int last = lua_gettop(L);
    if (!f->writes)
        return failed(L, f->name, "not open for writing", SOS_EBADF);
    for (int i = 2; i <= last; i++) {
        size_t len;
        const char *s = luaL_checklstring(L, i, &len), *why = NULL;
        if (!len)
            continue;
        if (!f->dirty || len > BUFFER - f->len)
            why = settle(L, f, &e);
        if (!why && len >= BUFFER) {
            stopped(L);
            why = put(L, f, (const uint8_t *)s, len, &e);
        } else if (!why) {
            memcpy(f->buf + f->len, s, len);
            f->len += (uint32_t)len;
            f->dirty = true;
        }
        if (why)
            return failed(L, f->name, why, e);
    }
    lua_settop(L, 1);
    return 1;
}

static int f_flush(lua_State *L) {
    file_t *f = file_at(L, 1);
    int32_t e;
    const char *why = f->dirty ? settle(L, f, &e) : NULL;
    if (why)
        return failed(L, f->name, why, e);
    lua_settop(L, 1);
    return 1;
}

static int f_seek(lua_State *L) {
    static const char *const names[] = {"set", "cur", "end", NULL};
    static const uint32_t whence[] = {SOS_SEEK_SET, SOS_SEEK_CUR, SOS_SEEK_END};
    file_t *f = file_at(L, 1);
    int how = luaL_checkoption(L, 2, "cur", names);
    int64_t to = luaL_optinteger(L, 3, 0), at;
    int32_t e;
    uint32_t ahead = 0;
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

static int io_open(lua_State *L) {
    size_t name_len;
    const char *name = luaL_checklstring(L, 1, &name_len), *mode = luaL_optstring(L, 2, "r");
    char path[SCRIPT_REQ_PATH_MAX];
    uint32_t flags = 0;
    int32_t fd;
    luaL_argcheck(L, strlen(name) == name_len, 1, "the path contains a NUL byte");
    luaL_argcheck(L, flags_of(mode, &flags), 2, "invalid mode");
    if (!script_path_to(path, name))
        return failed(L, name, "path too long", SOS_ENAMETOOLONG);
    stopped(L);
    close_lost(L);
    handle_t *h = lua_newuserdatauv(L, sizeof(*h), 0);
    h->f = NULL;
    luaL_setmetatable(L, HANDLE);
    file_t *f = lua_newuserdatauv(L, sizeof(*f) + name_len + 1, 0);
    memset(f, 0, offsetof(file_t, buf));
    memcpy(f->name, name, name_len + 1);
    lua_rawsetp(L, LUA_REGISTRYINDEX, f);   // before the call: this may run out of memory
    bool ok = call(SOS_CALL_OPEN, flags, 0666, path, strlen(path), &fd, NULL, NULL);
    if (!ok && (fd == SOS_EBUSY || fd == SOS_EMFILE || fd == SOS_ENFILE)) {
        lua_gc(L, LUA_GCCOLLECT);           // a lost file may be in the way; this makes no request
        if (close_lost(L))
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
    f->next = files;
    files = f;
    h->f = f;
    return 1;
}

void lua_file_push(lua_State *L, void (*stop)(lua_State *L)) {
    static const luaL_Reg methods[] = {
        {"read", f_read},   {"write", f_write}, {"lines", f_lines}, {"seek", f_seek},
        {"flush", f_flush}, {"close", f_close}, {NULL, NULL},
    };
    static const luaL_Reg meta[] = {
        {"__close", f_scope_end}, {"__gc", f_lost}, {"__tostring", f_tostring}, {NULL, NULL},
    };
    static const luaL_Reg io[] = {{"open", io_open}, {NULL, NULL}};
    stopped = stop;
    files = NULL;
    any_lost = false;
    luaL_newmetatable(L, HANDLE);
    luaL_setfuncs(L, meta, 0);
    luaL_newlib(L, methods);
    lua_setfield(L, -2, "__index");
    lua_pop(L, 1);
    luaL_newlib(L, io);
}

bool lua_file_end(char *why, size_t cap) {
    bool ok = true;
    for (file_t *f = files; f; f = f->next) {
        int32_t e;
        const char *w = f->dirty ? put(NULL, f, f->buf, f->len, &e) : NULL;
        f->dirty = false;
        if (w && ok)
            snprintf(why, cap, "%s: %s", f->name, w);
        ok = ok && !w;
    }
    files = NULL;
    return ok;
}
