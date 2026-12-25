-- tui_ansi: sos.screen's calls on a workstation, over ANSI sequences and a raw terminal (stty),
-- so a tui program runs under plain Lua as it does on SOS. Keys come from standard input, read
-- a tenth of a second at a time (stty's time 1), which is also how often the size is looked at.
local M = {}

local Screen = {}
Screen.__index = Screen

local function sh(cmd)
  local p = io.popen(cmd .. " 2>/dev/null")
  if not p then return nil end
  local out = p:read("a")
  p:close()
  return out
end

local function term_size()
  local r, c = (sh("stty size < /dev/tty") or ""):match("(%d+)%s+(%d+)")
  r, c = tonumber(r), tonumber(c)
  if not r or r == 0 then return 24, 80 end
  return math.min(r, 200), math.min(c, 400)
end

local SGR = {bold = "1", dim = "2", underline = "4", reverse = "7"}
local COLOURS = {black = 0, red = 1, green = 2, yellow = 3, blue = 4, magenta = 5, cyan = 6,
                 white = 7}

-- An attribute string as an SGR sequence, checked as sos.screen checks it.
local function sgr(attr)
  local parts = {"0"}
  for w in attr:gmatch("%S+") do
    if SGR[w] then parts[#parts + 1] = SGR[w]
    elseif COLOURS[w] then parts[#parts + 1] = "3" .. COLOURS[w]
    elseif w:match("^on_") and COLOURS[w:sub(4)] then parts[#parts + 1] = "4" .. COLOURS[w:sub(4)]
    else error("unknown attribute '" .. w .. "'", 3) end
  end
  return "\27[" .. table.concat(parts, ";") .. "m"
end

-- Text as the terminal may show it: controls and DEL as '?', as SOS's screen does.
local function safe(s)
  return (s:gsub("[%z\1-\31\127]", "?"))
end

function M.open()
  if M.current then return nil, "a screen is already open" end
  local saved = sh("stty -g < /dev/tty")
  if not saved or saved == "" then return nil, "no terminal" end
  saved = saved:gsub("%s+$", "")
  os.execute("stty raw -echo min 0 time 1 < /dev/tty")
  local s = setmetatable({saved = saved, rows_text = {}, open = true, pending = {}}, Screen)
  s.rows, s.cols = term_size()
  s.out = io.stdout
  s.out:write("\27[?1049h\27[?7l\27[?25l\27[2J")
  s.out:flush()
  M.current = s
  return s
end

function Screen:check()
  if not self.open then error("the screen is closed", 3) end
end

function Screen:size()
  self:check()
  return self.rows, self.cols
end

function Screen:row(r, spans)
  self:check()
  assert(math.type(r) == "integer" and r >= 1, "rows count from 1")
  if r > self.rows then return end
  local parts, cur = {}, ""
  if type(spans) ~= "table" then spans = {tostring(spans)} end
  for i, item in ipairs(spans) do
    local text, attr
    if type(item) == "table" then text, attr = tostring(item[1]), item[2] or ""
    elseif type(item) == "string" or type(item) == "number" then text, attr = tostring(item), ""
    else error(("row %d, item %d: a string or {text, attributes}"):format(r, i), 2) end
    if text ~= "" and attr ~= cur then
      parts[#parts + 1] = attr == "" and "\27[0m" or sgr(attr)
      cur = attr
    end
    parts[#parts + 1] = safe(text)
  end
  if cur ~= "" then parts[#parts + 1] = "\27[0m" end
  self.pending[r] = table.concat(parts)
end

function Screen:cursor(r, c)
  self:check()
  self.cur = r and {r, c} or nil
end

function Screen:flush()
  self:check()
  local o = {"\27[?25l"}
  for r, text in pairs(self.pending) do
    if self.rows_text[r] ~= text then
      o[#o + 1] = ("\27[%d;1H\27[K%s"):format(r, text)
      self.rows_text[r] = text
    end
  end
  self.pending = {}
  if self.cur then o[#o + 1] = ("\27[%d;%dH\27[?25h"):format(self.cur[1], self.cur[2]) end
  self.out:write(table.concat(o))
  self.out:flush()
  return true
end

-- One byte from the terminal, waiting up to a tenth of a second.
local function byte()
  return io.stdin:read(1)
end

local CSI = {A = "up", B = "down", C = "right", D = "left", H = "home", F = "end"}
local TILDE = {["1"] = "home", ["2"] = "insert", ["3"] = "delete", ["4"] = "end", ["5"] = "pgup",
               ["6"] = "pgdn", ["7"] = "home", ["8"] = "end"}

local function decode_escape()
  local b = byte()
  if not b then return "esc" end
  if b == "O" then
    local f = byte()
    return CSI[f] or nil
  end
  if b ~= "[" then return nil end      -- Alt+key: dropped, as SOS drops it
  local params, f = "", nil
  while true do
    f = byte()
    if not f then return nil end
    if f:match("[%d;]") then params = params .. f else break end
  end
  local base, mod = params:match("^(%d*);?(%d*)$")
  local name
  if f == "~" then name = TILDE[base] else name = CSI[f] end
  if not name then return nil end
  mod = tonumber(mod)
  if mod == 5 then
    if name == "left" or name == "right" or name == "home" or name == "end" then
      name = "C-" .. name
    end
  elseif mod == 2 then
    name = "S-" .. name
  elseif mod == 6 then
    name = "S-C-" .. name
  end
  return name
end

local function name_of(b)
  local c = b:byte()
  if c == 13 or c == 10 then return "enter" end
  if c == 9 then return "tab" end
  if c == 127 or c == 8 then return "backspace" end
  if c == 27 then return decode_escape() end
  if c == 3 then return "C-c" end
  if c >= 1 and c <= 26 then return "C-" .. string.char(96 + c) end
  if c < 32 then return nil end
  if c < 0x80 then return b end
  local len = c >= 0xf0 and 4 or c >= 0xe0 and 3 or c >= 0xc0 and 2 or 0
  if len == 0 then return nil end
  local s = b
  for _ = 2, len do
    local n = byte()
    if not n then return nil end
    s = s .. n
  end
  return utf8.len(s) == 1 and s or nil
end

-- The next key's name, or nil after `timeout` seconds; "resize" when the size changed.
-- Ctrl-C closes the screen and raises "interrupted", as it stops a script on SOS.
function Screen:key(timeout)
  self:check()
  self:flush()
  local start = os.time()
  local waited = 0
  while true do
    local b = byte()
    if b then
      local k = name_of(b)
      if k == "C-c" then
        self:close()
        error("interrupted", 0)
      end
      if k then return k end
    else
      waited = waited + 0.1
      local r, c = term_size()
      if r ~= self.rows or c ~= self.cols then
        self.rows, self.cols = r, c
        self.rows_text = {}
        self.out:write("\27[2J")
        return "resize"
      end
      if timeout and (waited >= timeout or os.time() - start > timeout + 1) then return nil end
    end
  end
end

function Screen:close()
  if not self.open then return end
  self.open = false
  M.current = nil
  self.out:write("\27[0m\27[?25h\27[?7h\27[?1049l")
  self.out:flush()
  os.execute("stty " .. self.saved .. " < /dev/tty")
end

Screen.__close = Screen.close
Screen.__gc = Screen.close

return M
