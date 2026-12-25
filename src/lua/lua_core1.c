// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The Lua interpreter on core 1. Runs one script at a time (script_job, set up by core 0) in a
// fresh Lua state with the safe standard libraries (base, string, table, math, utf8, coroutine,
// and package with its searchers replaced; no io, os or debug) plus `sos`, SOS's own library.
// Chunks load as text only: no precompiled bytecode (lua_sandbox.h). Everything that touches the
// system goes to core 0 as a request (script_bridge.h); this file only computes and waits.

#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "hardware/sync.h"
#include "pico/multicore.h"
#include "pico/stdlib.h"

// First: the Lua headers keep the definitions it makes for them (as for the Lua sources).
#include "lua/lua_port.h"

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"

#include "core/core1.h"
#include "core/core1_statics.h"
#include "core/core1_tick.h"
#include "core/fault.h"
#include "core/health.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "files/path.h"
#include "files/partname.h"
#include "script/script_bridge.h"
#include "script/script_core1.h"
#include "lua/lua_complete.h"
#include "lua/lua_guard.h"
#include "lua/lua_repl.h"
#include "lua/lua_sandbox.h"
#include "lua/lua_script.h"
#include "script/script_codec.h"
#include "lua/lua_core1.h"
#include "lua/lua_date.h"
#include "script/script_hash.h"
#include "lua/lua_headers.h"
#include "script/script_http_ask.h"
#include "lua/lua_json.h"
#include "lua/lua_la.h"
#include "lua/lua_dir.h"
#include "lua/lua_stdin.h"
#include "script/script_health.h"
#include "lua/lua_info.h"
#include "lua/lua_fp.h"
#include "lua/lua_input.h"
#include "lua/lua_screen.h"
#if SOS_HAVE_FILES && SOS_HAVE_MAIL
#include "lua/lua_mail.h"
#endif
#include "lua/lua_mem.h"
#include "lua/lua_os.h"
#if SOS_HAVE_FILES
#include "lua/lua_file.h"
#include "lua/lua_lfs.h"
#endif
#include "lua/lua_sleep.h"
#include "net/http.h"

CORE1_STATIC_LUA static lua_mem_t mem;               // the running script's memory (lua_mem.h)

void sos_lua_write(const char *s, size_t len) { script_print(s, len); }        // lua_port.h

// --- Lua state plumbing ----------------------------------------------------------------------

// All allocations go through lua_mem_alloc() (lua_mem.h): the heap is shared with core 0 (malloc is
// mutex-protected with pico_multicore), and each script gets a hard limit and leaves the heap's
// reserve free (#710).

CORE1_STATIC_LUA static lua_State *main_L;               // the running script's state (its main thread)

// --- the stop check: a tick on core 1 ----------------------------------------------------------
//
// Ctrl-C, `core1 stop` and the `core1` health check's heartbeat need the VM to call back now and
// then. Any count hook makes the VM take its hook path before every instruction, whatever the
// count, which halved script speed (#1431). So no hook is installed while a script simply runs.
// Instead a hardware timer alarm, whose interrupt runs on core 1, the core running the VM, installs
// a count hook of 1 on the running thread every CORE1_TICK_US. lua_sethook() may be called that way
// ("during a signal", ldebug.c); the VM notices it at its next call, return or jump.
//
// The hook then runs once: one heartbeat, and either interrupt() (a stop was asked) or it removes
// itself. So the heartbeat still comes from the VM running Lua code, and a script stuck in one C
// call still shows no progress. Each tick costs one instruction's hook path.
//
// A hook belongs to one thread (coroutine), so the interrupt needs the one running: running_L,
// kept by sos_lua_resume() (coroutine.resume and wrap) and cleared by sos_lua_closing() before
// lua_close() frees the state. Both run on core 1, so a plain store is all the interrupt needs.
//
// While core 0 writes flash it pauses core 1 with its interrupts off (flash_safe_execute), and
// the tick waits for that like everything else on core 1. The tick is the runner's
// (core/core1_tick.h), on while the job runs; it finds no thread before the state is open.

static void hook(lua_State *L, lua_Debug *ar);

// The thread the VM runs: main_L or a coroutine; NULL: none.
CORE1_STATIC_LUA static lua_State *volatile running_L;

#ifdef SOS_TEST_COMMANDS
CORE1_STATIC_LUA static volatile bool fault_in_tick;        // sos.fault("irq")
#endif

// The runner's tick (lua_kind.tick), from an interrupt on core 1.
static void lua_tick(void) {
#ifdef SOS_TEST_COMMANDS
    if (fault_in_tick)
        __asm volatile("udf #0");
#endif
    lua_State *L = running_L;
    if (L)
        lua_sethook(L, hook, LUA_MASKCOUNT, 1);
}

// os.exit(): the script ends as if stopped, but with its own status.
CORE1_STATIC_LUA static bool leaving;

// A coroutine that called os.exit(), or resumed one that did, is over: so is the thread it goes back to.
static void leave_too(lua_State *from) {
    if (leaving && from)
        lua_sethook(from, hook, LUA_MASKCOUNT, 1);
}

// coroutine.resume and coroutine.wrap's lua_resume (lua_port.h, lcorolib.c only): the coroutine
// is the running thread until it yields, returns or fails, and then the one that resumed it is
// again. lua_resume() sets it (sos_lua_resuming()) only once its own checks are past: one that
// fails ("cannot resume dead coroutine") can raise a memory error in the resumer, which skips the
// restore here, and running_L must then still be the resumer. Once the coroutine runs, lua_resume()
// returns whatever happens in it.
int sos_lua_resume(lua_State *co, lua_State *from, int nargs, int *nresults) {
    lua_State *was = running_L;
    int r = lua_resume(co, from, nargs, nresults);
    running_L = was;
    leave_too(from);
    return r;
}

// luai_userstateresume (lua_port.h): lua_resume() is about to run the coroutine.
void sos_lua_resuming(lua_State *co) {
    running_L = co;
}

// coroutine.close, and coroutine.wrap after an error, close a coroutine's to-be-closed variables:
// that runs its code too, so it is the running thread meanwhile. Closing the running coroutine
// doesn't return here; the lua_resume() that started it restores running_L.
int sos_lua_closethread(lua_State *co, lua_State *from) {
    lua_State *was = running_L;
    running_L = co;
    lua_sandbox_hooks_on(co);               // the stop check, for the code that closing runs
    int r = lua_closethread(co, from);
    running_L = was;
    leave_too(from);
    return r;
}

// lua_close()'s last step before it frees the state (lua_port.h, luai_userstateclose): no more
// hooks from the tick. The to-be-closed variables it ran before this could still be stopped.
void sos_lua_closing(lua_State *L) {
    (void)L;
    running_L = NULL;
}

// os.exit()'s, once `leaving`.
CORE1_STATIC_LUA static int leave_status;
CORE1_STATIC_LUA static uint64_t started_us;

static bool ending(void) { return leaving || core1_stop_asked(); }

// Stop the script: Ctrl-C, or its shell has gone (core1_stop_asked()). The error alone isn't
// enough, since a script's pcall can catch it and carry on. So from now on the hook runs before
// every instruction, in this thread and the main one, and raises the error again: the script ends
// as soon as it runs any code outside a pcall, and its main chunk is never inside one.
// (Coroutines copy the hook from the thread that creates them, and end the same way; one that
// is resumed later gets the tick's hook.)
static int interrupt(lua_State *L) {
    lua_sethook(L, hook, LUA_MASKCOUNT, 1);
    if (main_L && main_L != L)
        lua_sethook(main_L, hook, LUA_MASKCOUNT, 1);
    return luaL_error(L, "interrupted");
}

// The pattern matcher's own check (lstrlib_sos.c, #483): a match that backtracks runs in C,
// where the hook never fires; this lets Ctrl-C and `core1 stop` end it as they end a loop.
void sos_lua_match_tick(lua_State *L) {
    core1_pulse.beats++;
    if (ending())
        interrupt(L);
}

static void hook(lua_State *L, lua_Debug *ar) {
    (void)ar;
    core1_pulse.beats++;                       // the `core1` health check's heartbeat
    if (ending())
        interrupt(L);
    else
        // Done until the next tick. This also ends the every-instruction hook interrupt() left
        // once the stop is over: the prompt's next line, or a coroutine resumed later (#518).
        lua_sethook(L, NULL, 0, 0);
}

static int traceback(lua_State *L) {
    const char *msg = lua_tostring(L, 1);
    luaL_traceback(L, L, msg ? msg : "(error object is not a string)", 1);
    return 1;
}

// --- the sos library -------------------------------------------------------------------------

// `p` resolved against the job's working directory, where the next request has its path.
static const char *path_of(lua_State *L, const char *p) {
    const char *path = script_path(p);
    if (!path)
        luaL_error(L, "path too long: %s", p);
    return path;
}

// The same for a script's path argument.
static const char *path_arg(lua_State *L, int arg) {
    return path_of(L, luaL_checkstring(L, arg));
}

// ... into a buffer, for what makes more than one request.
static void resolve_path(lua_State *L, const char *p, char out[SCRIPT_REQ_PATH_MAX]) {
    if (!script_path_to(out, p))
        luaL_error(L, "path too long: %s", p);
}

static int fail_with(lua_State *L, const char *why) {
    lua_pushnil(L);
    lua_pushstring(L, why);
    return 2;
}

static int fail(lua_State *L) { return fail_with(L, script_error()); }

// true, or nil and why.
static int done(lua_State *L, script_result_t r) {
    if (r != SCRIPT_OK)
        return fail(L);
    lua_pushboolean(L, 1);
    return 1;
}

static int l_print(lua_State *L) {
    int n = lua_gettop(L);
    for (int i = 1; i <= n; i++) {
        size_t len;
        const char *s = luaL_tolstring(L, i, &len);
        if (i > 1)
            sos_lua_write("\t", 1);
        sos_lua_write(s, len);
        lua_pop(L, 1);
    }
    sos_lua_write("\n", 1);
    return 0;
}

// sos.log(message [, level]): a line in the log (the user facility, tagged with the script), at
// "notice" unless a level ("err", "warning", "notice", "info", "debug") is given.
static int l_log(lua_State *L) {
    static const char *const levels[] = {"err", "warning", "notice", "info", "debug", NULL};
    size_t len;
    const char *s = luaL_checklstring(L, 1, &len);
    int level = SOS_LOG_ERR + luaL_checkoption(L, 2, "notice", levels);
    script_log((unsigned)level, s, len);
    return 0;
}

// sos.reboot([why]): restart the board (refused in the first SCRIPT_REBOOT_MIN_S after boot). Returns
// only when refused: nil and why.
static int l_reboot(lua_State *L) {
    size_t len = 0;
    const char *why = luaL_optlstring(L, 1, "", &len);
    script_reboot(why, len);
    if (core1_stop_asked())
        return interrupt(L);
    return fail(L);
}

// The zone the script started with (script_job.tz_rule), parsed into *r: r, or NULL for UTC (none
// set, or a saved rule that doesn't parse, which `timectl` reports).
static const tzrule_t *zone(tzrule_t *r) {
    return script_job.tz_name[0] && tzrule_parse(script_job.tz_rule, r, NULL) ? r : NULL;
}

// sos.time(): seconds since 1970 (UTC), or nil and why if the clock isn't set. sos.time(table):
// that date and time (UTC) in seconds, as os.time() (lua_date.c; no clock needed).
// sos.localtime(table): the same with the table read as local time in the board's zone.
static int time_of(lua_State *L, bool local) {
    tzrule_t r;
    if (local || !lua_isnoneornil(L, 1)) {
        lua_pushinteger(L, (lua_Integer)lua_date_from_table(L, 1, local ? zone(&r) : NULL));
        return 1;
    }
    int64_t t;
    if (script_time(&t) != SCRIPT_OK)
        return fail(L);
    lua_pushinteger(L, (lua_Integer)t);
    return 1;
}

static int l_time(lua_State *L) { return time_of(L, false); }
static int l_localtime(lua_State *L) { return time_of(L, true); }

// sos.date([format [, t]]): like os.date, in UTC (lua_date.c). Without t, the time now: nil and
// why if the clock isn't set. sos.localdate: the same in the board's zone ("!" still means UTC).
static int date_of(lua_State *L, bool local) {
    const char *fmt = luaL_optstring(L, 1, LUA_DATE_DEFAULT);
    int64_t t;
    if (lua_isnoneornil(L, 2)) {
        if (script_time(&t) != SCRIPT_OK)
            return fail(L);
    } else {
        t = (int64_t)luaL_checkinteger(L, 2);
    }
    tzrule_t r;
    lua_date_push(L, fmt, t, local ? zone(&r) : NULL);
    return 1;
}

static int l_date(lua_State *L) { return date_of(L, false); }
static int l_localdate(lua_State *L) { return date_of(L, true); }

// sos.zone(): the board's time zone as the script started with it: its name and POSIX rule, or
// "UTC" and nil when none is set (or its saved rule isn't usable).
static int l_zone(lua_State *L) {
    tzrule_t r;
    if (!zone(&r)) {
        lua_pushliteral(L, "UTC");
        lua_pushnil(L);
        return 2;
    }
    lua_pushstring(L, script_job.tz_name);
    lua_pushstring(L, script_job.tz_rule);
    return 2;
}

static int l_uptime(lua_State *L) {
    lua_pushnumber(L, (lua_Number)time_us_64() / 1e6);
    return 1;
}

static int l_sleep(lua_State *L) {
    uint64_t until = lua_sleep_until(time_us_64(), (int64_t)luaL_checkinteger(L, 1));
    return script_wait_until(until) == SCRIPT_STOPPED ? interrupt(L) : 0;
}

#ifdef SOS_TEST_COMMANDS
// sos.spin(ms), test builds only: a C loop on core 1 that runs no Lua instruction, so neither the
// hook (Ctrl-C, `core1 stop`) nor the `core1` health check's heartbeat sees it until it returns. For
// the board run of docs/design/health.md §9.5. At most two minutes.
static int l_spin(lua_State *L) {
    lua_Integer ms = luaL_checkinteger(L, 1);
    if (ms < 0 || ms > 120000)
        return luaL_error(L, "spin: 0 to 120000 ms");
    uint64_t until = time_us_64() + (uint64_t)ms * 1000;
    while (time_us_64() < until)
        tight_loop_contents();
    return 0;
}

// sos.crash_canary(), test builds only (#295): `crash canary` on core 1. Overruns a stack buffer
// in a protected function (fault.c), so the canary's check fails on this core and the board
// resets; the next boot's "stack smashing detected on core 1, ..." shows the record names the
// core. Doesn't return.
static int l_crash_canary(lua_State *L) {
    (void)L;
    fault_test_canary();
    return 0;
}

#if LUA_ARENA
// The word past the top of core 1's stack: the heap's, neither written nor run by core 1.
static volatile uint32_t *past_stack(void) {
    uint32_t here;
    volatile uint32_t *p = (volatile uint32_t *)((uintptr_t)&here & ~31u);
    while (core1_owns((const void *)(uintptr_t)p, 4))
        p++;
    return p;
}

// Fault while core 0 waits for this core before a flash write (core/flashop.c): with interrupts off
// its request isn't answered. The next write within 20 s; else returns.
static void fault_in_flash_wait(void) {
    uint32_t irqs = save_and_disable_interrupts();
    uint64_t until = time_us_64() + 20000000;
    while (!multicore_fifo_rvalid() && time_us_64() < until)
        core1_pulse.beats++;
    if (multicore_fifo_rvalid()) {
        busy_wait_us(100000);
        fault_test("fault");
    }
    restore_interrupts(irqs);
}

// sos.fault(how), test builds only: what core 1 must not be able to do, done on purpose
// (docs/design/lua-arena.md §5.5, §5.6). "read" is allowed, and returns true; a write that gets
// through returns false; everything else ends the script, "irq" resets the board.
static int l_fault(lua_State *L) {
    static const char *const how[] = {"read", "bss", "block", "stack", "arena", "end", "code",
                                      "overflow", "panic", "assert", "canary", "undefined", "hang",
                                      "irq", "flash", NULL};
    const core1_mem_t *m = script_job.mem;
    volatile uint32_t *p = NULL;
    switch (luaL_checkoption(L, 1, NULL, how)) {
    case 0:                                         // all of core 0's memory can be read
        for (const volatile uint32_t *q = (const uint32_t *)SRAM_BASE; q < (const uint32_t *)SRAM_END;
             q += 256)
            (void)*q;
        lua_pushboolean(L, true);
        return 1;
    case 1: p = (volatile uint32_t *)&core1_task.state; break;
    case 2: p = (volatile uint32_t *)(void *)(m->block - 4); break;
    case 3: p = past_stack(); break;
    case 4:
        if (m->arena < (uint8_t *)XIP_BASE + 0x01000000u || m->arena >= (uint8_t *)SRAM_BASE)
            return luaL_error(L, "an arena in SRAM has the script's own block before it");
        p = (volatile uint32_t *)(void *)(m->arena - 4);
        break;
    case 5: p = (volatile uint32_t *)(void *)(m->arena + m->arena_len); break;
    case 6: ((void (*)(void))((uintptr_t)past_stack() | 1))(); break;     // no-execute
    case 7: fault_test("stack"); break;
    case 8: fault_test("panic"); break;
    case 9: __assert_func("", 0, NULL, "sos.fault"); break;
    case 10: fault_test_canary(); break;
    case 11: fault_test("fault"); break;
    case 12: fault_test("hang"); break;
    case 13:
        fault_in_tick = true;
        fault_test("hang");
        break;
    default: fault_in_flash_wait();
    }
    if (p)
        *p = *p;                                    // the same value: harmless if it gets through
    lua_pushboolean(L, false);
    return 1;
}
#endif
#endif

// Read the whole file at `path`: pushes its contents, or pushes nothing when the result isn't SCRIPT_OK
// (script_error() says why). With `run` the file is the script's own, opened to run.
static script_result_t read_file(lua_State *L, const char *path, bool run) {
    luaL_Buffer b;
    luaL_buffinit(L, &b);
    script_file_mark_t mark;
    for (uint32_t off = 0, n;; off += n) {
        const uint8_t *data;
        script_result_t r = run ? script_read_to_run(path, off, &mark, &data, &n)
                                : script_read(path, off, &data, &n);
        if (r != SCRIPT_OK) {
            luaL_pushresult(&b);
            lua_pop(L, 1);
            return r;
        }
        if (n == 0)
            break;
        luaL_addlstring(&b, (const char *)data, n);
    }
    luaL_pushresult(&b);
    return SCRIPT_OK;
}

// sos.read(path): the whole file. With an offset, lua_read_push()'s range over range_chunk().
static int l_read(lua_State *L) {
    return read_file(L, path_arg(L, 1), false) == SCRIPT_OK ? 1 : fail(L);
}

// load_script()'s read of the script's own file, opened to run.
static int l_read_script(lua_State *L) {
    return read_file(L, path_arg(L, 1), true) == SCRIPT_OK ? 1 : fail(L);
}

// sos.lines's chunk reader (lua_stdin.h): chunk(path, offset, id, stamp) -> the bytes there
// ("" at the end) and the file's mark as two integers (lua_mark_push()), or nil and why. Not in
// the sos table.
static int l_read_chunk(lua_State *L) {
    const char *path = path_arg(L, 1);
    lua_Integer off = luaL_checkinteger(L, 2);
    script_file_mark_t mark = lua_mark_check(L, 3);
    if (off < 0 || off > 0xffffffff)
        return luaL_error(L, "a file past 4 GiB");
    if (core1_stop_asked())
        return interrupt(L);
    const uint8_t *data;
    uint32_t len;
    if (script_read_marked(path, (uint32_t)off, &mark, &data, &len) != SCRIPT_OK)
        return fail(L);
    lua_pushlstring(L, (const char *)data, len);
    lua_mark_push(L, &mark);
    return 3;
}

_Static_assert(LUA_READ_CHUNK == SCRIPT_REQ_DATA, "a short chunk means the file's end");

// sos.read(path, offset)'s chunk reader (lua_read_chunk_fn, lua_stdin.h): the path is the
// argument at 1. The bytes are good until the next request.
static int range_chunk(lua_State *L, uint32_t offset, script_file_mark_t *mark, const char **data,
                       size_t *len) {
    const char *path = path_arg(L, 1);
    if (core1_stop_asked())
        interrupt(L);                           // raises
    const uint8_t *bytes;
    uint32_t n;
    if (script_read_marked(path, offset, mark, &bytes, &n) != SCRIPT_OK) {
        fail(L);
        return -1;
    }
    *data = (const char *)bytes;
    *len = n;
    return 0;
}

static int write_file(lua_State *L, bool append) {
    const char *path = path_arg(L, 1);
    size_t len;
    const char *s = luaL_checklstring(L, 2, &len);
    return done(L, script_write(path, append, s, len));
}

// sos.rename(from, to [, replace]): to must not exist, unless replace is true and it's a file.
static int l_rename(lua_State *L) {
    char from[SCRIPT_REQ_PATH_MAX], to[SCRIPT_REQ_PATH_MAX];
    resolve_path(L, luaL_checkstring(L, 1), from);
    resolve_path(L, luaL_checkstring(L, 2), to);
    return done(L, script_rename(from, to, lua_toboolean(L, 3)));
}

// sos.copy(from, to): the file's bytes copied, 4 KB a request each way; returns the size. to is
// created or replaced. A failure after part of it was written removes the copy.
static int l_copy(lua_State *L) {
    char from[SCRIPT_REQ_PATH_MAX], to[SCRIPT_REQ_PATH_MAX];
    resolve_path(L, luaL_checkstring(L, 1), from);
    resolve_path(L, luaL_checkstring(L, 2), to);
    uint64_t size;
    script_fail_t why;
    switch (script_copy(from, to, &size, &why)) {
    case SCRIPT_OK:
        lua_pushinteger(L, (lua_Integer)size);
        return 1;
    case SCRIPT_STOPPED: return interrupt(L);   // Ctrl-C: what was copied stays
    case SCRIPT_SAME: return luaL_error(L, "source and destination are the same");
    case SCRIPT_TOO_LARGE: return fail_with(L, "file too large to copy (4 GB)");
    default: break;
    }
    if (why.compared)
        return fail_with(L, why.text);
    lua_pushnil(L);
    lua_pushfstring(L, "%s: %s", luaL_checkstring(L, why.writing ? 2 : 1), why.text);
    return 2;
}

// sos.stat(path): {size=, dir=, time=}, or nil and why ("no such file" if nothing is there).
static int l_stat(lua_State *L) {
    script_stat_t st;
    if (script_stat(path_arg(L, 1), &st) != SCRIPT_OK)
        return fail(L);
    lua_createtable(L, 0, 3);
    lua_pushinteger(L, (lua_Integer)st.size);
    lua_setfield(L, -2, "size");
    lua_pushboolean(L, st.dir);
    lua_setfield(L, -2, "dir");
    if (st.dated) {
        lua_pushinteger(L, (lua_Integer)st.time);
        lua_setfield(L, -2, "time");
    }
    return 1;
}

// sos.exists(path): true or false; nil and why if it can't tell (no card).
static int l_exists(lua_State *L) {
    script_stat_t st;
    script_result_t r = script_stat(path_arg(L, 1), &st);
    if (r != SCRIPT_NOT_FOUND)
        return done(L, r);
    lua_pushboolean(L, 0);
    return 1;
}

static int l_write(lua_State *L) { return write_file(L, false); }
static int l_append(lua_State *L) { return write_file(L, true); }

// sos.dir's and sos.list's pages (lua_dir.h): one request each, after the place *resume.
static const char *list_page(lua_State *L, const char *path, uint64_t *resume, uint32_t *id,
                             const uint8_t **data, uint32_t *len, int64_t *count) {
    if (core1_stop_asked())
        interrupt(L);                           // raises
    return script_list(path, resume, id, data, len, count) == SCRIPT_OK ? NULL : script_error();
}

// A sos.dir loop ended early: core 0 lets go of its directory now.
static void list_close(lua_State *L, const char *path) {
    (void)L;
    script_list_close(path);
}

// sos.list([path]): every entry in one table (lua_dir.h). sos.dir([path]): an iterator.
static int l_list(lua_State *L) {
    if (lua_gettop(L) == 0)
        lua_pushstring(L, ".");
    return lua_dir_list(L, path_arg(L, 1));
}

static int l_dir(lua_State *L) {
    if (lua_gettop(L) == 0)
        lua_pushstring(L, ".");
    return lua_dir_open(L, path_arg(L, 1));
}

static int l_remove(lua_State *L) { return done(L, script_remove(path_arg(L, 1))); }
static int l_mkdir(lua_State *L) { return done(L, script_mkdir(path_arg(L, 1))); }

// A request answered "interrupted" because the script is being stopped: stop now.
static void check_cancel(lua_State *L) {
    if (core1_stop_asked())
        interrupt(L);
}

// --- sos.http ----------------------------------------------------------------------------------
//
// sos.http.request(opts), sos.http.get(url [, opts]), sos.http.post(url, body [, opts]): one
// HTTPS request (net/http.h), made by core 0. Returns a table {status, reason, headers, body},
// whatever the status, or nil and an error when there's no response (bad options, DNS, TLS,
// timeout, a body larger than max_body). The whole body is read into a string.

#define HTTP_LUA_BODY_MAX   (32 * 1024)     // default max_body: a script has 128 KB in all

#define TOO_LARGE "response body larger than %I bytes (max_body)"

#define HTTP_CLOSER "sos.http.closer"       // registry: metatable of the to-be-closed guard

// __close of the guard that http_request() keeps in a to-be-closed slot: however the call ends
// (an error, "not enough memory" while the body grows, Ctrl-C, max_body), a request left
// unfinished is dropped, so it doesn't hold a TLS connection while the script goes on.
// (A coroutine that dies with an error isn't unwound until coroutine.close(); core 0 then drops
// the request with the next one, at the end of the prompt line, or when the script ends.)
static int http_closer(lua_State *L) {
    (void)L;
    script_http_close();
    return 0;
}

// Push the option's value and return its type: what the table itself holds, no metamethods, so
// that reading an option never runs a script's code.
static int opt_get(lua_State *L, int t, const char *name) {
    lua_pushstring(L, name);
    return lua_rawget(L, t);
}

// The string field `name` of table t, or NULL if it's nil. It stays on the stack (which keeps
// it alive for core 0 to read). No NUL bytes: they'd cut the text short.
static const char *opt_string(lua_State *L, int t, const char *name) {
    if (opt_get(L, t, name) == LUA_TNIL)
        return NULL;
    if (lua_type(L, -1) != LUA_TSTRING)
        luaL_error(L, "'%s' must be a string", name);
    size_t len;
    const char *s = lua_tolstring(L, -1, &len);
    if (strlen(s) != len && strcmp(name, "body"))
        luaL_error(L, "'%s' contains a NUL byte", name);
    return s;
}

static lua_Integer opt_integer(lua_State *L, int t, const char *name, lua_Integer def,
                               lua_Integer min, lua_Integer max) {
    opt_get(L, t, name);
    lua_Integer v = def;
    if (!lua_isnil(L, -1)) {
        int ok;
        v = lua_tointegerx(L, -1, &ok);
        if (!ok || v < min || v > max)
            luaL_error(L, "'%s' must be an integer from %I to %I", name, min, max);
    }
    lua_pop(L, 1);
    return v;
}

// Turn the headers table at index h into "Name: value" strings, kept in a new table pushed on
// the stack, with pointers to them in lines[] (NULL-terminated). A Content-Type header becomes
// *content_type, since the client sends that one itself.
static void header_lines(lua_State *L, int h, const char **lines, const char **content_type) {
    lua_newtable(L);
    int keep = lua_gettop(L), n = 0;
    lua_pushnil(L);
    while (lua_next(L, h)) {                    // key at -2, value at -1
        size_t klen, vlen;
        if (lua_type(L, -2) != LUA_TSTRING || (lua_type(L, -1) != LUA_TSTRING &&
                                               lua_type(L, -1) != LUA_TNUMBER))
            luaL_error(L, "headers must map names to strings");
        lua_pushvalue(L, -1);                   // a copy: tostring on a number changes it
        const char *k = lua_tolstring(L, -3, &klen);
        const char *v = lua_tolstring(L, -1, &vlen);
        if (strlen(k) != klen || strlen(v) != vlen)
            luaL_error(L, "header '%s' contains a NUL byte", k);
        if (!strcasecmp(k, "content-type")) {
            *content_type = v;
            lua_setfield(L, keep, "content-type");
        } else {
            if (n == SCRIPT_HTTP_HEADERS_MAX)
                luaL_error(L, "more than %d headers", SCRIPT_HTTP_HEADERS_MAX);
            lines[n] = lua_pushfstring(L, "%s: %s", k, v);
            lua_rawseti(L, keep, ++n);
            lua_pop(L, 1);                      // the copy
        }
        lua_pop(L, 1);                          // the value; the key stays for lua_next
    }
    lines[n] = NULL;
}

static void set_int(lua_State *L, const char *name, lua_Integer v) {
    lua_pushinteger(L, v);
    lua_setfield(L, -2, name);
}

// The timings from the answer that ended the body, as fields of the response table on top.
static void push_stats(lua_State *L, const script_http_stats_t *s) {
    set_int(L, "redirects", s->redirects);
    set_int(L, "headers_ms", s->headers_ms);
    set_int(L, "elapsed_ms", s->elapsed_ms);
    if (s->decoded) {
        lua_pushboolean(L, 1);
        lua_setfield(L, -2, "decoded");
    }
    if (!s->tls)
        return;
    lua_createtable(L, 0, 6);
    lua_pushstring(L, s->tls12 ? "1.2" : "1.3");
    lua_setfield(L, -2, "version");
    set_int(L, "handshake_ms", s->handshake_us / 1000);
    set_int(L, "longest_step_us", s->longest_step_us);
    set_int(L, "heap_peak", s->heap_peak);
    lua_pushboolean(L, s->dates_unchecked);
    lua_setfield(L, -2, "dates_unchecked");
    if (s->cert) {
        lua_createtable(L, 0, 4);
        lua_pushstring(L, s->cert_subject);
        lua_setfield(L, -2, "subject");
        lua_pushstring(L, s->cert_issuer);
        lua_setfield(L, -2, "issuer");
        if (s->cert_not_before) {
            lua_pushinteger(L, (lua_Integer)s->cert_not_before);
            lua_setfield(L, -2, "not_before");
        }
        if (s->cert_not_after) {
            lua_pushinteger(L, (lua_Integer)s->cert_not_after);
            lua_setfield(L, -2, "not_after");
        }
        lua_setfield(L, -2, "cert");
    }
    lua_setfield(L, -2, "tls");
}

// Finish the response table under the body on top: the end's payload has the timings, then the last URL.
static void push_url(lua_State *L, const uint8_t *end, script_http_stats_t *stats) {
    memcpy(stats, end, sizeof(*stats));
    lua_pushstring(L, (const char *)end + sizeof(*stats));
}

// The body to the file `part`, for the response table on top: its size and the rest. 1, or nil and why.
static int body_to_file(lua_State *L, const char *part, lua_Integer limit) {
    uint64_t total;
    const uint8_t *end;
    script_fail_t why;
    switch (script_http_to_file(part, (uint64_t)limit, &total, &end, &why)) {
    case SCRIPT_OK: break;
    case SCRIPT_STOPPED: return interrupt(L);
    case SCRIPT_TOO_LARGE:                      // the guard closes it
        lua_pushnil(L);
        lua_pushfstring(L, TOO_LARGE, limit);
        return 2;
    default: return fail_with(L, why.text);
    }
    script_http_stats_t stats;
    push_url(L, end, &stats);
    lua_setfield(L, -2, "url");
    if (script_http_file_done(part, total) != SCRIPT_OK)
        return fail(L);
    lua_pushinteger(L, (lua_Integer)total);
    lua_setfield(L, -2, "size");
    push_stats(L, &stats);
    return 1;
}

// The body into the response table on top. 1, or nil and why.
static int body_to_string(lua_State *L, lua_Integer limit) {
    luaL_Buffer b;
    luaL_buffinit(L, &b);
    size_t total = 0;
    const uint8_t *data;
    for (;;) {
        uint32_t got;
        script_result_t r = script_http_next(&data, &got, (uint64_t)limit - total);
        if (r == SCRIPT_STOPPED)
            return interrupt(L);
        if (r != SCRIPT_OK) {
            luaL_pushresult(&b);
            return fail(L);
        }
        if (got == 0)
            break;
        if (total + got > (size_t)limit) {      // the guard closes it
            luaL_pushresult(&b);
            lua_pushnil(L);
            lua_pushfstring(L, TOO_LARGE, limit);
            return 2;
        }
        luaL_addlstring(&b, (const char *)data, got);
        total += got;
    }
    script_http_stats_t stats;
    memcpy(&stats, data, sizeof(stats));
    luaL_pushresult(&b);
    lua_pushstring(L, (const char *)data + sizeof(stats));      // the last URL
    lua_setfield(L, -3, "url");
    lua_setfield(L, -2, "body");
    push_stats(L, &stats);
    return 1;
}

// The request described by the options table at index t. With `file` (an absolute path), a 2xx
// response's body goes to that file instead of into the response, which has `size` instead of
// `body`; another status's body comes back as usual, and the file isn't touched.
static int http_request(lua_State *L, int t, const char *file) {
    luaL_checkstack(L, 16, NULL);
    const char *url = opt_string(L, t, "url");
    if (!url)
        return luaL_error(L, "'url' is required");
    size_t body_len = 0;
    const char *body = opt_string(L, t, "body");
    if (body)
        lua_tolstring(L, -1, &body_len);
    const char *method = opt_string(L, t, "method");
    if (!method)
        method = body ? "POST" : "GET";
    const char *content_type = opt_string(L, t, "content_type");
    const char *lines[SCRIPT_HTTP_HEADERS_MAX + 1] = {NULL};
    const char *header_ct = NULL;
    if (opt_get(L, t, "headers") == LUA_TTABLE)
        header_lines(L, lua_gettop(L), lines, &header_ct);
    else if (!lua_isnil(L, -1))
        return luaL_error(L, "'headers' must be a table");
    if (!content_type)
        content_type = header_ct;
    lua_Integer timeout = opt_integer(L, t, "timeout", 0, 1, 600000);
    // -1: not given. Then a body in memory stops at HTTP_LUA_BODY_MAX, and a file has no limit.
    lua_Integer max_body = opt_integer(L, t, "max_body", -1, 0, 0x7fffffff);
    // Off unless asked: GET and HEAD only, without a body or headers (http_start() refuses).
    lua_Integer redirects = opt_integer(L, t, "redirects", 0, 0, HTTP_REDIRECTS_MAX);
    // The answer may come compressed (http_opts_t.gzip): the body is the data either way.
    if (opt_get(L, t, "gzip") != LUA_TNIL && !lua_isboolean(L, -1))
        return luaL_error(L, "'gzip' must be true or false");
    bool gzip = lua_toboolean(L, -1);
    lua_pop(L, 1);

    http_opts_t o = {
        .method = method,
        .url = url,
        .content_type = content_type,
        .headers = lines,
        .body = body,
        .body_len = body_len,
        .timeout_ms = (uint32_t)timeout,
        .max_redirects = (uint8_t)redirects,
        .gzip = gzip,
    };
    script_http_answer_t a;
    switch (script_http_start(&o, &a)) {
    case SCRIPT_OK: break;
    case SCRIPT_STOPPED: return interrupt(L);
    case SCRIPT_TOO_LONG: return fail_with(L, "the URL and the headers are too long");
    default: return fail(L);
    }
    lua_newtable(L);                            // the guard (see http_closer)
    luaL_setmetatable(L, HTTP_CLOSER);
    lua_toclose(L, -1);

    lua_createtable(L, 0, 8);
    set_int(L, "status", a.status);
    lua_pushstring(L, a.reason);
    lua_setfield(L, -2, "reason");
    set_int(L, "headers_left_out", (lua_Integer)a.left_out);
    lua_push_headers(L, a.headers, a.headers_len);      // a table (lua_headers.c)
    lua_setfield(L, -2, "headers");

    bool to_file = file && script_http_is_file(a.status);
    lua_Integer limit = max_body >= 0 ? max_body : to_file ? 0x7fffffff : HTTP_LUA_BODY_MAX;
    return to_file ? body_to_file(L, file, limit) : body_to_string(L, limit);
}

static int l_http_request(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    return http_request(L, 1, NULL);
}

// A copy of the options table at index opts (or a new one), with method and url set; pushed.
static int with_options(lua_State *L, int opts, const char *method, int url) {
    luaL_checkstring(L, url);
    if (!lua_isnoneornil(L, opts))
        luaL_checktype(L, opts, LUA_TTABLE);
    lua_newtable(L);
    int t = lua_gettop(L);
    if (!lua_isnoneornil(L, opts)) {
        lua_pushnil(L);
        while (lua_next(L, opts)) {
            lua_pushvalue(L, -2);
            lua_insert(L, -2);
            lua_rawset(L, t);
        }
    }
    lua_pushstring(L, method);
    lua_setfield(L, t, "method");
    lua_pushvalue(L, url);
    lua_setfield(L, t, "url");
    return t;
}

static int l_http_get(lua_State *L) {
    return http_request(L, with_options(L, 2, "GET", 1), NULL);
}

static int l_http_post(lua_State *L) {
    luaL_checkstring(L, 2);
    int t = with_options(L, 3, "POST", 1);
    lua_pushvalue(L, 2);
    lua_setfield(L, t, "body");
    return http_request(L, t, NULL);
}

static int l_http_head(lua_State *L) {
    return http_request(L, with_options(L, 2, "HEAD", 1), NULL);
}

// sos.http.download(url, path [, opts]): a GET whose 2xx body goes to the file at path.
// The body goes to "<path>.part", renamed over path once it's all there, so a download that
// fails (or is stopped) never touches a file already at path.
static int l_http_download(lua_State *L) {
    luaL_checkstring(L, 1);
    char file[SCRIPT_REQ_PATH_MAX], part[SCRIPT_REQ_PATH_MAX];
    resolve_path(L, luaL_checkstring(L, 2), file);
    if (!part_name(part, sizeof(part), file))
        return luaL_error(L, "path too long: %s", file);
    int n = http_request(L, with_options(L, 3, "GET", 1), part);
    if (n != 1)
        return n;                               // nil and why
    bool written = lua_getfield(L, -1, "size") != LUA_TNIL;     // a 2xx went to the file
    lua_pop(L, 1);
    if (written) {
        script_fail_t why;
        script_result_t r = script_http_put_in_place(part, file, &why);
        if (r != SCRIPT_OK)
            return fail_with(L, why.text);
    }
    return 1;
}

static const luaL_Reg http_lib[] = {
    {"request", l_http_request}, {"get", l_http_get},   {"post", l_http_post},
    {"head", l_http_head},       {"download", l_http_download}, {NULL, NULL},
};

// --- timers: sos.every, sos.after, sos.cancel ---------------------------------------------------
//
// Timers live in a registry table, id -> {fn = function, due = time_us_64() deadline, every = period
// in microseconds or 0}. They run once the script's main chunk has returned (run_timers): the script
// then keeps going until no timers are left, it's stopped, or a callback raises an error.

#define TIMERS_KEY "sos.timers"
#define TIMER_MIN_US 10000                      // shortest interval: 0.01 s

CORE1_STATIC_LUA static lua_Integer next_timer_id;

static int add_timer(lua_State *L, bool repeat) {
    lua_Number sec = luaL_checknumber(L, 1);
    luaL_checktype(L, 2, LUA_TFUNCTION);
    if (script_job.repl)
        return luaL_error(L, "timers don't run at the interactive prompt");
    if (!(sec >= 0) || sec > 31536000)          // also NaN; at most a year
        return luaL_argerror(L, 1, "seconds out of range");
    lua_Integer us = (lua_Integer)(sec * 1e6);
    if (repeat && us < TIMER_MIN_US)
        return luaL_argerror(L, 1, "interval below 0.01 s");
    lua_getfield(L, LUA_REGISTRYINDEX, TIMERS_KEY);
    lua_createtable(L, 0, 3);
    lua_pushvalue(L, 2);
    lua_setfield(L, -2, "fn");
    lua_pushinteger(L, (lua_Integer)time_us_64() + us);
    lua_setfield(L, -2, "due");
    lua_pushinteger(L, repeat ? us : 0);
    lua_setfield(L, -2, "every");
    lua_rawseti(L, -2, ++next_timer_id);
    lua_pushinteger(L, next_timer_id);
    return 1;
}

static int l_every(lua_State *L) { return add_timer(L, true); }
static int l_after(lua_State *L) { return add_timer(L, false); }

static int l_cancel(lua_State *L) {
    lua_Integer id = luaL_checkinteger(L, 1);
    lua_getfield(L, LUA_REGISTRYINDEX, TIMERS_KEY);
    bool found = lua_rawgeti(L, -1, id) != LUA_TNIL;
    lua_pop(L, 1);
    lua_pushnil(L);
    lua_rawseti(L, -2, id);
    lua_pushboolean(L, found);
    return 1;
}

// After the main chunk: run timers until none are left. Returns LUA_OK, or an error status with
// the message on the stack (a callback failed, or the script was stopped). Stack index 1 is the
// traceback handler.
static int run_timers(lua_State *L) {
    for (;;) {
        lua_getfield(L, LUA_REGISTRYINDEX, TIMERS_KEY);
        lua_Integer id = 0, due = 0;
        lua_pushnil(L);
        while (lua_next(L, -2)) {                       // the earliest one (lowest id on a tie)
            lua_getfield(L, -1, "due");
            lua_Integer d = lua_tointeger(L, -1);
            lua_Integer k = lua_tointeger(L, -3);
            lua_pop(L, 2);
            if (!id || d < due || (d == due && k < id)) {
                id = k;
                due = d;
            }
        }
        if (!id) {
            lua_pop(L, 1);
            return LUA_OK;                              // none left: the script ends normally
        }
        // Not as sos.sleep: a stop counts in the moment the time has come too.
        if (ending() || script_wait_until((uint64_t)due) == SCRIPT_STOPPED || ending()) {
            lua_pop(L, 1);
            lua_pushliteral(L, "interrupted");
            return LUA_ERRRUN;
        }
        lua_rawgeti(L, -1, id);
        lua_getfield(L, -1, "every");
        lua_Integer every = lua_tointeger(L, -1);
        lua_pop(L, 1);
        if (every) {                                    // next time; skip runs missed meanwhile
            lua_Integer next = due + every, now = (lua_Integer)time_us_64();
            lua_pushinteger(L, next > now ? next : now + every);
            lua_setfield(L, -2, "due");
        } else {
            lua_pushnil(L);
            lua_rawseti(L, -3, id);                     // one-shot: gone before it runs
        }
        lua_getfield(L, -1, "fn");
        lua_remove(L, -2);                              // the timer
        lua_remove(L, -2);                              // the table
        lua_pushinteger(L, id);                         // the callback gets its id
        int r = lua_pcall(L, 1, 0, 1);
        if (r != LUA_OK)
            return r;
    }
}

// run_timers() under lua_pcall (timers_run): stack index 1 is the traceback handler. Returns the
// message (nil if none) and run_timers()'s status.
static int l_run_timers(lua_State *L) {
    int r = run_timers(L);
    if (r == LUA_OK)
        lua_pushnil(L);
    lua_pushinteger(L, r);
    return 2;
}

// run_timers(), protected: the walk and the stop's message allocate, and a failed allocation
// outside a protected call would be Lua's panic. Same return as run_timers().
static int timers_run(lua_State *L) {
    lua_pushcfunction(L, l_run_timers);
    lua_pushvalue(L, 1);
    int r = lua_pcall(L, 1, 2, 0);
    if (r != LUA_OK)
        return r;                                   // its message on top
    r = (int)lua_tointeger(L, -1);
    lua_pop(L, r == LUA_OK ? 2 : 1);
    return r;
}

// --- sos.hash, sos.hmac (on core 0: script_hash.c), sos.base64 (script_codec.c) ---------------------

static const char *const hash_names[] = {"sha1", "sha256", "sha384", "sha512", NULL};

// The last step of a hash that went well so far (r): push the digest, raw or in hex, or nil and why.
static int finish_hash(lua_State *L, script_result_t r, bool raw) {
    check_cancel(L);
    const uint8_t *digest;
    uint32_t n;
    if (r == SCRIPT_OK)
        r = script_hash_end(&digest, &n);
    if (r != SCRIPT_OK)
        return fail(L);
    if (raw) {
        lua_pushlstring(L, (const char *)digest, n);
    } else {
        char hex[2 * SCRIPT_HASH_MAX];
        script_hex(digest, n, hex);
        lua_pushlstring(L, hex, 2 * n);
    }
    return 1;
}

// Hash msg (with key, for an HMAC) on core 0, 4 KB per request; push the digest, raw or in hex.
static int run_hash(lua_State *L, unsigned alg, const char *key, size_t key_len, const char *msg,
                    size_t msg_len, bool raw) {
    script_result_t r = script_hash_begin(alg, key, key_len);
    if (r == SCRIPT_TOO_LONG)
        return luaL_error(L, "key longer than %d bytes", SCRIPT_REQ_DATA);
    for (size_t at = 0; r == SCRIPT_OK && at < msg_len; at += SCRIPT_REQ_DATA) {
        check_cancel(L);
        r = script_hash_piece(alg, msg + at, msg_len - at < SCRIPT_REQ_DATA ? msg_len - at : SCRIPT_REQ_DATA);
    }
    return finish_hash(L, r, raw);
}

// sos.hash(alg, data [, raw]): the digest of data in hex (raw bytes if raw is true).
static int l_hash(lua_State *L) {
    unsigned alg = (unsigned)luaL_checkoption(L, 1, NULL, hash_names);
    size_t len;
    const char *msg = luaL_checklstring(L, 2, &len);
    return run_hash(L, alg, "", 0, msg, len, lua_toboolean(L, 3));
}

// sos.hmac(alg, key, data [, raw]): the HMAC of data with key, in hex (raw bytes if raw).
static int l_hmac(lua_State *L) {
    unsigned alg = (unsigned)luaL_checkoption(L, 1, NULL, hash_names);
    size_t key_len, len;
    const char *key = luaL_checklstring(L, 2, &key_len);
    const char *msg = luaL_checklstring(L, 3, &len);
    return run_hash(L, alg | SCRIPT_HASH_HMAC, key, key_len, msg, len, lua_toboolean(L, 4));
}

// sos.hashfile(path [, alg [, raw]]): the digest of the file at path (alg default "sha256"), in
// hex or raw. Core 0 reads and hashes it (SCRIPT_HASH_FILE), for up to 20 ms per request
// (script_host.c), so the file's bytes never come to core 1 and a script's memory doesn't limit
// its size.
static int l_hashfile(lua_State *L) {
    char path[SCRIPT_REQ_PATH_MAX];
    resolve_path(L, luaL_checkstring(L, 1), path);
    unsigned alg = (unsigned)luaL_checkoption(L, 2, "sha256", hash_names);
    bool raw = lua_toboolean(L, 3);
    script_result_t r = script_hash_begin(alg, "", 0);
    for (bool more = true; r == SCRIPT_OK && more; ) {
        check_cancel(L);
        r = script_hash_file_piece(alg, path, &more);
    }
    return finish_hash(L, r, raw);
}

static bool url_variant(lua_State *L, int idx) {
    static const char *const variants[] = {"std", "url", NULL};
    return luaL_checkoption(L, idx, "std", variants) == 1;
}

// sos.base64.encode(s [, "url"])
static int l_b64_encode(lua_State *L) {
    size_t n;
    const uint8_t *s = (const uint8_t *)luaL_checklstring(L, 1, &n);
    bool url = url_variant(L, 2);
    luaL_Buffer b;
    char *out = luaL_buffinitsize(L, &b, script_b64_encoded_len(n, url));
    script_b64_encode(s, n, out, url);
    luaL_pushresultsize(&b, script_b64_encoded_len(n, url));
    return 1;
}

// sos.base64.decode(s [, "url"]): the bytes, or nil and a message if s isn't base64.
static int l_b64_decode(lua_State *L) {
    size_t n, len;
    const char *s = luaL_checklstring(L, 1, &n);
    bool url = url_variant(L, 2);
    luaL_Buffer b;
    uint8_t *out = (uint8_t *)luaL_buffinitsize(L, &b, n / 4 * 3 + 3);
    if (!script_b64_decode(s, n, out, &len, url)) {
        lua_pushnil(L);
        lua_pushstring(L, url ? "not URL-safe base64" : "not base64");
        return 2;
    }
    luaL_pushresultsize(&b, len);
    return 1;
}

static const luaL_Reg base64_lib[] = {
    {"encode", l_b64_encode}, {"decode", l_b64_decode}, {NULL, NULL},
};

// --- sos.json (lua_json.c) ------------------------------------------------------------------------

// sos.json.decode(s): the value, or nil and where the text stops being JSON.
static int l_json_decode(lua_State *L) {
    size_t n;
    const char *s = luaL_checklstring(L, 1, &n);
    return lua_json_decode(L, s, n);
}

// sos.json.encode(v): the text.
static int l_json_encode(lua_State *L) {
    luaL_checkany(L, 1);
    lua_json_encode(L, 1);
    return 1;
}

static const luaL_Reg json_lib[] = {
    {"decode", l_json_decode}, {"encode", l_json_encode}, {NULL, NULL},
};

// --- read-only tables: sos.sensors, sos.mem, ... (script_health.c on core 0) ---------------------

// A table from core 0 (lua_info.h), pushed; or nil and why.
static int push_table(lua_State *L, script_result_t r, const uint8_t *data, uint32_t len) {
    check_cancel(L);
    if (r != SCRIPT_OK)
        return fail(L);
    if (!lua_info_push(L, data, len))
        return luaL_error(L, "malformed answer from core 0");
    return 1;
}

// Ask core 0 for table `which` (with argument `arg`) and push it, or push nil and the error.
static int info_arg(lua_State *L, script_health_table_t which, uint32_t arg) {
    const uint8_t *data;
    uint32_t len;
    script_result_t r = script_table(which, arg, &data, &len);
    return push_table(L, r, data, len);
}

static int info(lua_State *L, script_health_table_t which) {
    return info_arg(L, which, 0);
}

static int l_sensors(lua_State *L) { return info(L, LH_SENSORS); }
static int l_version(lua_State *L) { return info(L, LH_VERSION); }
static int l_reset_reason(lua_State *L) { return info(L, LH_RESET); }
static int l_glitch(lua_State *L) { return info(L, LH_GLITCH); }
static int l_wifi_status(lua_State *L) { return info(L, LH_WIFI); }
#if SOS_HAVE_FILES
static int l_sd_info(lua_State *L) { return info(L, LH_SD); }
#endif
static int l_who(lua_State *L) { return info(L, LH_WHO); }
static int l_ssh_status(lua_State *L) { return info(L, LH_SSH); }
static int l_tls_roots(lua_State *L) { return info(L, LH_TLS); }

// sos.wall(msg): to every shell; returns how many (0: nobody is logged in), or nil and why.
static int l_wall(lua_State *L) {
    size_t len;
    const char *s = luaL_checklstring(L, 1, &len);
    int64_t shells;
    if (script_wall(s, len, &shells) != SCRIPT_OK)
        return fail(L);
    lua_pushinteger(L, (lua_Integer)shells);
    return 1;
}

// sos.clock_sync(): start an NTS sync, as `timectl sync` does; true, or nil and why. The result shows
// in sos.clock() once the sync is done.
static int l_clock_sync(lua_State *L) { return done(L, script_time_sync()); }

// sos.random(n): n random bytes (from core 0's DRBG, 4 KB per request).
static int l_random(lua_State *L) {
    lua_Integer n = luaL_checkinteger(L, 1);
    luaL_argcheck(L, n >= 0 && n <= 128 * 1024, 1, "from 0 to 131072 bytes (a script's memory)");
    luaL_Buffer b;
    char *out = luaL_buffinitsize(L, &b, (size_t)n);
    if (script_random(out, (size_t)n) != SCRIPT_OK)
        return fail(L);
    luaL_pushresultsize(&b, (size_t)n);
    return 1;
}
static int l_clock(lua_State *L) { return info(L, LH_CLOCK); }

// Core 0's figures, and the script's own allocation, which core 1 keeps.
static int l_mem(lua_State *L) {
    if (info(L, LH_MEM) != 1)
        return 2;
    lua_createtable(L, 0, 3);
    lua_pushinteger(L, mem.used);
    lua_setfield(L, -2, "used");
    lua_pushinteger(L, mem.peak);
    lua_setfield(L, -2, "peak");
    lua_pushinteger(L, mem.limit);
    lua_setfield(L, -2, "limit");
    lua_setfield(L, -2, "script");
    return 1;
}

// The history holds LOG_HISTORY_SIZE (4 KB) of text: a few pages at most, even with lines logged
// while it's read. A cap, so a log written faster than it's read can't keep the loop going.
#define DMESG_PAGES 8

// sos.dmesg([cursor]): the log entries after cursor (all of them without one), the cursor to pass
// next time, and whether entries after the given cursor were lost. Pages from core 0 are joined
// into one list.
static int l_dmesg(lua_State *L) {
    lua_Integer since = luaL_optinteger(L, 1, 0);
    luaL_argcheck(L, since >= 0 && since <= UINT32_MAX, 1, "not a cursor from sos.dmesg");
    uint32_t cursor = (uint32_t)since;
    bool lost = false;
    lua_newtable(L);                            // the list
    int list = lua_gettop(L);
    lua_Integer n = 0;
    for (int page = 0; page < DMESG_PAGES; page++) {
        if (info_arg(L, LH_DMESG, cursor) != 1)
            return 2;                           // nil and the error
        int t = lua_gettop(L);
        if (lua_getfield(L, t, "entries") == LUA_TTABLE) {
            lua_Integer k = (lua_Integer)lua_rawlen(L, -1);
            for (lua_Integer i = 1; i <= k; i++) {
                lua_rawgeti(L, -1, i);
                lua_rawseti(L, list, ++n);
            }
        }
        lua_getfield(L, t, "cursor");
        cursor = (uint32_t)lua_tointeger(L, -1);
        lua_getfield(L, t, "lost");
        lost = lost || lua_toboolean(L, -1);    // a later page too, if the log overtook it
        lua_getfield(L, t, "more");
        bool more = lua_toboolean(L, -1);
        lua_settop(L, list);
        if (!more)
            break;
    }
    lua_pushinteger(L, cursor);
    lua_pushboolean(L, lost);
    return 3;
}

// sos.health(): the checks come in pages from core 0 (script_health_table.h: all of them with long
// texts are more than one SCRIPT_REQ_DATA, #1120), joined here into one list. `worst` and `boot_ms`
// are the first page's. A page always holds a check, so HEALTH_MAX pages are enough; the cap keeps
// a registry that changed between pages from looping.
static int l_health(lua_State *L) {
    if (info_arg(L, LH_HEALTH, 0) != 1)
        return 2;                               // nil and the error
    int result = lua_gettop(L);
    lua_getfield(L, result, "checks");
    int list = lua_gettop(L);
    lua_Integer n = (lua_Integer)lua_rawlen(L, list);
    for (int page = 1; page < HEALTH_MAX; page++) {
        lua_getfield(L, result, "more");
        bool more = lua_toboolean(L, -1);
        lua_getfield(L, result, "next");
        lua_Integer next = lua_tointeger(L, -1);
        lua_settop(L, list);
        if (!more || next <= 0 || next > HEALTH_MAX)
            break;
        if (info_arg(L, LH_HEALTH, (uint32_t)next) != 1)
            return 2;
        int t = lua_gettop(L);
        if (lua_getfield(L, t, "checks") == LUA_TTABLE) {
            lua_Integer k = (lua_Integer)lua_rawlen(L, -1);
            for (lua_Integer i = 1; i <= k; i++) {
                lua_rawgeti(L, -1, i);
                lua_rawseti(L, list, ++n);
            }
        }
        lua_pop(L, 1);
        lua_getfield(L, t, "more");             // this page's more and next go into the result
        lua_setfield(L, result, "more");
        lua_getfield(L, t, "next");
        lua_setfield(L, result, "next");
        lua_settop(L, list);
    }
    lua_settop(L, result);
    lua_pushnil(L);                             // the paging fields are core 1's business only
    lua_setfield(L, result, "more");
    lua_pushnil(L);
    lua_setfield(L, result, "next");
    return 1;
}

#if SOS_HAVE_FILES
static const luaL_Reg sd_lib[] = {
    {"info", l_sd_info}, {NULL, NULL},
};
#endif

static const luaL_Reg ssh_lib[] = {
    {"status", l_ssh_status}, {NULL, NULL},
};

static const luaL_Reg tls_lib[] = {
    {"roots", l_tls_roots}, {NULL, NULL},
};

// --- sos.wifi.scan, sos.net.resolve, sos.ping (on core 0: script_net.c) -------------------------

static int too_long_a_name(lua_State *L) { return luaL_error(L, "host name too long"); }

// sos.wifi.scan(): the networks around, strongest first: { {ssid=, rssi=}, ... }.
static int l_wifi_scan(lua_State *L) {
    const uint8_t *data;
    uint32_t len;
    script_result_t r = script_scan(&data, &len);
    return push_table(L, r, data, len);
}

// sos.net.resolve(host): its IPv4 address as text, or nil and why.
static int l_net_resolve(lua_State *L) {
    const uint8_t *data;
    uint32_t len;
    script_result_t r = script_resolve(luaL_checkstring(L, 1), &data, &len);
    if (r == SCRIPT_TOO_LONG)
        return too_long_a_name(L);
    if (push_table(L, r, data, len) != 1)
        return 2;
    lua_getfield(L, -1, "address");
    return 1;
}

// sos.ping(host [, count]): count requests (4 by default, at most 100), one a second; then
// {address=, sent=, received=, errors=, not_sent=, min_ms=, avg_ms=, max_ms=}, or nil and why.
static int l_ping(lua_State *L) {
    const char *host = luaL_checkstring(L, 1);
    lua_Integer count = luaL_optinteger(L, 2, 4);
    luaL_argcheck(L, count >= 1 && count <= 100, 2, "from 1 to 100");
    const uint8_t *data;
    uint32_t len;
    script_result_t r = script_ping(host, (uint32_t)count, &data, &len);
    return r == SCRIPT_TOO_LONG ? too_long_a_name(L) : push_table(L, r, data, len);
}

#if SOS_HAVE_FILES && SOS_HAVE_MAIL
// sos.mail's requests (lua_mail.h).
static const char *mail_page(lua_State *L, const char *path, uint32_t uidvalidity, uint32_t after,
                             const uint8_t **data, uint32_t *len) {
    check_cancel(L);
    script_result_t r = script_mail_page(path, uidvalidity, after, data, len);
    check_cancel(L);
    return r == SCRIPT_OK ? NULL : script_error();
}

static const char *mail_move(lua_State *L, const char *path, uint32_t uidvalidity, uint32_t *uids,
                             uint32_t n, const char *to, const uint8_t **data, uint32_t *len) {
    check_cancel(L);
    script_result_t r = script_mail_move_to(path, uidvalidity, uids, n, to, data, len);
    if (r == SCRIPT_TOO_LONG)
        return "not a request to move messages";
    check_cancel(L);
    return r == SCRIPT_OK ? NULL : script_error();
}

static const lua_mail_ops_t mail_ops = {mail_page, mail_move};
#endif

static const luaL_Reg net_lib[] = {
    {"resolve", l_net_resolve}, {NULL, NULL},
};

static const luaL_Reg wifi_lib[] = {
    {"status", l_wifi_status}, {"scan", l_wifi_scan}, {NULL, NULL},
};

// sos.features(): what this image was built with (docs/design/build-features.md §7), as
// {LUA=true, MAIL=false, ...}, and its features line as `line`. No request: it's the build's.
// What is always built (the network, chat, the pager...) has no entry (build-targets.md §4);
// FILES, the card's, comes from the carrier: false on a board with none, where sos.read and the
// other file functions answer nil, "no card on this board" (script_bridge.h, SCRIPT_NO_CARD).
static int l_features(lua_State *L) {
    static const struct {
        const char *name;
        bool on;
    } f[] = {
        {"FILES", SOS_HAVE_FILES},
        {"LUA", SOS_HAVE_LUA},
        {"MAIL", SOS_HAVE_MAIL},
        {"HTTPD", SOS_HAVE_HTTPD},
        {"WIREGUARD", SOS_HAVE_WIREGUARD},
        {"IRC", SOS_HAVE_IRC},
        {"NATIVE", SOS_HAVE_NATIVE},
        {"PYTHON", SOS_HAVE_PYTHON},
    };
    lua_createtable(L, 0, (int)(sizeof(f) / sizeof(f[0])) + 1);
    for (unsigned i = 0; i < sizeof(f) / sizeof(f[0]); i++) {
        lua_pushboolean(L, f[i].on);
        lua_setfield(L, -2, f[i].name);
    }
    lua_pushstring(L, SOS_FEATURE_LIST);
    lua_setfield(L, -2, "line");
    return 1;
}

static const luaL_Reg sos_lib[] = {
    {"log", l_log},       {"time", l_time},     {"uptime", l_uptime}, {"sleep", l_sleep},
    {"read", l_read},     {"write", l_write},   {"append", l_append}, {"list", l_list},
    {"dir", l_dir},
    {"remove", l_remove}, {"mkdir", l_mkdir},   {"every", l_every},   {"after", l_after},
    {"cancel", l_cancel}, {"sensors", l_sensors}, {"mem", l_mem},     {"version", l_version},
    {"reset_reason", l_reset_reason},           {"glitch", l_glitch}, {"dmesg", l_dmesg},
    {"reboot", l_reboot}, {"date", l_date},     {"clock", l_clock},   {"hash", l_hash},
    {"localdate", l_localdate},                 {"localtime", l_localtime}, {"zone", l_zone},
    {"hmac", l_hmac},     {"health", l_health},
    {"who", l_who},       {"wall", l_wall},
    {"hashfile", l_hashfile},
    {"clock_sync", l_clock_sync},               {"random", l_random}, {"rename", l_rename},
    {"copy", l_copy},     {"stat", l_stat},     {"exists", l_exists}, {"features", l_features},
    {"ping", l_ping},
#ifdef SOS_TEST_COMMANDS
    {"spin", l_spin},     {"crash_canary", l_crash_canary},
#if LUA_ARENA
    {"fault", l_fault},
#endif
#endif
    {NULL, NULL},
};

// setmetatable() without __gc. Lua runs finalizers with hooks off, so a finalizer that loops
// couldn't be stopped, and lua_close() runs them all when the script ends. A <close> variable
// does the same job and can be stopped. Lua only takes note of __gc when the metatable is set,
// so adding it to the metatable afterwards does nothing.
static int l_setmetatable(lua_State *L) {
    // The same checks as the base library's, here so errors name setmetatable.
    luaL_checktype(L, 1, LUA_TTABLE);
    luaL_argexpected(L, lua_type(L, 2) == LUA_TNIL || lua_type(L, 2) == LUA_TTABLE, 2, "nil or table");
    if (lua_type(L, 2) == LUA_TTABLE) {
        lua_pushliteral(L, "__gc");
        int t = lua_rawget(L, 2);
        lua_pop(L, 1);
        if (t != LUA_TNIL)
            return luaL_error(L, "__gc metamethods aren't supported (use a <close> variable)");
    }
    lua_pushvalue(L, lua_upvalueindex(1));      // the base library's setmetatable
    lua_insert(L, 1);
    lua_call(L, lua_gettop(L) - 1, 1);
    return 1;
}

// xpcall() whose message handler is skipped while the script is being stopped. Lua runs the
// handler for an error raised by the hook with hooks still off, so a handler that looped
// couldn't be stopped. The error object is returned unchanged instead.
static int guarded_handler(lua_State *L) {
    if (ending())
        return 1;
    lua_pushvalue(L, lua_upvalueindex(1));      // the script's handler
    lua_insert(L, 1);
    lua_call(L, lua_gettop(L) - 1, 1);
    return 1;
}

static int xpcall_done(lua_State *L, int status, lua_KContext ctx) {
    (void)status;
    (void)ctx;
    return lua_gettop(L);
}

static int l_xpcall(lua_State *L) {
    luaL_checktype(L, 2, LUA_TFUNCTION);
    lua_pushvalue(L, 2);
    lua_pushcclosure(L, guarded_handler, 1);
    lua_replace(L, 2);
    lua_pushvalue(L, lua_upvalueindex(1));      // the base library's xpcall
    lua_insert(L, 1);
    // With a continuation, so a coroutine can still yield inside xpcall.
    lua_callk(L, lua_gettop(L) - 1, LUA_MULTRET, 0, xpcall_done);
    return xpcall_done(L, LUA_OK, 0);
}

// --- require: modules from the SD card --------------------------------------------------------
//
// The standard package library, with its file searchers replaced: package.searchers is
// {preload, sd}. The sd searcher tries each template of package.path in turn ('?' replaced by the
// module name, '.' in the name by '/'), reading files through core 0 like sos.read. Text only:
// no precompiled chunks, and no C modules (no package.loadlib, empty cpath).

// Find `name` along `path`. Found: pushes the file's contents and its path, returns true. Not
// found: pushes "no file 'a'\n\tno file 'b'...", returns false. Other read errors (no SD card,
// ...) are raised: trying further paths would hide them.
static bool search(lua_State *L, const char *name, const char *path, const char *sep,
                   const char *rep) {
    if (*sep)
        name = luaL_gsub(L, name, sep, rep);
    else
        lua_pushstring(L, name);
    int tried = 0;
    for (const char *t = path; *t; ) {
        const char *end = strchr(t, ';');
        size_t len = end ? (size_t)(end - t) : strlen(t);
        if (len) {
            lua_pushlstring(L, t, len);
            const char *file = luaL_gsub(L, lua_tostring(L, -1), "?", name);
            lua_remove(L, -2);                          // the template
            script_result_t r = SCRIPT_NOT_FOUND;       // too long to be a file's path (a deep
            if (script_path_fits(file))                 // script's directory, #1141): the next
                r = read_file(L, path_of(L, file), false);
            if (r == SCRIPT_OK) {                               // stack: ..., file, contents
                lua_insert(L, -2);
                return true;                            // (the "no file" strings stay below)
            }
            if (r != SCRIPT_NOT_FOUND)
                luaL_error(L, "cannot read '%s': %s", file, script_error());
            lua_pushfstring(L, "%sno file '%s'", tried ? "\n\t" : "", file);
            lua_remove(L, -2);                          // the file name
            tried++;
            luaL_checkstack(L, 2, "too many package.path entries");
        }
        t += len + (end ? 1 : 0);
    }
    lua_concat(L, tried);
    return false;
}

// package.searchers[2]: load a Lua module from the SD card.
static int searcher_sd(lua_State *L) {
    const char *name = luaL_checkstring(L, 1);
    lua_getfield(L, lua_upvalueindex(1), "path");
    const char *path = lua_tostring(L, -1);
    if (!path)
        return luaL_error(L, "'package.path' must be a string");
    if (!search(L, name, path, ".", LUA_DIRSEP))
        return 1;                                       // the "no file" list
    size_t len;
    const char *src = lua_tolstring(L, -2, &len);
    const char *file = lua_tostring(L, -1);
    const char *chunk = lua_pushfstring(L, "@%s", file);
    if (luaL_loadbufferx(L, src, len, chunk, "t") != LUA_OK)
        return luaL_error(L, "error loading module '%s' from file '%s':\n\t%s", name, file,
                          lua_tostring(L, -1));
    lua_pushstring(L, file);                            // passed to the loader, returned by require
    return 2;
}

// package.searchpath(name, path [, sep [, rep]]) for the SD card.
static int l_searchpath(lua_State *L) {
    const char *name = luaL_checkstring(L, 1);
    const char *path = luaL_checkstring(L, 2);
    const char *sep = luaL_optstring(L, 3, ".");
    const char *rep = luaL_optstring(L, 4, LUA_DIRSEP);
    if (search(L, name, path, sep, rep)) {
        lua_remove(L, -2);                              // the contents; the path stays on top
        return 1;
    }
    lua_pushnil(L);
    lua_insert(L, -2);
    return 2;
}

static void setup_package(lua_State *L) {
    lua_getglobal(L, LUA_LOADLIBNAME);
    lua_pushnil(L);
    lua_setfield(L, -2, "loadlib");                     // no C modules
    lua_pushcfunction(L, l_searchpath);
    lua_setfield(L, -2, "searchpath");
    lua_getfield(L, -1, "searchers");
    lua_createtable(L, 2, 0);
    lua_rawgeti(L, -2, 1);                              // keep package.preload's searcher
    lua_rawseti(L, -2, 1);
    lua_pushvalue(L, -3);
    lua_pushcclosure(L, searcher_sd, 1);
    lua_rawseti(L, -2, 2);
    lua_setfield(L, -3, "searchers");
    lua_pop(L, 2);                                      // old searchers, package
}

// --- sos.stdin: what is piped into the script (#336) -----------------------------------------

// sos.stdin.read([n]): up to n bytes (1 to 4096; 4096 by default) of what the command before
// wrote, as soon as there are any; nil at the end (or when nothing is piped in); nil and
// "input failed" when the command before failed or was stopped.
static int l_stdin_read(lua_State *L) {
    lua_Integer n = luaL_optinteger(L, 1, SCRIPT_REQ_DATA);
    luaL_argcheck(L, n >= 1 && n <= SCRIPT_REQ_DATA, 1, "from 1 to 4096 bytes");
    const uint8_t *data;
    uint32_t len;
    if (script_stdin((uint32_t)n, &data, &len) != SCRIPT_OK)
        return fail(L);
    if (len)
        lua_pushlstring(L, (const char *)data, len);
    else
        lua_pushnil(L);
    return 1;
}

// --- sos.input: a line from the person at the script's shell (#1138) ---------------------------

// lua_input.h's question: core 0 poses it in the shell that started the script and answers when
// the person does (script_host.c).
static int input_ask(const char *prompt, const char **line, size_t *len, const char **why) {
    if (script_ask(prompt, line, len) != SCRIPT_OK) {
        *why = script_error();
        return -1;
    }
    return *line != NULL;
}

// --- sos.screen: the script's full screen (lua_screen.h) ---------------------------------------

static int screen_done(script_result_t r, const char **why) {
    if (r == SCRIPT_OK)
        return 0;
    *why = script_error();
    return -1;
}

static int screen_open(int *rows, int *cols, const char **why) {
    return screen_done(script_screen_open(rows, cols), why);
}

static int screen_draw(const uint8_t *data, size_t len, const char **why) {
    return screen_done(script_screen_draw(data, len), why);
}

static int screen_key(uint32_t ms, uint32_t *keys, int *rows, int *cols, const char **why) {
    int n;
    return screen_done(script_screen_key(ms, keys, &n, rows, cols), why) ? -1 : n;
}

static const lua_screen_ops_t screen_ops = {screen_open, screen_draw, screen_key, script_screen_close};

static void stop_check(lua_State *L) {
    if (ending())
        interrupt(L);                           // raises
}

static int leave(lua_State *L, int status) {
    leaving = true;
    leave_status = status;
    return interrupt(L);
}

static uint64_t ran_us(void) { return time_us_64() - started_us; }

static int open_os(lua_State *L) {
    static const lua_os_ops_t os_ops = {stop_check, leave, ran_us};
    lua_os_push(L, &os_ops);
    return 1;
}

#if SOS_HAVE_FILES

// `io`, but for popen and tmpfile (lua_file.h).
static int open_io(lua_State *L) {
    lua_file_push(L, stop_check);
    return 1;
}
#endif

static int open_sos(lua_State *L) {
    lua_dir_init(L, list_page, list_close);
    luaL_newlib(L, sos_lib);
    lua_stdin_push(L, l_stdin_read);
    lua_setfield(L, -2, "stdin");
    lua_input_push(L, input_ask);
    lua_setfield(L, -2, "input");
    lua_screen_push(L, &screen_ops);
    lua_setfield(L, -2, "screen");
    lua_lines_push(L, l_read_chunk);
    lua_setfield(L, -2, "lines");
    lua_read_push(L, l_read, range_chunk);     // sos.read: the whole file, or a range (#698)
    lua_setfield(L, -2, "read");
    luaL_newlib(L, http_lib);
    lua_setfield(L, -2, "http");
    luaL_newlib(L, wifi_lib);
    lua_setfield(L, -2, "wifi");
#if SOS_HAVE_FILES
    luaL_newlib(L, sd_lib);
    lua_setfield(L, -2, "sd");
#if SOS_HAVE_MAIL
    lua_mail_push(L, &mail_ops);
    lua_setfield(L, -2, "mail");
#endif
#endif
    luaL_newlib(L, ssh_lib);
    lua_setfield(L, -2, "ssh");
    luaL_newlib(L, tls_lib);
    lua_setfield(L, -2, "tls");
    luaL_newlib(L, net_lib);
    lua_setfield(L, -2, "net");
    luaL_newlib(L, base64_lib);
    lua_setfield(L, -2, "base64");
    luaL_newlib(L, json_lib);
    lua_json_push_null(L);
    lua_setfield(L, -2, "null");
    lua_setfield(L, -2, "json");
    lua_la_push(L);
    lua_setfield(L, -2, "la");
    luaL_newmetatable(L, HTTP_CLOSER);
    lua_pushcfunction(L, http_closer);
    lua_setfield(L, -2, "__close");
    lua_pop(L, 1);
    return 1;
}

static void open_libs(lua_State *L) {
    static const luaL_Reg libs[] = {
        {LUA_GNAME, luaopen_base},          {LUA_COLIBNAME, luaopen_coroutine},
        {LUA_TABLIBNAME, luaopen_table},    {LUA_STRLIBNAME, luaopen_string},
        {LUA_MATHLIBNAME, luaopen_math},    {LUA_UTF8LIBNAME, luaopen_utf8},
        {LUA_LOADLIBNAME, luaopen_package}, {"sos", open_sos},
        {LUA_OSLIBNAME, open_os},
#if SOS_HAVE_FILES
        {LUA_IOLIBNAME, open_io},
#endif
        {NULL, NULL},
    };
    for (const luaL_Reg *lib = libs; lib->func; lib++) {
        luaL_requiref(L, lib->name, lib->func, 1);
        lua_pop(L, 1);
    }
    setup_package(L);
#if SOS_HAVE_FILES
    luaL_getsubtable(L, LUA_REGISTRYINDEX, LUA_PRELOAD_TABLE);
    lua_pushcfunction(L, lua_lfs_open);         // `require "lfs"`: nothing of it is there before
    lua_setfield(L, -2, "lfs");
    lua_pop(L, 1);
#endif
    lua_register(L, "print", l_print);
    lua_getglobal(L, "setmetatable");
    lua_pushcclosure(L, l_setmetatable, 1);
    lua_setglobal(L, "setmetatable");
    lua_getglobal(L, "xpcall");
    lua_pushcclosure(L, l_xpcall, 1);
    lua_setglobal(L, "xpcall");
    // These read files with C stdio, which isn't the SD card: use sos.read() + load().
    lua_pushnil(L);
    lua_setglobal(L, "dofile");
    lua_pushnil(L);
    lua_setglobal(L, "loadfile");
    lua_sandbox_text_only(L);           // `load` text only, no string.dump (#476)
    lua_sandbox_metatables(L);          // SOS's objects keep their metatables
}

// The state's libraries and the timers' table, under lua_pcall: allocating them can fail.
static int open_state(lua_State *L) {
    open_libs(L);
    lua_newtable(L);
    lua_setfield(L, LUA_REGISTRYINDEX, TIMERS_KEY);
    return 0;
}

// Run open_state() protected: false, with the error on the stack, if it failed.
static bool state_opened(lua_State *L) {
    lua_pushcfunction(L, open_state);
    return lua_pcall(L, 0, 0, 0) == LUA_OK;
}

// --- running a job ---------------------------------------------------------------------------

// Load the script: inline code, or the file at script_job.path (through core 0).
static int load_script(lua_State *L) {
    if (script_job.code)
        return luaL_loadbufferx(L, script_job.code, script_job.code_len, "=(command line)", "t");
    lua_pushstring(L, script_job.path);
    lua_pushcfunction(L, l_read_script);
    lua_insert(L, -2);
    if (lua_pcall(L, 1, 2, 0) != LUA_OK)
        return LUA_ERRFILE;
    if (lua_isnil(L, -2)) {
        lua_pushfstring(L, "%s: %s", script_job.path, lua_tostring(L, -1));
        return LUA_ERRFILE;
    }
    lua_pop(L, 1);
    size_t len;
    const char *src = lua_tolstring(L, -1, &len);
    char name[SCRIPT_REQ_PATH_MAX + 1];
    snprintf(name, sizeof(name), "@%s", script_job.path);
    int r = lua_script_load(L, src, len, name);         // text only: no precompiled chunks; a
    lua_remove(L, -2);                                  // first line "#!..." is a comment
    return r;
}

// load_script() under lua_pcall (run_script): the chunk, or an error with load_script()'s message.
static int l_load_script(lua_State *L) {
    if (load_script(L) != LUA_OK)
        return lua_error(L);
    return 1;
}

// --- the interactive prompt (`lua` alone) ------------------------------------------------------
//
// One Lua state for the whole session. Each line comes from core 0 (script_job.repl_line) and runs
// by lua_repl_line() (lua/lua_repl.h).

// Tab at the prompt, under lua_pcall (run_repl): the names that could finish repl_line. Returns their
// length.
static int l_repl_complete(lua_State *L) {
    size_t used, cap;
    bool more;
    char *names = script_prompt_names(&cap);
    lua_complete(L, script_job.repl_line, names, cap, &used, &more);
    lua_pushinteger(L, (lua_Integer)used);
    return 1;
}

static void run_repl(lua_State *L) {
    lua_pushnil(L);                                 // 2: unfinished statement (none)
    for (script_prompt_t next; (next = script_prompt_next()) != SCRIPT_PROMPT_QUIT; ) {
        if (next == SCRIPT_PROMPT_TAB) {                // names, not a line (no code runs)
            // Protected: the walk allocates (the path's strings), and a failed allocation
            // raises an error, which mustn't end the session.
            lua_pushcfunction(L, l_repl_complete);
            size_t names = lua_pcall(L, 0, 1, 0) == LUA_OK ? (size_t)lua_tointeger(L, -1) : 0;
            lua_settop(L, 2);
            script_prompt_tab_done(names);
            continue;
        }
        // A Ctrl-C during the last line left the hook running every instruction (interrupt()).
        lua_sethook(L, NULL, 0, 0);
        if (script_job.repl_reset) {
            lua_pushnil(L);
            lua_replace(L, 2);
        }
        bool incomplete = lua_repl_line(L, script_job.repl_line, l_print, ending);
        lua_settop(L, 2);
        if (leaving)
            break;                                  // the session ends: core 0 sees core 1 done
        script_prompt_done(incomplete);
    }
}

// A user's lib directory on package.path, for what has no file of its own: `lua -e` and the prompt
// (a script's goes with its directory, lua_script_call()). Under lua_pcall: it allocates.
static int l_user_lib(lua_State *L) {
    lua_script_path(L, NULL, script_job.home);
    return 0;
}

// The job in an opened state: the prompt, or the script and then its timers. Stack index 1 gets
// the traceback handler. *status gets the script's status (LUA_OK at the prompt).
static void run_script(lua_State *L, void *status) {
    int *r = status;
    lua_pushcfunction(L, traceback);                // stack index 1: message handler
    if ((script_job.repl || script_job.code) && script_job.home[0]) {
        lua_pushcfunction(L, l_user_lib);
        *r = lua_pcall(L, 0, 0, 1);
        if (*r != LUA_OK)
            return;
    }
    if (script_job.repl) {
        run_repl(L);
        *r = LUA_OK;
        return;
    }
    lua_pushcfunction(L, l_load_script);
    *r = lua_pcall(L, 0, 1, 0);
    if (*r == LUA_OK)                               // a file: with its directory on
        *r = script_job.code ? lua_pcall(L, 0, 0, 1)   // package.path, `arg` and its words
                          : lua_script_call(L, script_job.path, script_job.args, script_job.args_len,
                                          script_job.home, 1);
    if (*r == LUA_OK)
        *r = timers_run(L);
}

static void run_job(void) {
    uint64_t t0 = started_us = time_us_64();
    leaving = false;
    lua_mem_begin(&mem, script_job.mem_limit, script_job.mem);
    script_job_begin();
    size_t cap;
    char *error = script_job_error(&cap);
    bool ok = false;

    // The string hash seed is Lua's own (lauxlib.c), which reads lua_seed.h's clock here.
    lua_State *L = lua_newstate(lua_mem_alloc, &mem, luaL_makeseed(NULL));
    main_L = L;
    running_L = L;
    if (!L) {
        snprintf(error, cap, "not enough memory to start");
    } else if (!state_opened(L)) {
        // Opening the libraries ran out of memory (the reserve, #710).
        const char *msg = lua_tostring(L, -1);
        snprintf(error, cap, "%s", msg ? msg : "not enough memory");
        running_L = L;          // lua_close() runs code on the main thread (and frees coroutines)
        lua_close(L);
        running_L = NULL;
        main_L = NULL;
    } else {
        next_timer_id = 0;
        // Every call that can raise an error runs under lua_pcall; if one is missed, the error
        // ends the job here (lua_guard_run) instead of in Lua's panic, which aborts.
        int r = LUA_OK;
        if (!lua_guard_run(L, run_script, &r, error, cap)) {
            // error has it
        } else if (leaving) {
            ok = !leave_status;
            if (!ok)
                snprintf(error, cap, "exit status %d", leave_status);
        } else if (r == LUA_OK) {               // the prompt's end too
            ok = true;
        } else if (r == LUA_ERRERR) {
            // The message handler (traceback) failed. It's simple, so in practice this means
            // the error came within a few levels of the C nesting limit (LUAI_MAXCCALLS) and
            // the handler's own calls went over it.
            snprintf(error, cap,
                     "C stack overflow (pcall, callbacks, metamethods or coroutines nested too deep)");
        } else {
            const char *msg = lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1) : NULL;
            snprintf(error, cap, "%s",
                     msg ? msg : "error (not a string)");
        }
#if SOS_HAVE_FILES
        char why[160];
        if (!lua_file_end(L, why, sizeof(why)) && ok) {     // what files the script didn't close still hold
            ok = false;
            snprintf(error, cap, "%s", why);
        }
#endif
        running_L = L;          // lua_close() runs code on the main thread (and frees coroutines)
        lua_close(L);
        running_L = NULL;
        main_L = NULL;
    }
    script_job_end(ok, mem.peak, (uint32_t)((time_us_64() - t0) / 1000));
}

static void lua_entry(void *arg) {
    (void)arg;
#if LUA_ARENA
    lua_fp_begin(lua_mem_fp(script_job.mem));
#endif
    run_job();
#if LUA_ARENA
    lua_fp_end();
#endif
}

// What the `core1` health check calls the task: the prompt, `lua -e`, or the script's file.
static const char *lua_detail(void) {
    if (script_job.repl)
        return "lua prompt";
    if (script_job.code)
        return "lua -e";
    const char *slash = strrchr(script_job.path, '/');
    return slash ? slash + 1 : script_job.path;
}

// Core 1 was reset under the script; on core 0.
static void lua_cut(const char *why) {
#if LUA_ARENA
    lua_fp_forget();
#endif
    script_host_cut(why);
}

const core1_kind_t lua_kind = {
    .name = "lua",
    .entry = lua_entry,
    .stack = CORE1_STACK,
    .resettable = false,                // it allocates and takes locks (core1.h)
    .detail = lua_detail,
    .beat = "hooks",
    .tick = lua_tick,
    .boxed = LUA_ARENA,
    .patience_s = 10,                   // BGCHECK_CORE1_STOP_US: when the health check fails
    .cut = lua_cut,
    .show = script_host_show,
    .stop = script_host_stop,
    .at_prompt = script_host_at_prompt,
};
