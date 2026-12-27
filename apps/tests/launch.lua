-- The board's launchers (<app>/bin) under plain Lua 5.5, from apps/:
--   lua tests/launch.lua
-- A stand-in for SOS: `sos` (without its own file calls), `io`, `os` and `lfs` over a temporary card, and a user's package.path.
local io, os = io, os
local passed, failed = 0, 0
local function ok(cond, what)
  if cond then passed = passed + 1 else failed = failed + 1 print("FAIL  " .. what) end
end

local card = os.tmpname()
os.remove(card)
local HOME = "/home/alice"
assert(os.execute(("mkdir -p '%s%s/apps' && mkdir '%s%s/bin' && cp */bin/* '%s%s/bin/' && cp -r files geom tui foil vlm airfoils mailfilter vpnconf web '%s%s/apps/'")
  :format(card, HOME, card, HOME, card, HOME, card, HOME)))

local function map(path)                         -- SOS's path_resolve, onto the temporary card
  if path:sub(1, 1) ~= "/" then path = HOME .. "/" .. path end
  local parts = {}
  for p in path:gmatch("[^/]+") do
    if p == ".." then parts[#parts] = nil elseif p ~= "." then parts[#parts + 1] = p end
  end
  return card .. "/" .. table.concat(parts, "/")
end
local function read(path, off, n)
  local f, err = io.open(map(path), "rb")
  if not f then return nil, err end
  if off then f:seek("set", off) end
  local s = f:read(off and (n or 32768) or "a") or ""
  f:close()
  return s
end
local function put(mode)
  return function(path, s)
    local f, err = io.open(map(path), mode)
    if not f then return nil, err end
    f:write(s) f:close()
    return true
  end
end
package.path = "geom/?.lua;files/?.lua;" .. package.path
local json = require("hostjson")
local hostlfs = require("hostlfs")
package.loaded.hostlfs = nil                     -- a board has none
local default = "/var/lua/lib/?.lua;./?.lua"
local searcher = function(name)
  for t in package.path:gmatch("[^;]+") do
    local path = t:gsub("%?", (name:gsub("%.", "/")))
    local s = read(path)
    if s then return assert(load(s, "@" .. path, "t")), path end
  end
  return "\n\tno file for " .. name
end
local builtin = {}
for k in pairs(package.loaded) do builtin[k] = k ~= "hostjson" end
local searchers = package.searchers

-- For web: the pages sos.http answers with (by address: a string, or {status =, headers =,
-- body =}), what was asked for, every path a file was written at, and the screen's rows as last drawn.
local site, asked, wrote, screen = nil, {}, {}, {}
local function answer(u, opts, body)
  asked[#asked + 1] = { url = u, body = body }
  local r = site and site[u]
  if not r then return nil, "no route to " .. u end
  if type(r) == "string" then r = { status = 200, body = r, headers = { ["content-type"] = "text/html" } } end
  return { status = r.status, reason = r.reason or "", headers = r.headers or {}, body = r.body or "" }
end

-- io, os and lfs as SOS has them, over the card: no popen, no command to run, os.exit ends the script.
local EXIT = {}
local status                                     -- what the last run ended with
local system = false                             -- started from /var/bin, where root installed it for everyone
local old_image = false                          -- an SOS from before io, os and lfs
local function board_io()
  return {
    open = function(path, mode)
      local f, why, n = io.open(map(path), mode)
      if mode and mode:find("[wa]") then wrote[#wrote + 1] = path end
      if f then return f end
      return nil, path .. ": " .. why:sub(#map(path) + 3), n
    end,
    lines = function(path) assert(path, "nothing is piped in") return io.lines(map(path)) end,
    write = function(...) return io.write(...) end,
  }
end
local function board_os()
  return {
    time = os.time, date = os.date, clock = os.clock, getenv = function() end,
    remove = function(p) return os.remove(map(p)) end,
    rename = function(a, b) return os.rename(map(a), map(b)) end,
    exit = function(code) EXIT.code = code error(EXIT, 0) end,
    execute = function(c) if c then return nil, "exit", 127 end return false end,
  }
end
local board_lfs = {}
for name, f in pairs(hostlfs) do board_lfs[name] = function(p, ...) return f(map(p), ...) end end

-- Runs `name` with its words as SOS does by name; what it printed.
local function run(name, words, answers, user, keys)
  for k in pairs(package.loaded) do if not builtin[k] then package.loaded[k] = nil end end
  local out, n, print0 = {}, 0, print
  package.path = HOME .. "/bin/?.lua;" .. (user == false and "" or HOME .. "/lib/?.lua;") .. default
  package.searchers = { searchers[1], searcher }
  sos = {
    json = json,
    http = {
      download = function(u, path, opts)
        local r, why = answer(u, opts)
        if not r then return nil, why end
        if r.status == 200 then
          wrote[#wrote + 1] = path
          put("wb")(path, r.body)
          r.size, r.body = #r.body, nil
        end
        return r
      end,
      post = function(u, body, opts) return answer(u, opts, body) end,
    },
    uptime = os.clock, mem = function() return { script = { limit = 8 << 20, used = 1 << 20 } } end,
    input = function() n = n + 1 return (answers or {})[n] end,
    screen = { open = function()
      if not keys then return nil, "no terminal" end
      local cols = 80
      local s, k = { size = function() return 24, cols end }, 0
      function s:key(wait)
        if wait == 0 then return nil end          -- no key while a page is being laid out
        k = k + 1
        local key = keys[k] or "q"
        local to = key:match("^resize:(%d+)$")    -- the terminal is now this wide
        if to then cols, key = tonumber(to), "resize" end
        return key
      end
      function s:row(r, spans)
        local row = {}
        for _, it in ipairs(type(spans) == "table" and spans or { spans }) do
          row[#row + 1] = type(it) == "table" and it[1] or it
          out[#out + 1] = row[#row]
        end
        screen[r] = table.concat(row)
      end
      function s:cursor() end
      function s:flush() end
      function s:close() end
      return s
    end },
  }
  _G.io, _G.os = nil, nil
  if not old_image then _G.io, _G.os, package.loaded.lfs = board_io(), board_os(), board_lfs end
  print = function(...)
    local t = table.pack(...)
    for i = 1, t.n do t[i] = tostring(t[i]) end
    out[#out + 1] = table.concat(t, "\t")
  end
  arg = { [0] = (system and "/var" or HOME) .. "/bin/" .. name, table.unpack(words) }
  local text = read(arg[0])
  local good, err = pcall(load("--" .. text:sub(3), "@" .. name, "t"), table.unpack(words))
  status = good or err == EXIT and EXIT.code or 1
  if err == EXIT then good = true end
  local editor = name ~= "geom" or pcall(require, "editor")
  print, _G.io, _G.os, sos = print0, io, os, nil
  package.loaded.lfs = nil
  out = table.concat(out, "\n")
  if not good then out = out .. "\nERROR " .. tostring(err) end
  return out, good and editor
end

local function has(what, out, good, pattern)
  ok(good and out:find(pattern), what .. ": " .. out:sub(-600))
end

-- What an update finds on a board: these modules of an earlier install, which knew less.
for _, d in ipairs({ "foil", "vlm", "web" }) do put("wb")("apps/" .. d .. "/files.lua", "return {}") end

local e387 = assert(io.open("foil/tests/xfoil/e387.dat")):read("a")
put("wb")("e387.dat", e387)
local o, g = run("airfoil-import", { "e387.dat" })
has("airfoil-import", o, g, "1 imported.*into /home/alice/airfoils")
o, g = run("airfoil-list", {})
has("airfoil-list", o, g, "e387.*1 listed, from /home/alice/airfoils")
put("wb")("bad.dat", "x\n1 0\n0 0\n")
o, g = run("airfoil-import", { "bad.dat" })
has("a file refused", o, g, "refused  bad.dat.*1 refused")
ok(status == 1, "is a failed command")
ok(read("bin/airfoil-seed"):find("\n-airfoil-import", 1, true), "which airfoil-seed goes on after")
os.execute(("mkdir '%s/up' && cp foil/tests/xfoil/n0012_pane.dat foil/tests/xfoil/e387.dat '%s/up/'"):format(card .. HOME, card .. HOME))
o, g = run("airfoil-import", { "--quick", "up" })
has("airfoil-import of a directory", o, g, "1 imported, 1 unchanged")
o, g = run("airfoil-list", { "^n0012" })
has("--quick measures nothing", o, g, "n0012_pane%s+%(not measured%)")
o, g = run("airfoil-list", { "--bad" })
has("a bad option ends it", o, g, "unknown option %-%-bad$")
ok(status == 2, "with status 2")
o, g = run("airfoil-list", {}, nil, false)
has("no user: /var/airfoils", o, g, "from /var/airfoils")
o, g = run("foil", { "e387" }, { "alfa 2", "quit" })
has("foil with a database name", o, g, "CL")
-- An SOS from before io, os and lfs: every launcher says so.
old_image = true
for _, name in ipairs({ "airfoil-import", "airfoil-list", "foil", "foil-polars", "geom", "mailfilter", "vlm", "vpnconf", "web" }) do
  o, g = run(name, {})
  ok(not g and o:find("ERROR " .. name .. " needs a newer SOS (one with lfs): update the image", 1, true), name .. " on an older SOS: " .. o)
end
old_image = false
o, g = run("foil-polars", {})
has("foil-polars without a job", o, g, "job file")
local avl = assert(io.open("vlm/tests/avl/supergee.avl")):read("a")
put("wb")("s.avl", avl)
o, g = run("vlm", { "s.avl" }, { "x", "quit" })
has("vlm", o, g, "CL")
o, g = run("mailfilter", {})
has("mailfilter", o, g, "usage: mailfilter")
o, g = run("vpnconf", {})
ok(not g and o:find("usage: vpnconf", 1, true), "vpnconf without words: " .. o)
o, g = run("web", { "-d" })
has("web's usage", o, g, "usage: web")
put("wb")("note.html", "<h1>A note</h1><p>with a <a href=x>link</a>")
o, g = run("web", { "-d", "note.html" })
has("web, a file as text", o, g, "^A note\n\nwith a link$")
o, g = run("web", {}, nil, nil, { "]", "q" })
has("web, its help on the screen", o, g, "web: a text browser.*Tab.*the next link")
ok(not read(".web/1.txt"), "web leaves no files behind")

-- web against a page that means harm, the whole program: nothing of the page's is a control
-- character on the screen or in what is printed, wherever it shows (title, text, the bottom
-- row's addresses and names, a field being edited, an error).
local function clean(what, s)
  local bad = s:match("[%z\1-\9\11-\31\127]") or s:match("\194[\128-\159]") or s:match("\226\128[\168-\174]") or
              s:match("\226\129[\166-\169]")
  ok(not bad, what .. ": " .. (bad and ("%q"):format(bad) or ""))
end
local E = "\27[31m\u{9b}2J\u{202e}\u{2066}\7\0\8"
-- (%E in the page is E; not a chain of "..", which this file couldn't be compiled with on a board)
put("wb")("evil.html", ([[<title>T%E&#27;[5m</title><meta http-equiv=refresh content='0; url=/r%E'>
<h1 id='i%E'>H%E</h1><p>text %E &#x9b;31m &#27;[2J &#x202e;</p><pre>pre	%E]] .. "\27]0;t\7" .. [[</pre>
<a href='https://x.example/%E'>link%E</a> <img alt='alt%E'>
<form action='/x%E'><input name='n%E' value='v%E' placeholder='p%E'>
<input name=m placeholder='hint%E'><select name=s><option label='o%E'>x</select>
<textarea name=t>ta
%E</textarea><button name=b>Go%E</button></form>]]):gsub("%%E", function() return E end))
screen = {}
o, g = run("web", { "evil.html" }, nil, nil,
           { "tab", "tab", "tab", "enter", "x", "left", "esc", "tab", "tab", "enter", "tab", "enter", "esc", "tab", "=", "/", "z" .. E, "enter", "q" })
ok(g and o:find("link", 1, true) and o:find("Enter edits n", 1, true) and o:find("Enter sends the form", 1, true),
   "web shows a hostile page: " .. o:sub(-300))
clean("no control character from a page reaches the screen", o)
o, g = run("web", { "-d", "evil.html" })
ok(g and o:find("link", 1, true), "web -d prints it")
clean("nor the terminal when it is printed", o)
site = { ["https://x.example/"] = { status = 200, body = "x", headers = { ["content-type"] = "image/\27]0;pwn\7\u{9b}31m" } },
         ["https://x.example/loc"] = { status = 302, headers = { location = "gopher\27[31m://x/" } } }
o, g = run("web", { "-d", "https://x.example/" })
ok(g and o:find("not a page (image/", 1, true), "what a server calls its page is said: " .. o)
clean("and cleaned", o)
o, g = run("web", { "https://x.example/loc" }, nil, nil, { "g", "x.example", "enter", "q" })
clean("so are the errors on the bottom row", o)

-- Only https is asked for, wherever an address comes from; and a page's files are named by web.
site = {
  ["https://t.example/"] = "<title>Start</title><base href='http://t.example/'><a href='http://t.example/a'>a</a> " ..
    "<form method=post action='http://t.example/post'><input type=submit value=Send></form>" ..
    "<form action='http://u.example/get'><input type=hidden name=q value=1><input type=submit value=Get></form>",
  ["https://t.example/a"] = "<title>A</title>a",
  ["https://t.example/post"] = { status = 307, headers = { location = "http://u.example/post2" } },
  ["https://u.example/post2"] = "<title>Posted</title><a href='/1'>one</a>",
  ["https://u.example/get?q=1"] = { status = 301, headers = { location = "http://u.example/../../etc/passwd?a=/../b#/c" } },
  ["https://u.example/etc/passwd?a=/../b"] = { status = 200, body = "<title>../../evil</title>got",
    headers = { ["content-type"] = "text/html", ["content-disposition"] = "attachment; filename=\"../../evil\"" } },
}
for i = 1, 5 do site["https://u.example/" .. i] = "<title>P" .. i .. "</title><a href='/" .. (i + 1) .. "'>next</a>" end
asked, wrote, screen = {}, {}, {}
o, g = run("web", { "http://t.example/" }, nil, nil, {
  "tab", "enter", "left",                         -- the link, and back
  "tab", "tab", "enter", "left",                  -- the GET form, through its redirect, and back
  "resize", "up", "enter",                        -- the POST form
  "tab", "enter", "tab", "enter", "tab", "enter", "tab", "enter", "tab", "enter",   -- five pages on
  "left", "left", "left", "left",                 -- back to the first of them
  "left", "n",                                    -- the form's answer: not again
  "=", "q" })
local seen, bad = {}, nil
for _, a in ipairs(asked) do
  seen[#seen + 1] = (a.body and "POST " or "") .. a.url
  if not a.url:find("^https://") then bad = a.url end
end
seen = table.concat(seen, "\n")
ok(g and not bad and #asked >= 12, "web asks for nothing without https: " .. tostring(bad) .. "\n" .. seen)
ok(seen:find("https://t.example/a\n", 1, true) and seen:find("https://u.example/etc/passwd?a=/../b", 1, true) and
   seen:find("POST https://t.example/post\nPOST https://u.example/post2\n", 1, true), "the pages were the ones meant:\n" .. seen)
local _, posts = seen:gsub("POST ", "")
ok(posts == 2 and (screen[1] or ""):find("Start", 1, true) and (screen[24] or ""):find("^https://t%.example/$"),
   "a form's answer declined on the way back: the page before it, nothing sent again: " .. tostring(screen[1]))
bad = nil
for _, path in ipairs(wrote) do
  if not path:find("^/home/alice/%.web/%d+%.%l%l%l$") then bad = path end
end
ok(#wrote > 20 and not bad, "web names its files itself, in ~/.web: " .. tostring(bad))
ok(sos == nil and not read(".web/1.htm") and io.popen("ls -A '" .. map(".web") .. "'"):read("a") == "", "and leaves none")

-- Tab, when a link's text starts on the line after the one its mark is on.
put("wb")("wrap.html", "<a href=/one>one</a> " .. ("<p>filler</p>"):rep(9) .. "<p>" .. ("a"):rep(70) ..
  " <a href=/two> bbbbbbbbbbbbbbbbbbbbbbbb</a> <a href=/three>three</a>")
screen = {}
o, g = run("web", { "wrap.html" }, nil, nil, { "tab", "tab", "tab", "q" })
ok(g and (screen[24] or ""):find("/three$"), "Tab goes on past a link whose text wraps: " .. tostring(screen[24]))
site = nil

-- A narrower terminal: the page is laid out again from the card, under names of web's own, and
-- what was typed and ticked in its form is still there; a resize while a question is asked too.
put("wb")("form.html", "<title>F</title><p>" .. ("word "):rep(40) .. "<form action=x><input name=a value=one> " ..
  "<input type=checkbox name=c> <select name=s><option>red<option>blue</select> <input name=b> <input type=submit value=Send></form>")
wrote, screen = {}, {}
o, g = run("web", { "form.html" }, nil, nil,
           { "tab", "tab", "enter", "tab", "enter", "resize:50", "tab", "tab", "tab", "tab", "enter", "resize:44", "t", "y", "p", "enter", "q" })
local form = ""
for r = 2, 23 do
  if (screen[r] or ""):find("Send", 1, true) or (screen[r] or ""):find("one", 1, true) then form = form .. screen[r] end
end
ok(g and form:find("[x]", 1, true) and form:find("blue", 1, true) and form:find("typ", 1, true) and
   #(screen[1] or "") == 44, "web keeps a form's state when the terminal narrows: " .. form .. " / " .. tostring(screen[1]))
bad = nil
local layouts = {}
for _, path in ipairs(wrote) do
  if not path:find("^/home/alice/%.web/%d+%.%l%l%l$") then bad = path end
  layouts[path:match("(%d+)%.txt$") or ""] = true
end
ok(not bad and layouts["1"] and layouts["2"] and layouts["3"], "each layout in files web named: " .. tostring(bad))

-- What was typed stays in its own field when a menu opens above it with a field of the same
-- name, and web -d lays the menus out.
do
  local six = {}
  for i = 1, 6 do six[i] = "<li><a href=" .. i .. ">item" .. i .. "</a></li>" end
  put("wb")("menu.html", "<title>M</title><nav aria-label=Site><ul>" .. table.concat(six) .. "</ul>" ..
    "<form action=/s><input name=q> <input type=submit value=Find></form></nav>" ..
    "<p>para<form action=/s><input name=q> <input type=submit value=Send></form>")
  wrote, screen = {}, {}
  o, g = run("web", { "menu.html" }, nil, nil, { "tab", "tab", "enter", "t", "y", "p", "enter", "m", "q" })
  local typed, send, find = 0, "", ""
  for r = 2, 23 do
    local row = screen[r] or ""
    if row:find("typ", 1, true) then typed = typed + 1 end
    if row:find("Send", 1, true) then send = row end
    if row:find("Find", 1, true) then find = row end
  end
  ok(g and typed == 1 and send:find("typ", 1, true) and find ~= "" and not find:find("typ", 1, true),
     "web keeps what was typed in its own field when a menu opens: " .. send .. " / " .. find)
  -- and in a field inside a menu when the menu is folded and laid out again
  wrote, screen = {}, {}
  o, g = run("web", { "menu.html" }, nil, nil, { "m", "tab", "tab", "tab", "tab", "tab", "tab", "tab", "tab", "enter", "z", "z", "q", "enter", "m", "m", "q" })
  find = ""
  for r = 2, 23 do
    if (screen[r] or ""):find("Find", 1, true) then find = screen[r] end
  end
  ok(g and find:find("zzq", 1, true), "and what was typed in a menu's field when the menu is folded and opened: " .. find)
  o, g = run("web", { "-d", "menu.html" })
  has("web -d, the menus laid out", o, g, "item6.*Find.*para")
end

-- Words typed at "Go to" are searched for, where a prefix says.
site = { ["https://frogfind.com/?q=pi+zero"] = "<title>F</title>frog", ["https://lite.duckduckgo.com/lite/?q=pi"] = "<title>D</title>duck",
         ["https://en.wikipedia.org/w/index.php?search=pi+zero"] = "<title>W</title>wiki",
         ["https://frogfind.com/?q=%21x+pi"] = "<title>F</title>frog", ["https://frogfind.com/?q=pi"] = "<title>F</title>frog" }
asked, screen = {}, {}
o, g = run("web", {}, nil, nil, { "g", "p", "i", " ", "z", "e", "r", "o", "enter",
  "g", "!", "w", " ", "p", "i", " ", "z", "e", "r", "o", "enter", "g", "!", "d", " ", "p", "i", "enter", "q" })
ok(g and #asked == 3 and asked[1].url == "https://frogfind.com/?q=pi+zero" and
   asked[2].url == "https://en.wikipedia.org/w/index.php?search=pi+zero" and asked[3].url == "https://lite.duckduckgo.com/lite/?q=pi" and
   (screen[2] or ""):find("duck", 1, true), "web searches where a prefix says: " .. #asked .. " " .. tostring(asked[1] and asked[1].url) .. " " ..
   tostring(asked[2] and asked[2].url) .. " / " .. tostring(screen[2]) .. " / " .. tostring(screen[24]))
site = nil

-- A page's menu is a line that Enter opens and folds again; the page is shown from its main part.
put("wb")("menu.html", "<title>M</title><header>" .. ("<p>top</p>"):rep(4) .. "<nav aria-label=Site><a href=1>one</a> " ..
  "<a href=2>two</a> <a href=3>three</a> <a href=4>four</a> <a href=5>five</a></nav></header>" ..
  "<main><h1>Main part</h1>" .. ("<p>text</p>"):rep(30) .. "</main>")
local function rows_with(what)
  local t = {}
  for r = 2, 23 do
    if (screen[r] or ""):find(what, 1, true) then t[#t + 1] = r end
  end
  return table.concat(t, " ")
end
screen = {}
o, g = run("web", { "menu.html" }, nil, nil, { "q" })
ok(g and (screen[2] or ""):find("Main part", 1, true) and (screen[24] or ""):find("Home goes to its top", 1, true),
   "web shows a page from its main part: " .. tostring(screen[2]) .. " / " .. tostring(screen[24]))
screen = {}
o, g = run("web", { "menu.html" }, nil, nil, { "home", "tab", "q" })
ok(g and rows_with("[+] Site (5 links)") == "10" and (screen[24] or ""):find("Enter lays this menu out", 1, true),
   "a menu is a line: " .. rows_with("[+] Site") .. " / " .. tostring(screen[24]))
screen = {}
o, g = run("web", { "menu.html" }, nil, nil, { "home", "tab", "enter", "q" })
ok(g and rows_with("[-] Site") == "10" and rows_with("one two three four five") == "11" and
   (screen[24] or ""):find("Enter folds this menu", 1, true), "Enter lays it out: " .. tostring(screen[10]) .. " / " .. tostring(screen[24]))
screen = {}
o, g = run("web", { "menu.html" }, nil, nil, { "home", "tab", "enter", "resize:60", "q" })
ok(g and rows_with("[-] Site") ~= "" and #(screen[1] or "") == 60, "it stays laid out when the terminal narrows")
screen = {}
o, g = run("web", { "menu.html" }, nil, nil, { "home", "tab", "enter", "enter", "q" })
ok(g and rows_with("[+] Site (5 links)") == "10" and rows_with("one two") == "", "Enter folds it again: " .. tostring(screen[10]))
screen = {}
o, g = run("web", { "menu.html" }, nil, nil, { "m", "q" })
ok(g and rows_with("[-] Site") == "10" and rows_with("one two three four five") == "11", "m lays all menus out: " .. tostring(screen[10]))
screen = {}
o, g = run("web", { "menu.html" }, nil, nil, { "m", "m", "q" })
ok(g and rows_with("[+] Site (5 links)") == "10", "and folds them: " .. tostring(screen[10]))
o, g = run("geom", { "new.json" })
has("geom, its editor included", o, g, "geom: no terminal")
o, g = run("geom", { "new.json" }, nil, nil, { "w", "q" })
has("geom's 3D page, its address", o, g, "http://<this board>/~alice/new%.html")
ok((read("public_html/new.html") or ""):find("</html>\n$") and not read("public_html/new.html.tmp"),
  "the page is in public_html, whole")
for name, m in pairs({ foil = " -p -m 4M", ["foil-polars"] = " -p -m 4M", vlm = " -p -m 6M", geom = " -p -m 2M",
                       ["airfoil-list"] = "", ["airfoil-import"] = " -p", web = " -p" }) do
  ok(read("bin/" .. name):match("^[^\n]*") == "#!/sys/bin/lua" .. m, name .. "'s first line")
end

-- Installed by root for everyone: the user's own files are still the user's.
assert(os.execute(("mkdir '%s/var' && cp -r '%s%s/bin' '%s%s/apps' '%s/var/' && rm -r '%s%s/bin' '%s%s/apps'")
  :format(card, card, HOME, card, HOME, card, card, HOME, card, HOME)))
system = true
o, g = run("airfoil-list", {})
has("airfoil-list from /var/bin", o, g, "e387.*from /home/alice/airfoils")
o, g = run("mailfilter", { "work" })
ok(not g and o:find("this SOS has no sos.mail", 1, true), "mailfilter from /var/bin knows whose it is: " .. o)
wrote, screen = {}, {}
o, g = run("web", { "wrap.html" }, nil, nil, { "tab", "q" })
bad = nil
for _, path in ipairs(wrote) do
  if not path:find("^/home/alice/%.web/%d+%.%l%l%l$") then bad = path end
end
ok(g and #wrote > 0 and not bad, "web from /var/bin keeps its pages in the user's ~/.web: " .. tostring(bad) .. o:sub(-300))

os.execute("rm -rf '" .. card .. "'")
print(("%d passed, %d failed"):format(passed, failed))
os.exit(failed == 0 and 0 or 1)
