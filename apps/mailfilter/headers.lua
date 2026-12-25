-- headers.lua: a message's header fields, for the rules. Everything here is written by strangers:
-- a malformed header gives odd text or nothing, never an error, and takes time by its length only.
local M = {}

local function latin1(s) return (s:gsub("[\128-\255]", function(c) return utf8.char(c:byte()) end)) end
local charsets = {
  ["utf-8"] = function(s) return s end, ["us-ascii"] = function(s) return s end,
  ["iso-8859-1"] = latin1, ["windows-1252"] = latin1,   -- its quotes and dashes aside
}

-- Encoded words (=?UTF-8?B?...?=, RFC 2047) as UTF-8. One in another charset stays as it is.
function M.decode(s)
  s = s:gsub("(=%?[^?%s]+%?[BbQq]%?[^?%s]*%?=)%s+%f[=]", function(w) return w .. "\0" end)
  s = s:gsub("\0(=%?[^?%s]+%?[BbQq]%?[^?%s]*%?=)", "%1"):gsub("\0", " ")
  return (s:gsub("=%?([^?%s]+)%?([BbQq])%?([^?%s]*)%?=", function(cs, enc, text)
    local conv = charsets[cs:lower():gsub("%*.*", "")]
    if not conv then return nil end
    if enc:lower() == "b" then
      text = sos.base64.decode(text)
    else
      text = text:gsub("_", " "):gsub("=(%x%x)", function(h) return string.char(tonumber(h, 16)) end)
    end
    return text and conv(text)
  end))
end

-- Text for the terminal: one line of at most `max` characters, with nothing in it that moves the
-- cursor, starts an escape sequence or turns the writing direction round.
function M.printable(s, max)
  if #s > 4 * max then s = s:sub(1, 4 * max):gsub("[\194-\244][\128-\191]*$", "") end
  if not utf8.len(s) then s = s:gsub("[\128-\255]", "?") end
  s = s:gsub("%c", " "):gsub("\194[\128-\159]", " ")
  s = s:gsub("\226\128[\139-\143\168-\174]", " "):gsub("\226\129[\160-\175]", " ")
  local stop = utf8.offset(s, max + 1)
  return stop and stop <= #s and s:sub(1, stop - 1) .. "..." or s
end

-- Lower case, in Latin, Greek and Cyrillic letters. Other text stays as it is.
local function small(cp)
  if cp >= 0xC0 and cp <= 0xDE and cp ~= 0xD7 then return cp + 32 end
  if cp == 0x178 then return 0xFF end
  if cp >= 0x139 and cp <= 0x148 or cp >= 0x179 and cp <= 0x17E then return cp + cp % 2 end
  if cp >= 0x100 and cp <= 0x177 and cp ~= 0x130 and cp ~= 0x138 then return cp | 1 end
  if cp >= 0x200 and cp <= 0x233 and cp ~= 0x220 and cp ~= 0x221 then return cp | 1 end
  if cp >= 0x1E00 and cp <= 0x1E95 or cp >= 0x1EA0 and cp <= 0x1EFF then return cp | 1 end
  if cp >= 0x391 and cp <= 0x3AB then return cp + 32 end
  if cp == 0x386 then return 0x3AC end
  if cp >= 0x388 and cp <= 0x38A then return cp + 37 end
  if cp == 0x38C then return 0x3CC end
  if cp == 0x38E or cp == 0x38F then return cp + 63 end
  if cp >= 0x400 and cp <= 0x40F then return cp + 80 end
  if cp >= 0x410 and cp <= 0x42F then return cp + 32 end
  return cp
end
function M.lower(s)
  s = s:lower()
  if not s:find("[\195-\225]") or not utf8.len(s) then return s end
  local function one(c) return utf8.char(small(utf8.codepoint(c))) end
  return (s:gsub("[\195-\209][\128-\191]", one):gsub("\225[\184-\187][\128-\191]", one))
end

-- The fields of a header, whose lines end in "\n" or "\r\n": lower-case name -> list of values,
-- unfolded, as sent. It ends at the first empty line or with the text.
function M.parse(text)
  local h, name, parts = {}, nil, nil
  local function done()
    if not name then return end
    h[name] = h[name] or {}
    table.insert(h[name], #parts == 1 and parts[1] or table.concat(parts, " "))
    name = nil
  end
  for raw in text:gmatch("([^\n]*)\n?") do
    local line = raw:sub(-1) == "\r" and raw:sub(1, -2) or raw
    if line == "" then break end
    if line:find("^[ \t]") then
      if name then parts[#parts + 1] = line:match("^[ \t]+(.*)$") end
    else
      done()
      local value
      name, value = line:match("^([^%s:]+)[ \t]*:[ \t]*(.*)$")
      if name then name, parts = name:lower(), { value } end
    end
  end
  done()
  return h
end

-- An address header without its quoted names and (comments).
local function bare(value)
  local out, depth, quoted, i = {}, 0, false, 1
  while true do
    local j = value:find('[\\"()]', i)
    if depth == 0 and not quoted then out[#out + 1] = value:sub(i, (j or #value + 1) - 1) end
    if not j then return table.concat(out, " ") end
    local c = value:sub(j, j)
    i = j + 1
    if c == "\\" then i = i + 1
    elseif c == '"' then if depth == 0 then quoted = not quoted end
    elseif not quoted then depth = math.max(0, depth + (c == "(" and 1 or -1)) end
  end
end

-- The addresses in a From, To or Cc value, in lower case. Taken before decoding and without the
-- names, so that a sender named "boss@work.example" isn't taken for that address.
function M.addresses(value, into)
  into = into or {}
  for item in bare(value):gmatch("[^,;]+") do
    local open = item:find("<", 1, true)
    local shut = open and item:find(">", open, true)
    local text = not open and item or shut and item:sub(open + 1, shut - 1) or ""
    for word in text:gmatch("%S+") do
      local a = word:match("^.*:(.*)$") or word   -- "Team:ana@x.org": a group's name
      if a:find("^[^@<>]+@[^@<>]+$") then into[#into + 1] = a:lower() break end
    end
  end
  return into
end

return M
