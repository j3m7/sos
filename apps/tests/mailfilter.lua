-- mailfilter's tests under plain Lua 5.5, from the repository's top directory:
--   lua tests/mailfilter.lua
-- A stand-in for SOS: files in a table under io, os and lfs, and sos.mail over them.
package.path = "mailfilter/?.lua;files/?.lua;" .. package.path
local passed, failed = 0, 0
local function ok(cond, what)
  if cond then passed = passed + 1 else failed = failed + 1 print("FAIL  " .. what) end
end

local function unbase64(s)
  local abc = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"
  local out, acc, bits = {}, 0, 0
  for c in s:gsub("=+$", ""):gmatch(".") do
    local v = abc:find(c, 1, true)
    if not v then return nil, "not base64" end
    acc, bits = (acc << 6 | v - 1) & 0xffffff, bits + 6
    if bits >= 8 then bits = bits - 8 out[#out + 1] = string.char(acc >> bits & 255) end
  end
  return table.concat(out)
end

sos = { base64 = { decode = unbase64 } }
local headers = require("headers")
local rules = require("rules")

-- headers
ok(headers.decode("=?UTF-8?B?SGVsbG8=?= =?utf-8?q?_w=C3=B6rld?= x") == "Hello wörld x", "encoded words")
ok(headers.decode("=?iso-8859-1?Q?caf=E9?=") == "café", "latin-1")
ok(headers.decode("=?koi8-r?B?SGVsbG8=?=") == "=?koi8-r?B?SGVsbG8=?=", "an unknown charset stays")
ok(headers.decode("=?utf-8?B?!!?=") == "=?utf-8?B?!!?=", "bad base64 stays")
ok(headers.decode("a = b == c") == "a = b == c", "plain text stays")
local h = headers.parse("Subject: one\r\n two\r\nX: 1\r\nX: 2\r\n\r\nX: body\r\n")
ok(h.subject[1] == "one two" and #h.x == 2, "folding, repeats, the header's end")
ok(headers.parse("A: 1\nB: 2").b[1] == "2", "a header without a body")
ok(headers.parse(" stray\nno field\n x\nA:1\n\t2\n").a[1] == "1 2", "odd lines")
ok(next(headers.parse("\r\nA: 1\r\n")) == nil, "an empty header")
local a = headers.addresses('"boss@work.example, x" <Eve@Bad.example>, bo@x.org (Bo)')
ok(#a == 2 and a[1] == "eve@bad.example" and a[2] == "bo@x.org", "addresses, not names")

a = headers.addresses([[(Boss <boss@work.example>) eve@bad.example, "a \" <x@y.z>" <b@y.org>, Team: c@y.org;, <a@a@a>, <d@y.org]])
ok(table.concat(a, " ") == "eve@bad.example b@y.org c@y.org", "comments, escapes, a group, malformed ones: " .. table.concat(a, " "))
local t0 = os.clock()
for _, v in ipairs({ ("a"):rep(16000), "<" .. ("a@"):rep(8000), ("<"):rep(16000), ("("):rep(16000), (" "):rep(16000) .. "x", ("=?"):rep(8000) }) do
  headers.addresses(v) headers.decode(v)
end
ok(os.clock() - t0 < 0.5, "hostile headers take no time")
ok(headers.printable("a\27[2Jb\nc\u{9b}2J\u{202e}d\0", 99) == "a [2Jb c 2J d ", "nothing for the terminal to act on")
ok(headers.printable("\x9b2J", 99) == "?2J" and headers.printable("äöü", 2) == "äö..." and headers.printable("äö", 2) == "äö", "no UTF-8; a long one")
ok(headers.lower("ÜBUNG ŁÓDŹ ΆΘΉΝΑ МОСКВА Ё Ÿ ×") == "übung łódź άθήνα москва ё ÿ ×", "lower case: " .. headers.lower("ÜBUNG ŁÓDŹ ΆΘΉΝΑ МОСКВА Ё Ÿ ×"))

ok(headers.lower("ȘȚ ĐẶNG") == "șț đặng", "Romanian, Vietnamese")
ok(headers.printable(("ä"):rep(9000), 100) == ("ä"):rep(100) .. "...", "a very long subject")

-- rules
local function msg(s) return rules.message(s .. "\n\n") end
local m = msg("From: GitHub <no@mail.github.com>\nTo: me@x.org\nCc: a@y.org\nSubject: =?utf-8?q?Your_INVOICE?=\nList-Id: <sos-dev.x.org>")
local function hit(r) r.move = r.move or "F" assert(not rules.check({ r })) return rules.find({ r }, m) ~= nil end
ok(hit { from = "github.com" }, "a domain and those under it")
ok(not hit { from = "@github.com" } and hit { from = "@mail.github.com" }, "@: that domain alone")
ok(not hit { from = "hub.com" }, "not the end of another domain")
ok(hit { to = { "nobody@z", "a@y.org" } }, "To and Cc, any of a list")
ok(hit { subject = "invoice" } and hit { list = "sos-dev" }, "subject, list")
ok(not hit { from = "github.com", subject = "other" }, "every test must hold")
ok(hit { header = { "list-ID", "SOS" } } and not hit { header = { "x-none", "a" } }, "any header")
m.headers["x-note"] = { "=?utf-8?q?R=C3=89SUM=C3=89?=" }
ok(hit { header = { "X-Note", "résumé" } }, "an encoded header field")
ok(hit { match = function(x) return x.to[1] == "me@x.org" end }, "a function")
ok(rules.check({ { move = "F" } }):find("tests nothing"), "a rule for everything is refused")
ok(rules.check({ { form = "x", move = "F" } }):find("unknown field 'form'"), "a mistyped field is refused")
ok(rules.check({ { from = "x" } }) and rules.check({ { from = "x", move = "F", keep = true } }), "move or keep")
ok(rules.check({ { from = "x", move = "F" }, nil, { from = "y", move = "F" } }):find("nil"), "a hole in the rules")
ok(rules.check({ Folder = "L", { from = "x", move = "F" } }):find("unknown field 'Folder'"), "a mistyped folder")
ok(not rules.check(dofile("mailfilter/example.lua").work), "the example's rules are valid")

-- the program
local HOME, RECORD = "/home/ana", "/home/ana/.mailfilter-work"
local RULES = [[return { work = {
  { from = "keep@x.org", keep = true },
  { from = "x.org", move = "X" }, { subject = "bulk", move = "Bulk" } } }]]
local files, box, uv, server, answers, reads, calls, slow, up   -- box[uid]: a message; answers[folder]: a refusal or counts
local function reset(mail)
  files, box, uv = { [HOME .. "/mailrules.lua"] = RULES }, {}, 7
  server, answers, slow = {}, {}, 0
  for i, m in ipairs(mail) do box[i] = m .. "\n\nbody" end
end
local stuck                             -- the record can't be opened
local full                              -- the card is full: a write fails when the file is closed
local open_files
local function fake_open(p, mode)
  local uid, w = p:match("^box/(%d+)$"), mode and mode:find("[wa]")
  if p == RECORD and stuck then return nil, p .. ": card error", 5 end
  if not uid and not files[p] and not w then return nil, p .. ": no such file", 2 end
  if uid then reads = reads + 1 up = up + slow end
  local text, at, held = uid and box[tonumber(uid)] or files[p] or "", 0, {}
  if mode and mode:find("w") then text = "" files[p] = "" end
  local f = setmetatable({}, { __close = function(f) f:close() end })
  open_files[p] = (open_files[p] or 0) + 1
  function f:read(n)
    if text == "bad" then return nil, "card error", 5 end
    if n == "a" then n = #text elseif at >= #text then return nil end
    at = at + n
    return text:sub(at - n + 1, at)
  end
  function f:lines() return text:gmatch("[^\n]+") end
  function f:write(s) held[#held + 1] = s return f end
  function f:close()
    open_files[p] = open_files[p] - 1
    if w and full then return nil, p .. ": no space on the card", 28 end
    if w then files[p] = text .. table.concat(held) end
    return true
  end
  return f
end
local function run(...)
  reads, calls = 0, 0
  local clock = 1e9
  up, open_files = 0, {}
  sos = {
    base64 = { decode = unbase64 }, random = function(n) return ("r"):rep(n) end,
    hash = function() return ("abcdef0123"):rep(6) end, time = function() return clock end, uptime = function() return up end,
    mail = {
      messages = function(account, folder)
        assert(account == "work" and (folder == "INBOX" or folder == "Lists"))
        local uids, i = {}, 0
        for u in pairs(box) do uids[#uids + 1] = u end
        table.sort(uids)
        return function()
          i = i + 1
          if uids[i] then return { uid = uids[i], uidvalidity = uv, path = "box/" .. uids[i] } end
        end
      end,
      move = function(account, _, u, uids, to)
        calls = calls + 1
        assert(account == "work" and u == uv and #uids >= 1 and #uids <= 500, "a move SOS refuses")
        if type(answers[to]) == "string" then return nil, answers[to] end
        if answers[to] then return answers[to] end
        for _, x in ipairs(uids) do assert(box[x]) box[x] = nil server[#server + 1] = to .. x end
        return { moved = #uids, gone = 0, passed = 0 }
      end,
    },
  }
  package.loaded.fs = nil
  package.loaded.lfs = {
    dir = function(d)
      local names = { "..", "." }
      for p in pairs(files) do
        if p:sub(1, #d + 1) == d .. "/" then names[#names + 1] = p:sub(#d + 2) end
      end
      return function() return table.remove(names) end
    end,
    attributes = function(p, what)
      if p == HOME then return what == "mode" and "directory" or clock end
      if not files[p] then return nil, "no such file", 2 end
      return what == "mode" and "file" or files[p]:find("^stale") and 0 or clock
    end,
  }
  local io0, os0 = io, os
  io = { open = fake_open }
  os = {
    remove = function(p) assert(files[p]) files[p] = nil return true end,
    rename = function(x, y)
      assert(files[x])
      if (open_files[x] or 0) > 0 or (open_files[y] or 0) > 0 then return nil, "in use", 16 end
      files[x], files[y] = nil, files[x]
      return true
    end,
  }
  local out, print0, arg0 = {}, print, arg
  print = function(s) out[#out + 1] = s end
  arg = { [0] = HOME .. "/apps/mailfilter/mailfilter.lua", ... }
  local good, err = pcall(assert(loadfile("mailfilter/mailfilter.lua")))
  print, arg, io, os = print0, arg0, io0, os0
  for p, n in pairs(open_files) do      -- the record, when a run stops on the way, is SOS's to close
    if n > 0 and (good or p ~= RECORD) then ok(false, p .. " is left open") end
  end
  return table.concat(out, "\n") .. (good and "" or "\nERROR " .. tostring(err)), good
end
local mail = { "From: a@x.org\nSubject: hi", "From: keep@x.org\nSubject: bulk", "From: b@y.org\nSubject: Bulk offer",
               "From: c@y.org\nSubject: lunch" }

reset(mail)
local o = run("work")
ok(o:find("X <%- a@x.org: hi %(rule 2%)") and o:find("X: 1 to move") and o:find("4 looked at; nothing moved"), "a preview: " .. o)
ok(calls == 0 and not files[RECORD], "a preview moves nothing and remembers nothing")
o = run("work", "--apply")
table.sort(server)
ok(table.concat(server, " ") == "Bulk3 X1" and o:find("X: 1 of 1 moved\n"), "moved: " .. o)
ok(files[RECORD] == "7 INBOX\n2\n4\n", "the record: " .. tostring(files[RECORD]))
box[3], box[9] = "From: late@y.org\n\n", "From: d@x.org\n\n"
o = run("work", "--apply")
ok(reads == 2 and o:find("X: 1 of 1 moved") and files[RECORD] == "7 INBOX\n2\n3\n4\n", "only what is new is read, an older UID that came late too")
run("work", "--all", "--apply")
ok(reads == 3 and files[RECORD] == "7 INBOX\n2\n3\n4\n", "--all looks at everything")
uv = 8
run("work", "--apply")
ok(reads == 3 and files[RECORD]:find("^8 INBOX\n"), "a folder the server reset is looked at again")
files[HOME .. "/mailrules.lua"] = [[return { work = { folder = "Lists", { from = "x.org", move = "X" } } }]]
run("work", "--apply")
ok(reads == 3 and files[RECORD]:find("^8 Lists\n"), "another folder: not the INBOX's record")

reset(mail)
answers.X = "no such folder"
local _, good
o, good = run("work", "--apply")
ok(not good and o:find("X: 0 of 1 moved; then: no such folder") and files[RECORD] == "7 INBOX\n2\n4\n", "a failed move isn't remembered: " .. o)
answers.X = { moved = 0, gone = 1, passed = 2 }
o = run("work", "--apply")
ok(o:find("X: 0 of 1 moved, 1 not there any more, 2 changed meanwhile"), "SOS's own counts are shown: " .. o)
reset(mail)
files[RECORD] = "7 INBOX\n1\n"
full = true
o, good = run("work", "--apply")
ok(not good and o:find("no space on the card") and files[RECORD] == "7 INBOX\n1\n", "a full card is said, and the old record stays: " .. o)
full = false
stuck = true
o, good = run("work", "--apply")
stuck = false
ok(not good and o:find("card error") and reads == 0 and files[RECORD] == "7 INBOX\n1\n", "a record that can't be read is no missing one: " .. o)
reset(mail)
box[4] = "bad"
o, good = run("work", "--apply")
ok(not good and o:find("message 4 can't be read: card error") and files[RECORD] == "7 INBOX\n2\n", "an unreadable message is said and tried again")

reset({ "Pad: " .. ("x"):rep(20000) .. "\nFrom: a@x.org", "From: a@x.org\nSubject: \27[2J\nX: 1" })
o = run("work", "--apply")
ok(o:find("X: 1 of 1 moved") and o:find("1 left alone: a header over 16 KB") and box[1], "a header cut off isn't judged")
ok(not o:find("\27"), "no escape sequence reaches the terminal")

reset({})
for i = 1, 1203 do box[i] = (i % 2 == 0 and "From: a@x.org" or "From: a@z.org") .. "\n\n" end
files[RECORD .. ".0000"], files[RECORD .. ".1111"] = "stale", "another run's"
slow = 0.25
o = run("work", "--apply")
ok(reads == 961 and o:find("X: 480 of 480 moved") and o:find("run it again"), "a run stops looking after 240 seconds: " .. reads)
ok(not files[RECORD .. ".0000"] and files[RECORD .. ".1111"], "a stopped run's old file goes, another run's stays")
o = run("work", "--apply")
local _, kept = files[RECORD]:gsub("\n", "")
ok(reads == 242 and kept == 603 and not o:find("run it again"), "the next one does the rest and forgets nothing")

reset(mail)
files[HOME .. "/mailrules.lua"] = [[local n = 0
  return { work = { { match = function() n = n + 1 if n == 2 then error("not enough memory", 0) end return true end, move = "X" } } }]]
o = run("work", "--apply")
ok(o:find("X: 3 of 3 moved") and o:find("1 left alone") and box[2] and files[RECORD] == "7 INBOX\n", "a message too big for the memory stops nothing: " .. o)
files[HOME .. "/mailrules.lua"] = [[return { work = { { match = function(m) return m.none.x end, move = "X" } } }]]
o, good = run("work", "--apply", "--all")
ok(not good and o:find("ERROR message 2: .*none") and calls == 0, "a mistake in a rule's function is said")
reset({})
for i = 1, 700 do box[i] = "From: a@x.org\n\n" end
answers.X = "no such folder"
run("work", "--apply")
ok(calls == 1, "a folder that refused isn't asked again")
for n = 4096, 4108 do                   -- the header's end on every side of a seam between two pieces
  reset({ "Pad: " .. ("x"):rep(n - 28) .. "\r\nFrom: a@x.org\r\n\r\nFrom: b@z.org\r\n" .. ("y\n"):rep(9000) })
  if not run("work"):find("X <%- a@x.org") then ok(false, "a seam at " .. n) end
end
reset({})
for i = 1, 1203 do box[i] = "From: a@x.org\n\n" end
o = run("work", "--all", "--apply")
ok(reads == 1203 and calls == 3 and #server == 1203 and o:find("X: 1203 of 1203 moved"), "--all: moves of at most 500")
o = run("work", "--apply")
ok(not files[RECORD .. ".abcdef01"], "an empty folder")

o = run("other")
ok(o:find("ERROR"), "an account without rules")
files[HOME .. "/mailrules.lua"] = [[return { work = { folder = "", { from = "x.org", move = "X" } } }]]
ok(run("work"):find("folder names the folder"), "a folder with no name")
files[HOME .. "/mailrules.lua"] = nil
o = run("work")
ok(o:find("ERROR " .. HOME .. "/mailrules.lua: no such file", 1, true), "no rules: the file is named: " .. o)
ok(run("../x"):find("usage") and run():find("usage"), "usage")

print(("%d passed, %d failed"):format(passed, failed))
os.exit(failed == 0)
