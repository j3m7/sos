-- mailfilter: sorts an account's INBOX (or the rules' `folder`) into folders by the rules in ~/mailrules.lua.
--   mailfilter <account> [--apply] [--all]
-- It says what it would move; --apply moves. A message is looked at once, unless --all.
-- The folder and the record of what was looked at both come in rising UID order and are gone
-- through side by side, so a folder of any size fits the memory.
local here = (arg[0] or ""):match("^(.*)/[^/]*$") or "."
package.path = here .. "/?.lua;" .. here .. "/../files/?.lua;" .. package.path
local files = require("fs")
local headers = require("headers")
local rules = require("rules")

local HEADER, PIECE = 16384, 4096       -- as much of a message as is read, and at a time
local BATCH = 500                       -- messages to move before they are moved: what a move() takes
local LIMIT = 240                       -- seconds of looking in a run with --apply: cron ends one at 10 minutes
-- Where it is installed says whose it is, or, from the system's area, their modules' directory on package.path.
local home = here:match("^(/home/[^/]+)/") or package.path:match("(/home/[^/;]+)/lib/%?%.lua")

local account, apply, all
for _, a in ipairs(arg) do
  if a == "--apply" then apply = true
  elseif a == "--all" then all = true
  elseif a:find("^%-") or account then account = nil break
  else account = a end
end
if not account or not account:find("^[a-z0-9-]+$") then
  print("usage: mailfilter <account> [--apply] [--all]")
  return
end
if not home then error("run it as a user: root's scripts have no home", 0) end
if not sos.mail then error("this SOS has no sos.mail", 0) end

local rules_file = home .. "/mailrules.lua"
local mine, unread = files.read(rules_file)
if not mine then error(rules_file .. ": " .. unread, 0) end
mine = assert(load(mine, "@" .. rules_file, "t"))()
mine = type(mine) == "table" and mine[account]
if not mine then error(rules_file .. " has no rules for '" .. account .. "'", 0) end
local wrong = rules.check(mine)
if wrong then error(rules_file .. ": " .. account .. ": " .. wrong, 0) end

local source = mine.folder or "INBOX"

-- The record of an earlier run: "<uidvalidity> <folder>", then the UIDs it left there, rising.
local record = home .. "/.mailfilter-" .. account
local old, old_for                      -- its next UID; what it is a record of
local old_file, bad, number
if not all then old_file, bad, number = io.open(record) end
if bad and number ~= 2 then error(bad, 0) end   -- 2: there is none yet
local old_lines = old_file and old_file:lines()
local function old_next() old = old_lines and math.tointeger(tonumber(old_lines() or "")) end
if old_lines then old_for = old_lines() old_next() end

-- The new record, under a name of this run's own, as two runs may overlap. A stopped run leaves its.
local new = record .. "." .. sos.hash("sha256", sos.random(16)):sub(1, 8)
local lines, made = {}, false
local function save()
  if #lines == 0 then return end
  collectgarbage()                      -- table.concat's buffer grows without collecting first
  assert((made and files.append or files.write)(new, table.concat(lines, "\n") .. "\n"))
  lines, made = {}, true
end
local function remember(uid)
  if not apply then return end
  lines[#lines + 1] = uid
  if #lines == 250 then save() end
end
if apply then
  local ours = record:match("[^/]*$") .. "."
  local stale = files.names(home, function(name) return name:sub(1, #ours) == ours and home .. "/" .. name end)
  for _, path in ipairs(stale or {}) do
    local time = files.time(path)
    if time and (sos.time() or 0) - time > 86400 then os.remove(path) end
  end
end

local moves, order, waiting = {}, {}, 0 -- moves[folder]: its uids to move, and the counts so far
local uidvalidity
local function move_all()
  for _, folder in ipairs(order) do
    local to = moves[folder]
    if apply and #to.uids > 0 and not to.why then
      local r, why = sos.mail.move(account, source, uidvalidity, to.uids, folder)
      if r then
        to.moved, to.gone, to.passed = to.moved + r.moved, to.gone + r.gone, to.passed + r.passed
      else
        to.why = why                    -- its messages aren't remembered: the next run tries again
      end
    end
    to.uids = {}
  end
  waiting = 0
end

-- A message's header, or nil and why; false if it is over HEADER long.
local function header(path)
  local f <close>, why = io.open(path, "rb")
  if not f then return nil, why end
  local parts, last = {}, ""
  for at = 0, HEADER - 1, PIECE do
    local s, bad = f:read(PIECE)
    if bad then return nil, bad end
    s = s or ""
    parts[#parts + 1] = s
    local seam = last:sub(-3) .. s
    if #s < PIECE or seam:find("\n\r?\n") or at == 0 and s:find("^\r?\n") then return table.concat(parts) end
    last = s
  end
  return false
end

local looked, unread, long, big, more = 0, 0, 0, 0, false
local start = sos.uptime()
-- The folder a message with this header goes to, and the line that says so; nil if it stays.
local function judge(text)
  local m = rules.message(text)
  local r, n = rules.find(mine, m)
  if not (r and r.move) then return nil end
  return r.move, ("%s <- %s: %s (rule %d)"):format(r.move, headers.printable(m.from[1] or "?", 60),
    headers.printable(m.subject, 100), n)
end

local function look(uid, path)
  if apply and not all and sos.uptime() - start > LIMIT then more = true return end
  collectgarbage()                      -- the last message's text, before this one's
  local text, why = header(path)
  if text == nil then
    unread = unread + 1
    print(("message %d can't be read: %s"):format(uid, why or "?"))
    return
  end
  looked = looked + 1
  if not text then long = long + 1 return remember(uid) end
  local fits, folder, line = pcall(judge, text)
  text = nil
  collectgarbage()
  if not fits then                      -- one odd header mustn't stop every run; a mistake in the rules must
    if folder ~= "not enough memory" then error(("message %d: %s"):format(uid, folder), 0) end
    big = big + 1                       -- not remembered: the memory may be there next time
    return
  end
  if not folder then return remember(uid) end
  local to = moves[folder]
  if not to then
    to = { uids = {}, all = 0, moved = 0, gone = 0, passed = 0 }
    moves[folder] = to
    order[#order + 1] = folder
  end
  to.all = to.all + 1
  to.uids[#to.uids + 1] = uid
  waiting = waiting + 1
  print(line)
  if waiting == BATCH then move_all() end
end

for msg in sos.mail.messages(account, source) do
  local uid = msg.uid
  if not uidvalidity then
    uidvalidity = msg.uidvalidity
    local this = uidvalidity .. " " .. source
    if old_for ~= this then old = nil end
    lines[1] = this
  end
  while old and old < uid do old_next() end
  if old == uid then remember(uid) else look(uid, msg.path) end
end
move_all()

local failed = false
for _, folder in ipairs(order) do
  local to = moves[folder]
  if not apply then
    print(("%s: %d to move"):format(folder, to.all))
  else
    print(("%s: %d of %d moved%s%s%s"):format(folder, to.moved, to.all,
      to.gone > 0 and (", %d not there any more"):format(to.gone) or "",
      to.passed > 0 and (", %d changed meanwhile"):format(to.passed) or "",
      to.why and "; then: " .. to.why or ""))
    failed = failed or to.why ~= nil
  end
end
if long > 0 then print(("%d left alone: a header over %d KB"):format(long, HEADER // 1024)) end
if big > 0 then print(("%d left alone: not enough memory; the next run tries again"):format(big)) end
print(("%d looked at%s"):format(looked, apply and "; the server follows at the next mail sync"
  or "; nothing moved (--apply moves)"))
if more then print("there are more: run it again") end

if old_file then old_file:close() end   -- an open file isn't replaced
if apply and uidvalidity then
  save()
  assert(os.rename(new, record))
end
if failed or unread > 0 then error("some mail was not sorted: the next run tries it again", 0) end
