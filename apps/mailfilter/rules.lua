-- rules.lua: which rule a message meets. The rules' form is in mailfilter/README.md.
local headers = require("headers")
local M = {}

local fields = { from = true, to = true, subject = true, list = true, header = true, match = true,
                 move = true, keep = true }

local function each(v) return type(v) == "table" and v or { v } end

-- What is wrong with an account's rules, or nil.
function M.check(rules)
  if type(rules) ~= "table" or #rules == 0 then return "no rules" end
  if rules.folder ~= nil and (type(rules.folder) ~= "string" or rules.folder == "") then
    return "folder names the folder to sort"
  end
  local n = 0
  for k in pairs(rules) do
    if type(k) == "number" then n = n + 1
    elseif k ~= "folder" then return "unknown field '" .. tostring(k) .. "' beside the rules" end
  end
  if n ~= #rules or not rules[n] or not rules[1] then return "a rule is nil: a name with no value?" end
  for i, r in ipairs(rules) do
    local function bad(why) return ("rule %d: %s"):format(i, why) end
    if type(r) ~= "table" then return bad("not a table") end
    local tests = 0
    for k, v in pairs(r) do
      if not fields[k] then return bad("unknown field '" .. tostring(k) .. "'") end
      if k == "match" then
        if type(v) ~= "function" then return bad("match is a function") end
      elseif k == "header" then
        if type(v) ~= "table" or type(v[1]) ~= "string" or type(v[2]) ~= "string" then
          return bad('header is {"Name", "text"}')
        end
      elseif k == "move" then
        if type(v) ~= "string" or v == "" then return bad("move names a folder") end
      elseif k ~= "keep" then
        if #each(v) == 0 then return bad(k .. " is empty") end
        for _, s in ipairs(each(v)) do
          if type(s) ~= "string" or s == "" then return bad(k .. " is text or a list of texts") end
        end
      end
      if k ~= "move" and k ~= "keep" then tests = tests + 1 end
    end
    if tests == 0 then return bad("it tests nothing, so it would take every message") end
    if (r.move ~= nil) == (r.keep == true) then return bad("needs either move or keep = true") end
  end
end

-- "ana@x.org": that address; "x.org" or "@x.org": the domain ("x.org" also those under it).
local function address_is(a, want)
  want = want:lower()
  if want:sub(1, 1) == "@" then return a:sub(-#want) == want end
  if want:find("@", 1, true) then return a == want end
  local domain = a:match("@([^@]*)$")
  return domain == want or domain:sub(-#want - 1) == "." .. want
end

local function holds(text, want)
  return headers.lower(headers.decode(text)):find(headers.lower(want), 1, true) ~= nil
end

local function any(values, wants, test)
  for _, v in ipairs(values) do
    for _, w in ipairs(each(wants)) do if test(v, w) then return true end end
  end
  return false
end

-- What the rules see of a message, from its header.
function M.message(text)
  local h = headers.parse(text)
  local m = { headers = h, from = {}, to = {} }
  for _, v in ipairs(h.from or {}) do headers.addresses(v, m.from) end
  for _, name in ipairs({ "to", "cc" }) do
    for _, v in ipairs(h[name] or {}) do headers.addresses(v, m.to) end
  end
  m.subject = headers.decode(h.subject and h.subject[1] or "")
  m.list = h["list-id"] and h["list-id"][1] or ""
  return m
end

-- The first rule whose every test holds, and its number; nil if none.
function M.find(rules, m)
  for i, r in ipairs(rules) do
    if (not r.from or any(m.from, r.from, address_is))
      and (not r.to or any(m.to, r.to, address_is))
      and (not r.subject or any(m.headers.subject or {}, r.subject, holds))
      and (not r.list or any({ m.list }, r.list, holds))
      and (not r.header or any(m.headers[r.header[1]:lower()] or {}, r.header[2], holds))
      and (not r.match or r.match(m)) then
      return r, i
    end
  end
end

return M
