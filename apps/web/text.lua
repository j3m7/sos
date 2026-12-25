-- text: columns and character sets for web. Plain Lua.
local text = {}

local find, sub, byte = string.find, string.sub, string.byte

-- Columns a code point takes: 0 for combining marks, 2 for wide (East Asian, emoji), else 1.
-- (tui.lua's table; web doesn't load tui, to stay small on a board without PSRAM.)
local function cpw(cp)
  if cp < 0x300 then return 1 end
  if cp <= 0x36f then return 0 end
  if (cp >= 0x1100 and cp <= 0x115f) or (cp >= 0x2e80 and cp <= 0xa4cf) or
     (cp >= 0xac00 and cp <= 0xd7a3) or (cp >= 0xf900 and cp <= 0xfaff) or
     (cp >= 0xfe30 and cp <= 0xfe4f) or (cp >= 0xff00 and cp <= 0xff60) or
     (cp >= 0xffe0 and cp <= 0xffe6) or (cp >= 0x1f300 and cp <= 0x1f64f) or
     (cp >= 0x1f900 and cp <= 0x1f9ff) or (cp >= 0x20000 and cp <= 0x3fffd) then
    return 2
  end
  return 1
end

-- The character of s at byte i: its last byte and its columns. s is valid UTF-8 (text.utf8),
-- but for a last character that a cut by bytes may have left short.
local function char_at(s, i)
  local c = byte(s, i)
  if c < 0xc0 then return i, 1 end
  if c < 0xe0 then return i + 1, cpw((c & 0x1f) << 6 | ((byte(s, i + 1) or 0) & 0x3f)) end
  if c < 0xf0 then
    return i + 2, cpw((c & 0x0f) << 12 | ((byte(s, i + 1) or 0) & 0x3f) << 6 | ((byte(s, i + 2) or 0) & 0x3f))
  end
  return i + 3, cpw((c & 0x07) << 18 | ((byte(s, i + 1) or 0) & 0x3f) << 12 |
                    ((byte(s, i + 2) or 0) & 0x3f) << 6 | ((byte(s, i + 3) or 0) & 0x3f))
end

function text.ascii(s) return not find(s, "[\128-\255]") end

-- The columns s takes.
function text.width(s)
  if not find(s, "[\128-\255]") then return #s end
  local w, i, n = 0, 1, #s
  while i <= n do
    local j, cw = char_at(s, i)
    w, i = w + cw, j + 1
  end
  return w
end

-- The longest prefix of s within w columns, and its width.
function text.cut(s, w)
  if not find(s, "[\128-\255]") then
    if #s <= w then return s, #s end
    if w <= 0 then return "", 0 end
    return sub(s, 1, w), w
  end
  local used, i, n = 0, 1, #s
  while i <= n do
    local j, cw = char_at(s, i)
    if used + cw > w then break end
    used, i = used + cw, j + 1
  end
  return sub(s, 1, i - 1), used
end

-- The last index up to e at which a character of s ends (s is valid UTF-8).
function text.boundary(s, e)
  local n = #s
  if e >= n then return n end
  while e > 0 do
    local c = byte(s, e + 1)
    if c < 0x80 or c >= 0xc0 then break end
    e = e - 1
  end
  return e
end

-- s cut or padded with `pad` to exactly w columns.
function text.fit(s, w, pad)
  local t, used = text.cut(s, w)
  if used >= w then return t end
  return t .. string.rep(pad or " ", w - used)
end

-- Characters that draw nothing or direct the terminal: soft hyphen, zero-width and bidi marks,
-- the C1 controls and the byte-order mark go; the wide blanks become a space.
function text.plain(s)
  if not find(s, "[\194\226\227\239]") then return s end
  s = s:gsub("\194[\128-\159\173]", "")
  s = s:gsub("\194\160", " ")
  s = s:gsub("\226\128[\139-\143\168-\174]", "")
  s = s:gsub("\226\128[\128-\138\175]", " ")
  s = s:gsub("\226\129[\159\160-\175]", "")
  s = s:gsub("\227\128\128", " ")
  return (s:gsub("\239\187\191", ""))
end

-- --- character sets ------------------------------------------------------------------------------

local CP1252 = require("html").CP1252
local function high(c)                  -- a byte past ASCII read as Windows-1252, as UTF-8
  local b = byte(c)
  return utf8.char(b >= 160 and b or CP1252[b] or 0xfffd)
end

-- What a charset's name means here: "utf-8", "latin" (ISO-8859-1 and Windows-1252, which pages
-- mix up) or nil for one this can't read.
function text.charset(name)
  name = (name or ""):lower():gsub("[%s\"']", "")
  if name == "" or name == "utf-8" or name == "utf8" or name == "us-ascii" or name == "ascii" then
    return "utf-8"
  end
  if name:match("^iso[-_]?8859[-_]?15?$") or name:match("^latin[-_]?[19]$") or
     name == "windows-1252" or name == "cp1252" or name == "l1" then
    return "latin"
  end
  return nil
end

-- A reader of a page's bytes as UTF-8: r(piece) gives the text of what has come that is whole
-- (a character cut by the end of a piece waits for the next), r() the rest. Under "latin" every
-- byte past ASCII is Windows-1252; else valid UTF-8 stays and any other byte is read as
-- Windows-1252.
function text.reader(charset)
  local held = ""
  if charset == "latin" then
    return function(piece) return piece and (piece:gsub("[\128-\255]", high)) or "" end
  end
  return function(piece)
    local s = held .. (piece or "")
    held = ""
    if piece then                       -- a sequence cut at the end waits
      local n = #s
      for back = 1, math.min(3, n) do
        local c = byte(s, n - back + 1)
        if c >= 0xc0 then
          local len = c >= 0xf0 and 4 or c >= 0xe0 and 3 or 2
          if len > back then held, s = sub(s, n - back + 1), sub(s, 1, n - back) end
          break
        elseif c < 0x80 then
          break
        end
      end
    end
    local ok, bad = utf8.len(s)
    if ok then return s end
    local out, i = {}, 1
    while bad do
      out[#out + 1] = sub(s, i, bad - 1)
      out[#out + 1] = high(sub(s, bad, bad))
      i = bad + 1
      ok, bad = utf8.len(s, i)
    end
    out[#out + 1] = sub(s, i)
    return table.concat(out)
  end
end

return text
