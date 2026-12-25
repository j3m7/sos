-- tui: full-screen widgets for Lua scripts, over sos.screen (SOS) or tui_ansi (a workstation).
-- Only sos.screen and plain Lua: the module moves into SOS as a copy when an SOS tool needs it.
-- See tui/README.md for the calls.
local tui = {}

-- --- text ----------------------------------------------------------------------------------------

-- Columns a code point takes: 0 for combining marks, 2 for wide (East Asian, emoji), else 1.
local function cpw(cp)
  if cp >= 0x300 and cp <= 0x36f then return 0 end
  if (cp >= 0x1100 and cp <= 0x115f) or (cp >= 0x2e80 and cp <= 0xa4cf) or
     (cp >= 0xac00 and cp <= 0xd7a3) or (cp >= 0xf900 and cp <= 0xfaff) or
     (cp >= 0xfe30 and cp <= 0xfe4f) or (cp >= 0xff00 and cp <= 0xff60) or
     (cp >= 0xffe0 and cp <= 0xffe6) or (cp >= 0x1f300 and cp <= 0x1f64f) or
     (cp >= 0x1f900 and cp <= 0x1f9ff) or (cp >= 0x20000 and cp <= 0x3fffd) then
    return 2
  end
  return 1
end
tui.cpwidth = cpw

-- Each character of s as (byte start, byte end, columns); invalid UTF-8 counts a byte as 1.
-- Decoded by hand: a pcall per character costs more than all the rest on the board.
local function char_at(s, i, n)
  local c = s:byte(i)
  if c < 0xc0 then return i, 1 end
  local len = c >= 0xf0 and 4 or c >= 0xe0 and 3 or 2
  if i + len - 1 > n then return i, 1 end
  local cp = c & (len == 2 and 0x1f or len == 3 and 0x0f or 0x07)
  for k = i + 1, i + len - 1 do
    local b = s:byte(k)
    if b < 0x80 or b > 0xbf then return i, 1 end
    cp = cp << 6 | (b & 0x3f)
  end
  return i + len - 1, cpw(cp)
end
local function chars(s)
  local i, n = 1, #s
  return function()
    if i > n then return nil end
    local a = i
    local j, w = char_at(s, i, n)
    i = j + 1
    return a, j, w
  end
end
tui.chars = chars

-- Text with no byte past 0x7f takes a column a byte: the common case, done without decoding.
local function ascii(s) return not s:find("[\128-\255]") end

-- Widths of text past ASCII, kept: a frame draws the same lines and bars again and again.
local wcache, wcount = {}, 0

function tui.width(s)
  if ascii(s) then return #s end
  local w = wcache[s]
  if w then return w end
  w = 0
  for _, _, cw in chars(s) do w = w + cw end
  if wcount >= 256 then wcache, wcount = {}, 0 end
  wcache[s], wcount = w, wcount + 1
  return w
end

-- The longest prefix of s within w columns, and its width.
function tui.cut(s, w)
  if ascii(s) then
    if #s <= w then return s, #s end
    if w <= 0 then return "", 0 end
    return s:sub(1, w), w
  end
  local sw = tui.width(s)
  if sw <= w then return s, sw end
  local used, last = 0, 0
  for _, j, cw in chars(s) do
    if used + cw > w then break end
    used, last = used + cw, j
  end
  return s:sub(1, last), used
end

-- s without its first n columns (a wide character cut in two becomes a space).
function tui.drop(s, n)
  if n <= 0 then return s end
  if ascii(s) then return s:sub(n + 1) end
  local used = 0
  for a, j, cw in chars(s) do
    if used >= n then return s:sub(a) end
    used = used + cw
    if used > n then return string.rep(" ", used - n) .. s:sub(j + 1) end
  end
  return ""
end

-- s cut or padded to exactly w columns: align "l" (default), "r" or "c".
function tui.fit(s, w, align)
  s = tostring(s)
  local t, used = tui.cut(s, w)
  local pad = w - used
  if pad <= 0 then return t end
  if align == "r" then return string.rep(" ", pad) .. t end
  if align == "c" then
    local l = pad // 2
    return string.rep(" ", l) .. t .. string.rep(" ", pad - l)
  end
  return t .. string.rep(" ", pad)
end

-- --- the screen ----------------------------------------------------------------------------------

-- The screen: sos.screen on SOS, tui_ansi elsewhere (its directory on package.path).
function tui.open()
  if rawget(_G, "sos") and sos.screen then return sos.screen.open() end
  return require("tui_ansi").open()
end

-- Run fn(scr) with the screen open, and close it however fn ends (an error is raised again
-- once the terminal is the shell's).
function tui.run(fn)
  local scr, why = tui.open()
  if not scr then return nil, why end
  local ok, a, b = pcall(fn, scr)
  scr:close()
  if not ok then error(a, 0) end
  return a, b
end

-- --- the canvas: rows composed from pieces at columns, sent when they change ----------------------

local Canvas = {}
Canvas.__index = Canvas

function tui.canvas(scr)
  local c = setmetatable({scr = scr, sent = {}}, Canvas)
  c.rows, c.cols = scr:size()
  c:begin()
  return c
end

-- A new frame: every row empty, the cursor hidden. A row's pieces are kept flat (column, text,
-- attributes or "", three entries a piece) in a table reused from frame to frame: allocating is
-- what costs most on the board.
function Canvas:begin()
  self.seg = self.seg or {}
  self.n = {}
  self.cur = nil
end

-- The terminal changed size: everything is drawn again.
function Canvas:resize()
  self.rows, self.cols = self.scr:size()
  self.sent = {}
end

-- Text at row r, column col (from 1), with attributes (sos.screen's words) or none.
function Canvas:put(r, col, text, attr)
  if r < 1 or r > self.rows or col > self.cols or text == "" then return end
  if col < 1 then
    text = tui.drop(text, 1 - col)
    col = 1
  end
  local row = self.seg[r]
  if not row then row = {} self.seg[r] = row end
  local n = self.n[r] or 0
  row[n + 1], row[n + 2], row[n + 3] = col, text, attr or ""
  self.n[r] = n + 3
end

-- w columns of spaces with attributes (a bar, a selection).
function Canvas:fill(r, col, w, attr, ch)
  if w > 0 then self:put(r, col, string.rep(ch or " ", w), attr) end
end

function Canvas:cursor(r, col)
  self.cur = r and {r, col} or nil
end

-- Row r's pieces as sos.screen spans: each laid over the ones put before it where they overlap
-- (what it covers of them is cut out), gaps filled with spaces, cut at the right edge.
local function compose(segs, n, cols)
  local runs = {}                       -- {col, w, text, attr}, in column order, not overlapping
  for i = 1, n, 3 do
    local scol, sattr = segs[i], segs[i + 2]
    local text, used = tui.cut(segs[i + 1], cols - scol + 1)
    if used > 0 then
      local a, b = scol, scol + used    -- the columns [a, b) it takes
      -- runs is in column order and its runs don't overlap, so one pass keeps that order: only
      -- the first run it touches can stick out on the left, only the last on the right.
      local new = {col = a, w = used, text = text, attr = sattr ~= "" and sattr or nil}
      local last = runs[#runs]
      if not last or last.col + last.w <= a then  -- right of everything: the usual case
        runs[#runs + 1] = new
        goto next
      end
      local out, placed = {}, false
      for _, r in ipairs(runs) do
        local ra, rb = r.col, r.col + r.w
        if rb <= a then
          out[#out + 1] = r
        else
          if ra < a and ra < b then     -- the part left of it
            local t, w = tui.cut(r.text, a - ra)
            out[#out + 1] = {col = ra, w = a - ra, text = t .. string.rep(" ", a - ra - w), attr = r.attr}
          end
          if not placed then out[#out + 1] = new placed = true end
          if ra >= b then
            out[#out + 1] = r
          elseif rb > b then            -- the part right of it
            local t = tui.drop(r.text, b - ra)
            out[#out + 1] = {col = b, w = rb - b, text = t, attr = r.attr}
          end
        end
      end
      if not placed then out[#out + 1] = new end
      runs = out
    end
    ::next::
  end
  local spans, pos = {}, 1
  for _, r in ipairs(runs) do
    if r.col > pos then spans[#spans + 1] = string.rep(" ", r.col - pos) end
    spans[#spans + 1] = r.attr and {r.text, r.attr} or r.text
    pos = r.col + r.w
  end
  return spans
end

-- Send the rows that changed, then the cursor; true, or nil and why.
function Canvas:show()
  for r = 1, self.rows do
    -- The pieces as put, in order: the same pieces make the same row, so it isn't composed again.
    local segs, n = self.seg[r], self.n[r] or 0
    local key = n > 0 and table.concat(segs, "\0", 1, n) or ""
    if self.sent[r] ~= key then
      self.scr:row(r, n > 0 and (compose(segs, n, self.cols)) or "")
      self.sent[r] = key
    end
  end
  if self.cur then self.scr:cursor(self.cur[1], self.cur[2]) else self.scr:cursor() end
  return self.scr:flush()
end

-- --- a one-line editor ---------------------------------------------------------------------------

local Edit = {}
Edit.__index = Edit

-- A character key: one code point, not a named key ("up", "C-a").
local function is_char(k)
  return k ~= nil and utf8.len(k) == 1 and k:byte(1) >= 0x20
end
tui.is_char = is_char

function tui.lineedit(text)
  local e = setmetatable({ch = {}, off = 0}, Edit)
  e:set(text or "")
  return e
end

function Edit:set(text)
  self.ch = {}
  for a, j in chars(text) do self.ch[#self.ch + 1] = text:sub(a, j) end
  self.pos = #self.ch                   -- characters before the cursor
end

function Edit:text()
  return table.concat(self.ch)
end

local function word_char(c)
  return c and c:match("^[%w_%.%-]") ~= nil or (c and #c > 1)
end

-- A key: "enter" or "cancel" when the edit ends, true if the key was used, false if not.
function Edit:key(k)
  local ch, p = self.ch, self.pos
  if k == "enter" then return "enter" end
  if k == "esc" or k == "C-g" then return "cancel" end
  if is_char(k) then
    table.insert(ch, p + 1, k)
    self.pos = p + 1
  elseif k == "left" or k == "C-b" then self.pos = math.max(0, p - 1)
  elseif k == "right" or k == "C-f" then self.pos = math.min(#ch, p + 1)
  elseif k == "home" or k == "C-a" then self.pos = 0
  elseif k == "end" or k == "C-e" then self.pos = #ch
  elseif k == "backspace" or k == "C-h" then
    if p > 0 then table.remove(ch, p) self.pos = p - 1 end
  elseif k == "delete" or k == "C-d" then
    if p < #ch then table.remove(ch, p + 1) end
  elseif k == "C-k" then
    for i = #ch, p + 1, -1 do ch[i] = nil end
  elseif k == "C-u" then
    for _ = 1, p do table.remove(ch, 1) end
    self.pos = 0
  elseif k == "C-left" or k == "M-b" then
    while p > 0 and not word_char(ch[p]) do p = p - 1 end
    while p > 0 and word_char(ch[p]) do p = p - 1 end
    self.pos = p
  elseif k == "C-right" or k == "M-f" then
    while p < #ch and not word_char(ch[p + 1]) do p = p + 1 end
    while p < #ch and word_char(ch[p + 1]) do p = p + 1 end
    self.pos = p
  else
    return false
  end
  return true
end

-- Draw in w columns at (r, col), scrolled so the cursor shows, and put the cursor there.
function Edit:draw(c, r, col, w, attr)
  local ch = self.ch
  local width = {}
  for i = 1, #ch do width[i] = tui.width(ch[i]) end
  local function cols(a, b)
    local n = 0
    for i = a, b do n = n + width[i] end
    return n
  end
  if self.pos < self.off then self.off = self.pos end
  while self.off < self.pos and cols(self.off + 1, self.pos) > w - 1 do self.off = self.off + 1 end
  local shown = table.concat(ch, "", self.off + 1, #ch)
  c:put(r, col, tui.fit(shown, w), attr)
  c:cursor(r, col + cols(self.off + 1, self.pos))
end

-- --- a list --------------------------------------------------------------------------------------

local List = {}
List.__index = List

-- opts: count (a number, or a function giving one), item(i, w) -> text, or spans as Canvas:put
-- takes them ({text, attr} or text), enter(i) when Enter is pressed on item i.
function tui.list(opts)
  return setmetatable({opts = opts, sel = 1, top = 1}, List)
end

function List:count()
  local n = self.opts.count
  if type(n) == "function" then n = n() end
  return n or 0
end

function List:clamp(h)
  local n = self:count()
  self.sel = math.max(1, math.min(self.sel, n))
  if h then
    if self.sel < self.top then self.top = self.sel end
    if self.sel >= self.top + h then self.top = self.sel - h + 1 end
    self.top = math.max(1, math.min(self.top, math.max(1, n - h + 1)))
  end
end

function List:key(k)
  local n, h = self:count(), self.h or 10
  if k == "up" then self.sel = self.sel - 1
  elseif k == "down" then self.sel = self.sel + 1
  elseif k == "pgup" then self.sel = self.sel - h
  elseif k == "pgdn" then self.sel = self.sel + h
  elseif k == "home" then self.sel = 1
  elseif k == "end" then self.sel = n
  elseif k == "enter" and self.opts.enter and n > 0 then return self.opts.enter(self.sel) or true
  else return false end
  self:clamp(h)
  return true
end

function List:draw(c, r, col, h, w, focused)
  self.h = h
  self:clamp(h)
  for i = 0, h - 1 do
    local idx = self.top + i
    if idx > self:count() then break end
    local text, attr = self.opts.item(idx, w)
    local sel = idx == self.sel
    if sel then attr = focused and "reverse" or "bold" end
    c:put(r + i, col, tui.fit(text, w), attr)
  end
end

-- --- a grid: rows of fields, edited in place ------------------------------------------------------

local Grid = {}
Grid.__index = Grid

-- opts:
--   columns = { {title=, width=, align="l"|"r", edit=true|false, ...}, ... } (the spec is passed
--     back to the functions below, so it may carry the caller's own fields, such as a key)
--   count = a number or a function
--   cell(row, column) -> text [, attr]: what a cell shows ("dim" for an inherited value)
--   edit(row, column, text) -> true, or nil and why: a value typed (Enter)
--   clear(row, column) -> true, or nil and why: Delete on a cell (back to inheriting)
--   value(row, column) -> text: what an edit starts from, when it isn't what the cell shows (a
--     value shown rounded); default the cell's text
--   header = false: no title row
--   spill = true: Up on the first row and Down on the last aren't used (the app may move on)
-- A column with choices = {"a", "b", ...} steps through them with Enter or Space (edit is called
-- with the next one); typing still edits it.
function tui.grid(opts)
  local g = setmetatable({opts = opts, row = 1, col = 1, top = 1}, Grid)
  g:first_editable()
  return g
end

function Grid:count()
  local n = self.opts.count
  if type(n) == "function" then n = n() end
  return n or 0
end

local function editable(col)
  return col.edit ~= false
end

function Grid:first_editable()
  for i, col in ipairs(self.opts.columns) do
    if editable(col) then self.col = i return end
  end
end

-- The next editable column from col in direction d, or col itself if there is none.
function Grid:step_col(d)
  local cols = self.opts.columns
  local i = self.col + d
  while i >= 1 and i <= #cols do
    if editable(cols[i]) then self.col = i return true end
    i = i + d
  end
  return false
end

function Grid:column()
  return self.opts.columns[self.col]
end

-- The cell under the cursor starts being edited, with its value as shown (or `text`).
function Grid:start_edit(text)
  local col = self:column()
  if not col or not editable(col) or self:count() == 0 then return false end
  local shown = text or (self.opts.value and self.opts.value(self.row, col)) or self.opts.cell(self.row, col)
  self.editing = tui.lineedit(text or (tostring(shown or ""):gsub("^%s+", ""):gsub("%s+$", "")))
  return true
end

-- A key: true if used; false if not; or true and a message (an edit refused, and why).
function Grid:key(k)
  if self.editing then
    local r = self.editing:key(k)
    if r == "cancel" then self.editing = nil return true end
    if r == "enter" or ((k == "tab" or k == "up" or k == "down") and r == false) then
      local ok, why = self.opts.edit(self.row, self:column(), self.editing:text())
      if not ok then return true, why or "not accepted" end
      self.editing = nil
      if k == "up" or k == "down" then return self:key(k) end
      return true
    end
    return r ~= false
  end
  local n, h = self:count(), self.h or 10
  if self.opts.spill and ((k == "up" and self.row <= 1) or (k == "down" and self.row >= n)) then
    return false
  end
  local col = self:column()
  if (k == "enter" or k == " ") and col and col.choices and n > 0 then
    local cur = (self.opts.cell(self.row, col) or ""):gsub("^%s+", ""):gsub("%s+$", "")
    local nxt = col.choices[1]
    for i, c in ipairs(col.choices) do
      if c == cur then nxt = col.choices[i % #col.choices + 1] end
    end
    local ok, why = self.opts.edit(self.row, col, nxt)
    if not ok then return true, why or "not accepted" end
    return true
  end
  if k == "up" then self.row = self.row - 1
  elseif k == "down" then self.row = self.row + 1
  elseif k == "pgup" then self.row = self.row - h
  elseif k == "pgdn" then self.row = self.row + h
  elseif k == "left" then return self:step_col(-1) or true
  elseif k == "right" then return self:step_col(1) or true
  elseif k == "home" then self:first_editable()
  elseif k == "end" then
    for i = #self.opts.columns, 1, -1 do
      if editable(self.opts.columns[i]) then self.col = i break end
    end
  elseif k == "enter" then return self:start_edit()
  elseif k == "delete" and self.opts.clear then
    if n == 0 or not editable(self:column()) then return true end
    local ok, why = self.opts.clear(self.row, self:column())
    if not ok then return true, why or "can't be cleared" end
  elseif is_char(k) and k:match("^[%d%.%-+]$") then
    return self:start_edit(k)           -- typing a number over a field starts editing it
  else
    return false
  end
  self.row = math.max(1, math.min(self.row, math.max(1, n)))
  return true
end

-- The columns' left edges from col, and the total width.
function Grid:layout(col)
  local x, at = col, {}
  for i, c in ipairs(self.opts.columns) do
    at[i] = x
    x = x + c.width + 1
  end
  return at, x - col - 1
end

function Grid:draw(c, r, col, h, w, focused)
  local cols = self.opts.columns
  local at = self:layout(col)
  local body = r
  if self.opts.header ~= false then
    for i, spec in ipairs(cols) do
      c:put(r, at[i], tui.fit(spec.title or "", spec.width, spec.align), "dim")
    end
    body = r + 1
    h = h - 1
  end
  self.h = h
  local n = self:count()
  self.row = math.max(1, math.min(self.row, math.max(1, n)))
  if self.row < self.top then self.top = self.row end
  if self.row >= self.top + h then self.top = self.row - h + 1 end
  for i = 0, h - 1 do
    local ri = self.top + i
    if ri > n then break end
    for ci, spec in ipairs(cols) do
      if at[ci] + spec.width - 1 > col + w - 1 then break end
      local cur = focused and ri == self.row and ci == self.col
      if cur and self.editing then
        self.editing:draw(c, body + i, at[ci], spec.width, "underline")
      else
        local text, attr = self.opts.cell(ri, spec)
        if cur then attr = "reverse" end
        c:put(body + i, at[ci], tui.fit(text or "", spec.width, spec.align), attr)
      end
    end
  end
end

-- --- the application: panes, focus, a message line, questions ------------------------------------

local App = {}
App.__index = App

-- opts:
--   panes = { {widget=, place=function(rows, cols) -> r, col, h, w, name=}, ... }: Tab moves the
--     focus between those with a widget that takes keys
--   draw(app, canvas): everything else on the screen (titles, frames, derived figures)
--   key(app, k): a key no pane used; app:quit() ends the loop
--   message_row = function(rows) -> r (default: the last row)
function tui.app(opts)
  return setmetatable({opts = opts, focus = 1, msg = nil}, App)
end

function App:quit()
  self.done = true
end

-- A message on the message row, until the next key.
function App:message(text)
  self.msg = text
end

function App:focused()
  return self.opts.panes[self.focus]
end

function App:message_row()
  return self.opts.message_row and self.opts.message_row(self.canvas.rows) or self.canvas.rows
end

function App:draw(prompt)
  local c = self.canvas
  c:begin()
  if self.opts.draw then self.opts.draw(self, c) end
  for i, p in ipairs(self.opts.panes) do
    local r, col, h, w = p.place(c.rows, c.cols)
    if h > 0 and w > 0 then p.widget:draw(c, r, col, h, w, i == self.focus and not prompt) end
  end
  local mr = self:message_row()
  if prompt then
    c:fill(mr, 1, c.cols)
    c:put(mr, 1, prompt.text, "bold")
    local pw = tui.width(prompt.text)
    prompt.edit:draw(c, mr, pw + 1, math.max(1, c.cols - pw))
  elseif self.msg then
    c:fill(mr, 1, c.cols)
    c:put(mr, 1, tui.fit(self.msg, c.cols), "bold")
  end
  return c:show()
end

-- Wait for a key; "resize" is handled here (and given back, so the caller may lay out again).
function App:next_key(timeout)
  local k, why = self.scr:key(timeout)
  if why then error(why, 0) end
  if k == "resize" then self.canvas:resize() end
  return k
end

-- A line typed on the message row: the text, or nil if cancelled (Esc twice, C-g).
function App:ask(text, initial)
  local prompt = {text = text, edit = tui.lineedit(initial)}
  while true do
    self:draw(prompt)
    local k = self:next_key()
    local r = k ~= "resize" and prompt.edit:key(k)
    if r == "enter" then return prompt.edit:text() end
    if r == "cancel" then return nil end
  end
end

-- y or n on the message row: true for y.
function App:confirm(text)
  local prompt = {text = text .. " (y/n) ", edit = tui.lineedit("")}
  while true do
    self:draw(prompt)
    local k = self:next_key()
    if k == "y" or k == "Y" then return true end
    if k == "n" or k == "N" or k == "esc" or k == "C-g" then return false end
  end
end

-- The loop: draw, a key to the focused pane, else Tab, else the app's own keys; until quit().
function App:run(scr)
  self.scr = scr
  self.canvas = tui.canvas(scr)
  while not self.done do
    self:draw()
    local k = self:next_key()
    self.msg = nil
    if k ~= "resize" then
      local p = self:focused()
      local used, why = false, nil
      if p and p.widget.key then used, why = p.widget:key(k) end
      if why then self.msg = why end
      if not used then
        if k == "tab" and #self.opts.panes > 1 then
          self.focus = self.focus % #self.opts.panes + 1
        elseif self.opts.key then
          self.opts.key(self, k)
        end
      end
    end
  end
end

return tui
