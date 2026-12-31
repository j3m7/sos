// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Core 1's side of a script (src/lua/lua_core1.c) against a core 0 made up in lua_core1/fake_core0.c:
// what each `sos` function asks for, what it does with every kind of answer, and where it stops.
// Each script below runs once with every answer good, and then once for each of its events (a request,
// a tick's sleep, a wait for room in the output) and each way that event can go wrong.
//
// What happened is compared with lua_core1/record.txt, which has a line for each script and way: how
// many runs, and a sum over their records. A difference is a change in what core 1 asks of core 0 or
// says to the script. To see it, run this program before and after the change and compare:
//
//   test_lua_core1 --show <script|all> [<way> [<event>]]     the records themselves
//   test_lua_core1 --write                                   record.txt again, for a change that is meant
//
// A new `sos` function gets a script here, and its requests a line in fake_core0.c's show() and serve();
// then --write. The sums are a 64-bit build's. http-out-of-memory, nested-too-deep and the two no-room
// scripts also depend on how much Lua allocates, so a new Lua, or a much larger `sos`, may need --write.

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lua_core1/fake_core0.h"
#include "test.h"

// The results of a call, the errors too, in one line.
#define TRY "local function try(n, f, ...) print(n, pcall(f, ...)) end "
// A table's fields in order, so that no record depends on how Lua's tables are laid out.
#define SHOW                                                                                        \
    "local function show(v) if type(v) ~= 'table' then return tostring(v) end local k = {} "       \
    "for n in pairs(v) do k[#k + 1] = n end "                                                       \
    "table.sort(k, function(a, b) return tostring(a) < tostring(b) end) "                          \
    "for i, n in ipairs(k) do k[i] = tostring(n) .. '=' .. show(v[n]) end "                        \
    "return '{' .. table.concat(k, ' ') .. '}' end "                                                \
    "local function tell(n, f, ...) local r = table.pack(pcall(f, ...)) "                          \
    "for i = 1, r.n do r[i] = show(r[i]) end print(n, table.concat(r, ' ')) end "

static const char *const prompt_lines[] = {
    "x = 6 * 7", "x", "for i = 1, 2 do", "print(i) end", "nosuch.field", "\tsos.ha", "\tnosuch.x",
    "if x then", "\x03" "print('after a reset')", "sos.sleep(120)", "sos.every(1, print)", "sos.input('?')",
    "#sos.http.get('https://a.example/200/big', {max_body = 10})", "io.open('small'):read('a')", NULL,
};
static const char *const prompt_exit[] = {"print(1)", "pcall(os.exit)", "print('went on')", NULL};
static const char *const prompt_at_home[] = {"io.open('small'):read('a')", "require('mine')", NULL};

static const struct {
    const char *name;
    fake_job_t job;
} scripts[] = {
    {"names", {.code = "local function names(t, at) local k = {} for n in pairs(t) do k[#k + 1] = tostring(n) end "
                       "table.sort(k) for _, n in ipairs(k) do print(at .. n) "
                       "if type(t[n]) == 'table' then names(t[n], at .. n .. '.') end end end names(sos, 'sos.')"}},
    {"print", {.code = "print(1, 2.5, 'three', nil, true) print() print(('x'):rep(300))"}},
    {"output-full", {.code = "for i = 1, 3 do print(('line %d '):format(i):rep(300)) end print('end')"}},
    {"output-and-messages", {.code = "io.write('one ') io.stderr:write('no ', 'good\\n') print('two') "
                                     "io.stderr:write(('e'):rep(3000)) print('end')"}},
    {"log", {.code = TRY "try(1, sos.log, 'hello') try(2, sos.log, 'bad', 'err') try(3, sos.log, 'x', 'loud') "
                         "try(4, sos.log, ('long'):rep(1500))"}},
    {"time", {.code = TRY "try(1, sos.time) try(2, os.date, '!%F %T') try(3, os.date, '!%Y', 0) try(4, os.date, '%F %T') "
                          "try(5, sos.zone) try(6, sos.time, {year = 2026, month = 1, day = 2}) try(7, sos.uptime)"}},
    {"time-in-a-zone", {.zone = "PST8PDT,M3.2.0,M11.1.0",
                        .code = TRY "try(1, os.date, '%F %T') try(2, sos.zone) try(3, os.date, '%H %Z', 0) "
                                    "try(4, os.time, {year = 2026, month = 7, day = 2}) "
                                    "try(5, sos.time, {year = 2026, month = 7, day = 2})"}},
    {"time-in-a-bad-zone", {.zone = "nonsense", .code = "print(sos.zone()) print(os.date('%H', 0))"}},
    {"os", {.zone = "PST8PDT,M3.2.0,M11.1.0", .home = "/home/ann",
            .code = TRY "try(1, os.time) try(2, os.date) try(3, os.date, '!%H', 0) try(4, os.date, '%H %Z', 0) "
                        "try(5, os.getenv, 'HOME') try(6, os.execute, 'ls') try(7, os.remove, 'none') "
                        "try(8, os.rename, 'none', 'b') print(type(os.clock()))"}},
    {"os-exit", {.code = "print(1) print(pcall(function() pcall(os.exit) print('caught') end)) print('went on')"}},
    {"os-exit-failed", {.code = "local f = io.open('small', 'r') xpcall(function() os.exit(3) end, print) print('went on')"}},
    {"os-exit-in-a-coroutine", {.code = "coroutine.wrap(function() coroutine.wrap(os.exit)(false) end)() print('went on')"}},
    {"os-exit-in-a-timer", {.code = "sos.every(0.02, function() print('t') os.exit(true) end)"}},
    {"os-exit-past-a-timer", {.code = "sos.after(3600, print) return pcall(os.exit, 3)"}},
    {"os-exit-past-a-coroutine", {.code = "coroutine.wrap(function() local c = coroutine.create(os.exit) coroutine.resume(c, 1) "
                                          "os.remove('small') sos.sleep(3600) end)() print('went on')"}},
    {"os-exit-and-a-file", {.code = "local f <close> = io.open('small', 'a') f:write('abc') os.exit()"}},
    {"os-exit-at-the-prompt", {.lines = prompt_exit}},
    {"sleep", {.code = TRY "try(1, sos.sleep, 120) try(2, sos.sleep, 0) try(3, sos.sleep, -5) try(4, sos.sleep, 50) "
                           "print(sos.uptime())"}},
    {"sleep-caught", {.code = "for i = 1, 3 do print(pcall(sos.sleep, 60)) end print('went on')"}},
    {"open", {.code = TRY "try(1, io.open, 'none') try(2, function() local f <close> = io.open('small') "
                          "for l in f:lines() do print(l) end print(f:seek('set', 4), f:read('a')) end) "
                          "try(3, function() local f = io.open('/w/b', 'w') f:write('a', 5, ('xy'):rep(3000)) "
                          "print(f:seek()) return f:close() end) "
                          "try(4, function() local f = io.open('big', 'r+') print(#f:read(5000)) f:write('z') end) "
                          "io.open('c', 'a'):write('left open')"}},
    {"copy", {.code = TRY "try(1, sos.copy, 'small', 'b') try(2, sos.copy, 'empty', 'b') try(3, sos.copy, 'big', 'b') "
                          "try(4, sos.copy, 'even', 'b') try(5, sos.copy, 'small', '/w/small') "
                          "try(6, sos.copy, 'none', 'b')"}},
    {"features", {.code = SHOW "tell(1, sos.features)"}},
    {"lfs", {.code = SHOW "print(lfs) local lfs = require 'lfs' tell(1, lfs.attributes, 'small') tell(2, lfs.attributes, 'none', 'mode') "
                          "tell(3, function() for f in lfs.dir('/d') do print(f) end end) "
                          "tell(4, function() for f in lfs.dir('/d') do print(f) if f ~= '.' and f ~= '..' then break end end end) "
                          "tell(5, lfs.mkdir, 'd') tell(6, lfs.rmdir, 'd') tell(7, lfs.currentdir)"}},
    {"hash", {.code = TRY "try(1, sos.hash, 'sha1', 'abc') try(2, sos.hash, 'sha256', '') "
                          "try(3, sos.hash, 'sha512', ('z'):rep(9000)) try(4, sos.hash, 'md5', 'x') "
                          "try(5, sos.hmac, 'sha256', 'key', 'text') try(6, sos.hmac, 'sha1', ('k'):rep(4097), 'x') "
                          "local r = sos.hash('sha1', 'abc', true) print(r and #r) "
                          "try(7, sos.hashfile, 'big') try(8, sos.hashfile, '/w/none', 'sha1')"}},
    {"tables", {.code = SHOW "for _, f in ipairs{'sensors', 'version', 'reset_reason', 'glitch', 'clock', 'who'} do "
                             "tell(f, sos[f]) end tell('wifi', sos.wifi.status) tell('ssh', sos.ssh.status) "
                             "tell('tls', sos.tls.roots) tell('sd', sos.sd.info) "
                             "tell('mem', function() local m = sos.mem() m.script = nil return m end)"}},
    {"log-pages", {.code = SHOW "tell(1, sos.dmesg) tell(2, sos.dmesg, 4) tell(3, sos.dmesg, -1)"}},
    {"health-pages", {.code = SHOW "tell(1, sos.health)"}},
    {"net", {.code = SHOW "tell(1, sos.wifi.scan) tell(2, sos.net.resolve, 'a.example') tell(3, sos.ping, 'b.example') "
                          "tell(4, sos.ping, 'b.example', 101) tell(5, sos.net.resolve, ('h'):rep(256))"}},
    {"board", {.code = TRY "try(1, sos.wall, 'hello all') try(2, sos.wall, ('w'):rep(5000)) try(3, sos.clock_sync) "
                           "try(4, sos.reboot, 'why not') try(5, sos.reboot, ('r'):rep(200)) try(6, sos.reboot)"}},
    {"random", {.code = "for _, n in ipairs{0, 5, 4096, 9000} do local r, why = sos.random(n) print(n, r and #r, why) end "
                        "print(pcall(sos.random, -1))"}},
    {"http-get", {.code = SHOW "tell(1, sos.http.get, 'https://a.example/200') "
                               "tell(2, sos.http.get, 'https://a.example/none/404') "
                               "tell(3, sos.http.head, 'https://a.example/none/200')"}},
    {"http-large", {.code = TRY "try(1, function() local r, why = sos.http.get('https://a.example/big/200') "
                                "return r and #r.body, why end) "
                                "try(2, function() local r, why = sos.http.get('https://a.example/big/200', "
                                "{max_body = 5000}) return r and #r.body, why end)"}},
    {"http-options", {.code = SHOW "tell(1, sos.http.post, 'https://a.example/201', 'the body', "
                                   "{content_type = 'text/plain', timeout = 5000}) "
                                   "tell(2, sos.http.request, {url = 'https://a.example/200', headers = {['X-A'] = 1}}) "
                                   "tell(3, sos.http.request, {url = 'https://a.example/200', "
                                   "headers = {['Content-Type'] = 'a/b'}, redirects = 3}) "
                                   "tell(4, sos.http.request, {}) tell(5, sos.http.request, {url = 5}) "
                                   "tell(6, sos.http.get, 'https://a.example/' .. ('u'):rep(5000)) "
                                   "tell(7, sos.http.get, 'https://a.example/200', {timeout = 0}) "
                                   "tell(8, sos.http.get, 'https://a.example/200', {headers = {['X'] = 'a\\0b'}})"}},
    {"http-download", {.code = SHOW "tell(1, sos.http.download, 'https://a.example/200', 'got') "
                                    "tell(2, sos.http.download, 'https://a.example/big/203', '/w/got') "
                                    "tell(3, sos.http.download, 'https://a.example/none/200', 'got') "
                                    "tell(4, sos.http.download, 'https://a.example/404', 'got') "
                                    "tell(5, sos.http.download, 'https://a.example/big/200', 'got', {max_body = 5000}) "
                                    "tell(6, sos.http.download, 'https://a.example/200', ('p'):rep(260)) "
                                    "tell(7, sos.http.download, 'https://a.example/206', 'got') "
                                    "tell(8, sos.http.download, 'https://a.example/201', 'got')"}},
    {"http-refused", {.code = TRY "local u = 'https://a.example/200' try(1, sos.http.get, 'a\\0b') "
                              "try(2, sos.http.get, u, {headers = 5}) try(3, sos.http.get, u, {headers = {5}}) "
                              "local h = {} for i = 1, 33 do h['X-' .. i] = 'v' end try(4, sos.http.get, u, {headers = h}) "
                              "try(5, function() return sos.http.download(u, '/' .. ('p'):rep(252)).size end) try(6, sos.http.get, u, 5)"}},
    {"http-in-a-coroutine", {.code = "local c = coroutine.create(function() return sos.http.get('https://a.example/big/200') end) "
                                     "local ok, r = coroutine.resume(c) print(ok, type(r)) print(coroutine.close(c))"}},
    {"http-out-of-memory", {.limit = 48 * 1024,
                            .code = "local t = {} print(pcall(function() while true do "
                                    "t[#t + 1] = sos.http.get('https://a.example/big/200').body end end)) t = nil "
                                    "print(io.open('small') ~= nil)"}},
    {"stdin", {.code = TRY "try(1, sos.stdin.read) try(2, sos.stdin.read, 5) try(3, sos.stdin.read, 0) "
                           "try(4, function() local n = 0 for l in sos.stdin.lines() do n = n + #l end return n end)"}},
    {"io-streams", {.code = TRY "io.write('name', '? ') try(1, io.read) io.write('again? ') try(2, io.read, 'L', 'n') try(3, io.read, 3) "
                                "io.stderr:write('a', 1, '\\n') try(4, function() local n = 0 for l in io.lines() do n = n + #l end return n end) "
                                "try(5, io.read, 'a') try(6, io.read)"}},
    // What stands in front of the question: the last line only, and none that couldn't be drawn again.
    {"io-prompts", {.code = "for _, p in ipairs{'one\\ntwo? ', 'tab\\t? ', ('p'):rep(80), ('p'):rep(81), '\\n', "
                            "('w'):rep(5000) .. '\\nwrapped? '} do io.write(p) io.read() sos.input() end"}},
    {"io-lines", {.code = TRY "try(1, function() for l in io.lines('small') do print(l) end end) try(2, function() io.lines('none') end) "
                              "io.output('new') io.write('x') print(io.type(io.output())) io.close() try(3, io.write, 'y')"}},
    {"input", {.code = TRY "try(1, sos.input, 'name? ') try(2, sos.input) try(3, sos.input, ('q'):rep(200))"}},
    {"screen", {.code = TRY "local s, why = sos.screen.open() print(s and s:size(), why) if s then "
                            "s:row(1, 'top') s:row(2, {'a', {'b', 'bold red'}}) s:cursor(1, 2) try(1, s.flush, s) "
                            "try(2, s.key, s) try(3, s.key, s, 0.5) try(4, s.key, s, 1) try(5, s.key, s, 1) "
                            "s:row(3, 'again') try(6, s.close, s) try(7, s.flush, s) end"}},
    {"screen-left-open", {.code = "local s = sos.screen.open() s = nil collectgarbage() print(sos.screen.open())"}},
    {"timers", {.code = "local n = 0 local id id = sos.every(0.07, function(i) n = n + 1 print('every', i == id, n) "
                        "if n == 3 then print(sos.cancel(id)) end end) sos.after(0.1, function() print('after') "
                        "sos.log('in a timer') end) print(pcall(sos.every, 0.001, print)) print(sos.cancel(99))"}},
    {"timer-fails", {.code = "sos.after(0.02, function() error('in the timer') end) sos.after(1, print)"}},
    {"refused", {.code = TRY "try(1, sos.after, -1, print) try(2, sos.after, 1e9, print) try(3, sos.after, 1, 5) "
                         "try(4, setmetatable, {}, {__gc = print}) try(5, package.searchpath, 'a', '/x/?', '') "
                         "try(6, sos.ping, 'a', 0) try(7, sos.base64.encode, 'a', 'odd') "
                         "try(8, function() package.path = nil require('x') end)"}},
    {"nested-too-deep", {.code = "local function f(n) return pcall(f, n + 1) end print(f(1)) "
                                 "local s = 'a' local function g() return s:gsub('a', g) end print(pcall(g)) g()"}},
    // What Lua's own loaders and bytecode functions leave a script: nothing of them, and these messages.
    {"text-only", {.code = SHOW TRY "local bc = '\\27Lua\\x55\\0\\x19\\x93\\r\\n\\x1a\\n' "
                                "for _, m in ipairs{'none', 't', 'b', 'bt', 'B', ''} do "
                                "if m == 'none' then print(m, load(bc)) print(m, load(bc, '=c', nil, {})) "
                                "else print(m, load(bc, '=c', m)) print(m, load('return 1', '=c', m) ~= nil) end end "
                                "local i = 0 print(load(function() i = i + 1 return bc:sub(i, i) end)) "
                                "print(load('(', '=c')) print(load(bc:sub(1, 1))) print(load('#!x\\nreturn 1')) "
                                "print(dofile, loadfile, string.dump, ('').dump) try(1, string.dump, print) "
                                "try(2, dofile, 'small') print(select('#', load('return ...')(1, 2)))"}},
    {"package", {.code = SHOW TRY "local k = {} for n, v in pairs(package) do k[#k + 1] = n .. ' ' .. type(v) end table.sort(k) "
                              "print(table.concat(k, ', ')) print(package.path) print(#package.cpath, (package.config:gsub('\\n', '|'))) "
                              "print(#package.searchers, package.loadlib) print(package.loaded.string == string, package.loaded._G == _G) "
                              "try(1, require, 'none') try(2, require, 'a.b-c') try(3, require) try(4, require, {}) "
                              "try(5, package.searchers[1], 'x') try(6, package.searchers[1]) "
                              "package.preload.p = function(...) print('p', ...) return nil end try(7, require, 'p') try(8, require, 'p') "
                              "package.preload.q = function() return false end try(9, require, 'q') print(package.loaded.p, package.loaded.q) "
                              "package.preload.e = function() error('mine') end try(10, require, 'e') "
                              "package.preload.s = function(n) package.loaded[n] = 'set' end try(11, require, 's') "
                              "package.searchers[3] = function(n) return 'third ' .. n end try(12, require, 'none') "
                              "package.searchers[3] = function(n) return end try(13, require, 'none') "
                              "package.searchers = {} try(14, require, 'none') package.searchers = nil try(15, require, 'none') "
                              "package.searchers = 5 try(16, require, 'none')"}},
    {"require", {.home = "/home/ann",
                 .code = TRY "try(1, require, 'shared') try(2, require, 'mine') try(3, require, 'none') "
                             "try(4, require, 'broken') try(5, package.searchpath, 'shared', package.path) "
                             "try(6, package.searchpath, 'x', '?;/y/?') print(package.path)"}},
    {"file-with-args", {.path = "/s/args.lua", .arg = "word", .home = "/home/ann"}},
    {"file-by-name", {.path = "/s/run.lua"}},
    {"file-bad", {.path = "/s/bad.lua"}},
    {"file-missing", {.path = "/s/none.lua"}},
    {"errors", {.code = "local ok = xpcall(function() error({}) end, function(e) print(type(e)) return e end) print(ok) "
                        "error('the last word')"}},
    {"error-not-text", {.code = "error({})"}},
    {"closed-on-a-stop", {.code = "local t <close> = setmetatable({}, {__close = function() print('closing') "
                                  "sos.log('closing') end}) for i = 1, 3 do sos.sleep(40) io.open('small'):close() end"}},
    {"stop-caught", {.code = "for i = 1, 4 do print(pcall(function() sos.sleep(60) return io.open('small'):read('a') end)) end "
                             "for i = 1, 3 do print(i, io.open('small') ~= nil) end"}},
    {"no-room", {.limit = 16 * 1024, .code = "print(#('x'):rep(12000))"}},
    {"no-room-to-start", {.limit = 4 * 1024, .code = "print(1)"}},
    {"prompt", {.lines = prompt_lines}},
    {"prompt-with-a-home", {.lines = prompt_at_home, .home = "/home/ann"}},
    {"codecs", {.code = TRY "try(1, sos.base64.encode, 'hello') try(2, sos.base64.decode, 'aGVsbG8=') "
                            "try(3, sos.base64.decode, '***') try(4, sos.json.encode, {1, 2, {a = true}}) "
                            "try(5, function() return sos.json.decode('[1, 2]')[2] end) try(6, sos.json.decode, '{')"}},
};

#define SCRIPTS (sizeof(scripts) / sizeof(scripts[0]))
#define LINE_MAX_ 96

static uint64_t sum(uint64_t h, const char *s, size_t n) {
    for (size_t i = 0; i < n; i++)
        h = (h ^ (uint8_t)s[i]) * 1099511628211u;
    return h;
}

// One script gone wrong one way at each of its events in turn: the line for record.txt.
static void line_for(unsigned s, wrong_t wrong, unsigned events, char out[LINE_MAX_]) {
    uint64_t h = 14695981039346656037u;
    unsigned runs = wrong == WRONG_NOTHING ? 1 : events;
    for (unsigned at = 1; at <= runs; at++) {
        size_t n;
        fake_core0_run(&scripts[s].job, wrong, wrong == WRONG_NOTHING ? 0 : at);
        const char *r = fake_core0_record(&n);
        h = sum(h, r, n);
    }
    snprintf(out, LINE_MAX_, "%s %s %u %016" PRIx64, scripts[s].name, fake_core0_wrong_name(wrong), runs, h);
}

static unsigned events_of(unsigned s) { return fake_core0_run(&scripts[s].job, WRONG_NOTHING, 0); }

// The file's line for the script and way that `now` starts with, or "" if it has none.
static void line_in(FILE *f, const char *now, char was[LINE_MAX_]) {
    size_t names = (size_t)(strchr(strchr(now, ' ') + 1, ' ') + 1 - now);
    rewind(f);
    while (fgets(was, LINE_MAX_, f)) {
        if (!strncmp(was, now, names)) {
            was[strcspn(was, "\n")] = '\0';
            return;
        }
    }
    was[0] = '\0';
}

TEST(same_as_the_record) {
    FILE *f = fopen(RECORD_FILE, "r");
    CHECK(f != NULL);
    if (!f)
        return;
    int failed = test_failures;
    unsigned lines = 0;
    for (unsigned s = 0; s < SCRIPTS; s++) {
        unsigned events = events_of(s);
        for (wrong_t w = WRONG_NOTHING; w < WRONG_KINDS; w++, lines++) {
            char now[LINE_MAX_], was[LINE_MAX_];
            line_for(s, w, events, now);
            line_in(f, now, was);
            if (strcmp(now, was))
                fprintf(stderr, "was: %s\nnow: %s\n", was[0] ? was : "(not in the record)", now);
            CHECK(!strcmp(now, was));
        }
    }
    rewind(f);
    for (int c; (c = fgetc(f)) != EOF; )
        lines -= c == '\n';
    CHECK_EQ(lines, 0);                          // else the file has lines for scripts that are gone
    fclose(f);
    if (test_failures != failed)
        fprintf(stderr, "Core 1 asks or says something else than before. To see what, compare\n"
                        "    test_lua_core1 --show <script> <way>\n"
                        "from before and after the change. If it is meant: test_lua_core1 --write\n");
}

TEST(the_mailbox_rules_are_kept) {
    const char *broken = fake_core0_broken();
    if (broken)
        fprintf(stderr, "%s\n", broken);
    CHECK(!broken);
}

// Beside the file first: a run that crashes leaves the old one.
static int write_record(void) {
    FILE *f = fopen(RECORD_FILE ".new", "w");
    if (!f)
        return 1;
    for (unsigned s = 0; s < SCRIPTS; s++) {
        unsigned events = events_of(s);
        for (wrong_t w = WRONG_NOTHING; w < WRONG_KINDS; w++) {
            char now[LINE_MAX_];
            line_for(s, w, events, now);
            fprintf(f, "%s\n", now);
        }
    }
    bool failed = ferror(f);
    if (fclose(f) != 0 || failed) {
        remove(RECORD_FILE ".new");
        return 1;
    }
    return rename(RECORD_FILE ".new", RECORD_FILE) != 0;
}

// The records of the scripts called `name` ("all": every one), of one way and event or all of them.
static int show(const char *name, const char *way, unsigned only) {
    bool found = false;
    for (unsigned s = 0; s < SCRIPTS; s++) {
        if (strcmp(name, "all") && strcmp(name, scripts[s].name))
            continue;
        found = true;
        unsigned events = events_of(s);
        for (wrong_t w = WRONG_NOTHING; w < WRONG_KINDS; w++) {
            if (way && strcmp(way, fake_core0_wrong_name(w)))
                continue;
            for (unsigned at = 1; at <= (w == WRONG_NOTHING ? 1 : events); at++) {
                if (only && at != only)
                    continue;
                size_t n;
                fake_core0_run(&scripts[s].job, w, w == WRONG_NOTHING ? 0 : at);
                printf("== %s %s %u\n%s", scripts[s].name, fake_core0_wrong_name(w), at, fake_core0_record(&n));
            }
        }
    }
    return found ? 0 : 2;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--write"))
        return write_record();
    if (argc >= 3 && !strcmp(argv[1], "--show"))
        return show(argv[2], argc > 3 ? argv[3] : NULL, argc > 4 ? (unsigned)atoi(argv[4]) : 0);
    if (test_args(argc, argv))
        return 2;
    RUN(same_as_the_record);
    RUN(the_mailbox_rules_are_kept);
    if (test_unknown_names())
        return 2;
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
