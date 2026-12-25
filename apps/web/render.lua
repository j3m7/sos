-- render: a page's tokens (html.lua) laid out as lines of text for a terminal. Plain Lua.
--
--   local r = render.new{width = columns, sink = sink [, plain = true]}
--   r.wants, r.text(s), r.open(name, attrs, selfclosed), r.close(name)    what html.parser calls
--   r:finish()
--
-- sink.line(text) takes each line as it is complete, sink.link(spec) a link and gives its number
-- (from 1), sink.anchor(name, line) a place a fragment can name. A line is text with marks in it:
-- "\1" .. char(64 + attributes) .. link number or nothing .. "\2" says how the text after it looks
-- (attributes: 1 bold, 2 dim) and which link it is part of, until the next mark; a line starts
-- with no attributes and no link. A link's spec is "U" .. its address as the page wrote it, or
-- "C" .. the number of a form control (r.controls), or "F" .. the number of a menu that is folded
-- away or can be (below). After finish: r.title, r.base, r.forms, r.controls, r.heads (the lines
-- headings start at), r.main_line (where the page's main part starts, if it says), r.folds (by
-- menu number: {line =, link =} of the line that stands for it).
--
-- What a small screen is spared:
--   - A page's menus (<nav>, role=navigation) are one line each, "[+] name (n links)", a link
--     that opens it: o.unfold (true, or a table by menu number) says which are laid out whole,
--     after a "[-] name" line. Menus are numbered in the order they come, shown or not. One of
--     four links or fewer is laid out as it is. Inside a form nothing is folded; a form inside a
--     menu is folded with it. A control says which menu laid out it is in (c.menu, nil: none).
--     What is outside the menus, and their numbers, are the same whatever is folded: where a
--     menu, a long row or something hidden ends is decided from the tags alone (region_ends).
--   - A list whose items are each one short link is one run of text, the links a dot apart; one
--     that starts with more than ROW_FOLD such items, outside a menu, is folded like a menu.
--   - A picture's text on a line of its own is left out when the next line says the same (its
--     caption).
local render = {}

local text_ = require("text")
local width, cut, plain, boundary = text_.width, text_.cut, text_.plain, text_.boundary
local find, sub, byte, rep = string.find, string.sub, string.byte, string.rep

local BOLD, DIM = 1, 2
local LONE = {[","] = true, [";"] = true, [":"] = true, ["."] = true, ["|"] = true,
              ["\u{b7}"] = true, ["\u{2022}"] = true}
local MAX_CONTROLS = 200                -- form controls a page may have; the rest are left out
local MAX_FORMS = 100
local MAX_FORM_BYTES = 65536            -- of names, values and labels, in all
local MAX_CAP = 16384                   -- bytes of a label being collected
local MAX_ADDRESS = 2000                -- a link's address; a longer one is no link
local MAX_LINE = 4096                   -- bytes of a line (marks and marks without width add up)
local MAX_OPTIONS = 64                  -- of one select
local MAX_HEADS = 400
local MAX_LISTS = 12                    -- lists inside lists
local REC_EVENTS, REC_BYTES = 400, 16384   -- a list held back to see what it is made of
local ITEM_COLUMNS = 40                 -- an item of a list that runs inline: one link this long
local FOLD_EVENTS, FOLD_LINKS, FOLD_BYTES = 60, 4, 4000  -- a menu small enough to show as it is
local FOLD_IDS = 20                     -- ids inside a folded menu that find its line
local ROW_FOLD = 20                     -- links of a list that runs inline, before it is folded
local MAX_FOLDS = 200                   -- menus that fold; the ones after are laid out
local HELD_NOTES = 60                   -- places noted while a picture's line is held back
-- Classes of what a page shows only for its scripts or its editors.
local NOT_SHOWN = {"mw-editsection"}
local LONG = 1024                       -- bytes of text laid out at a time

local R = {}
R.__index = R

function render.new(o)
  local r = setmetatable({
    W = math.max(o.width, 20), sink = o.sink,
    parts = {}, np = 0, lw = 0, lw0 = 0, open_ = false, sp = false,
    blank = 0, started = false, nlines = 0,
    attr = 0, link = 0, bold = 0, dim = 0,
    lists = {}, quote = 0, dd = false, pre = 0,
    in_head = false, forms = {}, controls = {}, heads = {},
    nfold = 0, unfold = o.unfold, folds = {}, menus = 0, waiting = {}, depths = {}, replaying = 0,
  }, R)
  if o.plain then r.pre = 1 end
  r.wants, r.hints = render.wants, NOT_SHOWN
  r.text = function(s) return r:add_text(s) end
  r.open = function(name, attrs, selfclosed) return r:open_tag(name, attrs, selfclosed) end
  r.close = function(name) return r:close_tag(name) end
  return r
end

-- The tags whose attributes the layout reads.
render.wants = {a = true, img = true, input = true, form = true, select = true, option = true,
                textarea = true, button = true, meta = true, base = true, iframe = true}

-- --- lines ---------------------------------------------------------------------------------------

local function mark(attr, link)
  return "\1" .. string.char(64 + attr) .. (link > 0 and link or "") .. "\2"
end

function R:indent()
  local n = self.quote * 2 + (self.dd and 4 or 0)
  for _, l in ipairs(self.lists) do n = n + (l.ol and 4 or 2) end
  return math.min(n, self.W // 2)
end

-- A line is complete. `alt`: it is only a picture's text, this one: it is held back until the
-- next line shows whether that says the same. `keep`: the picture is a link to a page, which
-- mustn't be lost with it.
function R:emit(line, alt, keep)
  local h = self.held
  if h then
    if line == "" then
      h.blanks, self.nlines = h.blanks + 1, self.nlines + 1
      return
    end
    local p = line:gsub("\1[^\2]*\2", ""):gsub("^ +", "")
    local drop = p == h.alt or (#p >= 12 and sub(h.alt, 1, #p) == p)
    if h.keep then
      -- its line goes only if the text that says the same is a link too (a headline and its
      -- picture go to the same place)
      drop = drop and find(line, "\1.%d") ~= nil
    else
      drop = drop or (#h.alt >= 8 and sub(p, 1, #h.alt) == h.alt)
    end
    self:release(drop)
  end
  self.nlines = self.nlines + 1
  if alt then
    self.held = {line = line, alt = alt, keep = keep, blanks = 0, at = self.nlines, notes = {}}
  else
    self.sink.line(line)
  end
end

-- The line held back goes out, or (drop) is left out with the blank lines after it; the places
-- noted since then move up with the lines.
function R:release(drop)
  local h = self.held
  if not h then return end
  self.held = nil
  local gone = 0
  if drop then
    gone = 1 + h.blanks
    self.nlines = self.nlines - gone
  else
    self.sink.line(h.line)
    for _ = 1, h.blanks do self.sink.line("") end
  end
  for _, n in ipairs(h.notes) do
    local t, k = n[1], n[2]
    if t then
      t[k] = math.max(h.at, t[k] - gone)
    else
      self.sink.anchor(k, math.max(h.at, n[3] - gone))
    end
  end
end

-- t[k] is to be the line the next text lands on: the open line, or the one that starts next
-- (start_line settles it, after the blank line that may come first). t == false: a place a
-- fragment can name, k, for the sink.
function R:note(t, k)
  local w = self.waiting
  w[#w + 1] = t
  w[#w + 1] = k
  if self.open_ or #w >= 2 * HELD_NOTES then self:settle(self.nlines + 1) end
end

function R:anchor(name) return self:note(false, name) end

function R:settle(line)
  local w = self.waiting
  if #w == 0 then return end
  self.waiting = {}
  local h = self.held
  if h and #h.notes + #w // 2 > HELD_NOTES then h = self:release() end
  for i = 1, #w, 2 do
    local t, k = w[i], w[i + 1]
    if h then
      h.notes[#h.notes + 1] = {t, k, line}
      if t then t[k] = line end
    elseif t then
      t[k] = line
    else
      self.sink.anchor(k, line)
    end
  end
end

-- Start a line: the blank line owed, the indent or a list item's bullet, and how the text looks
-- (`m`: the mark to start with, else the current look).
function R:start_line(m)
  if self.blank > 0 and self.started then self:emit("") end
  self.blank, self.started = 0, true
  self:settle(self.nlines + 1)
  local ind, bullet = self:indent(), self.bullet
  local prefix
  if bullet then
    self.bullet = nil
    prefix = rep(" ", ind - #bullet) .. bullet
  else
    prefix = rep(" ", ind)
  end
  local parts = self.parts
  parts[1] = prefix
  self.np = 1
  self.lw, self.lw0, self.lb = #prefix, #prefix, #prefix
  if m == nil and (self.attr ~= 0 or self.link ~= 0) then m = mark(self.attr, self.link) end
  if m then parts[2] = m self.np = 2 end
  self.open_, self.sp, self.brk_n = true, false, nil
end

-- One more piece of the open line.
function R:put(s)
  self.np = self.np + 1
  self.parts[self.np] = s
  self.lb = self.lb + #s
end

-- A list item or a table cell starts: see brk().
function R:item()
  self.fresh = true
end

function R:flush_line()
  if not self.open_ then return end
  local only = self.img_only
  self.img_only = nil
  if only and only.lw ~= self.lw then only = nil end
  self:emit(table.concat(self.parts, "", 1, self.np), only and only.alt, only and only.keep)
  self.open_, self.sp, self.brk_n, self.lw, self.lw0, self.sp_at = false, false, nil, 0, 0, nil
  self.dot_at = nil
end

-- The end of a block: the line ends, and with n = 2 a blank line comes before the next text.
-- Not at the start of a list item or a table cell, before any text of its own: "<li><p>" and
-- "<td><div>" start on the item's line, as they do in a browser.
function R:brk(n)
  self.stray = nil
  if self.fresh then return end
  self:flush_line()
  if n == 2 and self.started then self.blank = 1 end
end

-- The blank owed between two words becomes text: a place the line can be broken at.
function R:space()
  local np = self.np
  self.brk_n, self.brk_w = np, self.lw
  self.brk_m = (self.attr ~= 0 or self.link ~= 0) and mark(self.attr, self.link) or false
  self.parts[np + 1] = " "
  self.np, self.lw, self.lb, self.sp = np + 1, self.lw + 1, self.lb + 1, false
  self.sp_at = self.lw                  -- a blank ends the line so far: no second one after it
end

-- The line is too long and has a break: what came before it is a line, the rest starts the next.
function R:split()
  local parts, np, bn = self.parts, self.np, self.brk_n
  local tail, tw = {}, self.lw - self.brk_w - 1
  for k = bn + 2, np do tail[#tail + 1] = parts[k] end
  local m = self.brk_m
  self:emit(table.concat(parts, "", 1, bn))
  self.open_, self.sp_at = false, nil
  self:start_line(m)
  for _, p in ipairs(tail) do self:put(p) end
  self.lw = self.lw + tw
end

-- A change of look or link.
function R:set(attr, link)
  if attr == self.attr and link == self.link then return end
  if self.open_ and self.lb > MAX_LINE then self:flush_line() end
  if self.open_ then
    -- the blank before a link stays outside it
    if self.sp and self.lw > self.lw0 and self.lw ~= self.sp_at and link ~= 0 and link ~= self.link then
      self:space()
    end
    self.attr, self.link = attr, link
    local last = self.parts[self.np]
    if self.np > 1 and byte(last) == 1 and find(last, "^\1[^\2]*\2$") then
      self.lb = self.lb - #last          -- a mark right after a mark takes its place
      self.np = self.np - 1
    end
    self:put(mark(attr, link))
  else
    self.attr, self.link = attr, link
  end
end

function R:restyle()
  self:set((self.bold > 0 and BOLD or 0) | (self.dim > 0 and DIM or 0), self.link)
end

-- The longest run of whole words at the start of s (words a blank apart) within `room` columns,
-- or nil.
local function fitting(s, room, asc)
  if room < 1 then return nil end
  if asc then return sub(s, 1, room + 1):match("^(.*) ") end
  local used, pos, stop = 0, 1, nil
  while true do
    local a, b = find(s, "[^ ]+", pos)
    if not a then break end
    local need = (stop and used + 1 or 0) + width(sub(s, a, b))
    if need > room then break end
    used, stop, pos = need, b, b + 2
  end
  return stop and stop < #s and sub(s, 1, stop) or nil
end

-- Words, one blank apart, none at the ends: onto the line, wrapped. Long text goes a piece at a
-- time, so that the work is the same for each line however long the text.
function R:words(s)
  self.fresh = false
  local stray = self.stray
  if stray then
    self.stray = nil
    local attr, link = self.attr, self.link
    self:set(self.stray_attr, self.stray_link)      -- as it looked where it stood: no part of
    self:some_words(stray)                          -- a link that starts after it
    self.sp = self.stray_sp
    self:set(attr, link)
  end
  while #s > LONG do
    local at = find(s, " ", LONG // 2, true)
    if at and at <= LONG then
      self:some_words(sub(s, 1, at - 1))
      self.sp = true
      s = sub(s, at + 1)
    else                                -- no blank to cut at: a piece of a very long word
      at = boundary(s, LONG // 2)
      self:some_words(sub(s, 1, at))
      s = sub(s, at + 1)
    end
  end
  if s ~= "" then self:some_words(s) end
end

function R:some_words(s)
  local asc = not find(s, "[\128-\255]")
  local W = self.W
  while true do
    if self.open_ and self.lb > MAX_LINE then self:flush_line() end
    if not self.open_ then self:start_line() end
    local lead = (self.sp and self.lw > self.lw0 and self.lw ~= self.sp_at) and 1 or 0
    local room = W - self.lw - lead
    local tw = asc and #s or width(s)
    local fit = tw <= room and s or fitting(s, room, asc)
    if fit then
      if lead == 1 then self:space() end
      local parts, np = self.parts, self.np
      local a, b = fit:match("^(.*) ([^ ]*)$")
      if a then                         -- the last blank in it is where the line breaks next
        parts[np + 1] = a
        self.brk_n, self.brk_w = np + 1, self.lw + (asc and #a or width(a))
        self.brk_m = (self.attr ~= 0 or self.link ~= 0) and mark(self.attr, self.link) or false
        parts[np + 2], parts[np + 3] = " ", b
        self.np = np + 3
      else
        parts[np + 1] = fit
        self.np = np + 1
      end
      self.sp, self.lb = false, self.lb + #fit
      if #fit == #s then
        self.lw = self.lw + tw
        return
      end
      self.lw = self.lw + (asc and #fit or width(fit))
      s = sub(s, #fit + 2)
      self:flush_line()
    elseif self.lw > self.lw0 and lead == 1 then
      self:flush_line()
    elseif self.lw > self.lw0 and self.brk_n then
      self:split()
    else                                -- a word longer than the line: cut
      local word = s:match("^[^ ]+")
      local piece, pw = cut(word, room)
      if pw == 0 then
        if self.lw > self.lw0 then
          self:flush_line()
          goto again
        end
        piece = sub(word, 1, (utf8.offset(word, 2) or #word + 1) - 1)
        pw = width(piece)
      end
      self:put(piece)
      self.lw = self.lw + pw
      s = sub(s, #piece + 1)
      if byte(s) == 32 then s = sub(s, 2) end
      if s == "" then return end
      self:flush_line()
    end
    ::again::
  end
end

-- Text that mustn't be broken, w columns wide (a form control; it may have marks in it).
function R:unit(s, w)
  if self.stray then self:words("") end     -- the mark before it stays before it
  self.fresh = false
  if self.open_ and self.lb > MAX_LINE then self:flush_line() end
  if not self.open_ then self:start_line() end
  local lead = (self.sp and self.lw > self.lw0) and 1 or 0
  if self.lw + lead + w > self.W and self.lw > self.lw0 then
    self:flush_line()
    self:start_line()
  elseif lead == 1 then
    self:space()
  end
  self:put(s)
  self.lw, self.sp = self.lw + w, false
end

function R:add_text(s)
  if self.skip then
    if self.fold then self:fold_event("t", s) end
    return
  end
  if self.rec then return self:record("t", s) end
  if self.cap then                      -- a label being collected (a title, a button, an option)
    self.capn = (self.capn or 0) + #s
    if self.capn > MAX_CAP then         -- never closed: give up on it, the page goes on
      self:end_capture(true)
    else
      self.cap[#self.cap + 1] = s
      return
    end
  end
  if self.in_head then return end
  if self.pre > 0 then return self:pre_text(s) end
  s = plain(s):gsub("[%s%c]+", " ")
  if s == "" then return end
  if byte(s) == 32 then
    if self.open_ then self.sp = true elseif self.stray then self.stray_sp = true end
    if s == " " then return end
    s = sub(s, 2)
  end
  local trail = byte(s, -1) == 32
  if trail then s = sub(s, 1, -2) end
  if not self.open_ and not self.stray and not self.bullet and LONE[s] then
    -- a comma that starts a block: it waits for text to follow it there, and a comma left over
    -- between two blocks is no line
    self.stray, self.stray_sp, self.stray_attr, self.stray_link = s, trail, self.attr, self.link
    return
  end
  self:words(s)
  if trail then self.sp = true end
  self.link_text = true
end

-- Text inside pre: its line ends and blanks as written; a line too long goes on on the next.
function R:pre_text(s)
  self.fresh = false
  if self.cr then                       -- the piece before ended in a CR: its LF may start this one
    self.cr = false
    if byte(s) == 10 then s = sub(s, 2) end
    s = "\n" .. s
  end
  if byte(s, -1) == 13 then
    self.cr = true
    s = sub(s, 1, -2)
  end
  s = plain(s):gsub("\r\n?", "\n")
  if self.pre_first then                -- a line end right after <pre> isn't shown
    self.pre_first = false
    if byte(s) == 10 then s = sub(s, 2) end
  end
  local pos = 1
  while true do
    local nl = find(s, "\n", pos, true)
    local seg = sub(s, pos, (nl or #s + 1) - 1)
    if find(seg, "%c") then
      seg = seg:gsub("\t", "        "):gsub("%c", "")
    end
    local at, n = 1, #seg
    while at <= n do
      if self.open_ and self.lb > MAX_LINE then self:flush_line() end
      if not self.open_ then self:start_line() end
      -- at most a line's worth of it is looked at: four bytes a column
      local some = sub(seg, at, boundary(seg, at + 4 * self.W))
      local piece, pw = cut(some, self.W - self.lw)
      if pw == 0 then
        if self.lw > self.lw0 then
          self:flush_line()
          goto again
        end
        piece = sub(some, 1, (utf8.offset(some, 2) or #some + 1) - 1)
        pw = width(piece)
      end
      self:put(piece)
      self.lw = self.lw + pw
      at = at + #piece
      if at <= n then self:flush_line() end
      ::again::
    end
    if not nl then break end
    if self.open_ then
      self:flush_line()
    elseif self.started then
      if self.blank > 0 then self.blank = 0 self:emit("") end
      self:emit("")
    end
    pos = nl + 1
  end
  self.link_text = true
end

-- --- forms ---------------------------------------------------------------------------------------

-- A control of the current form: its number, or nil when the page has too many.
function R:control(c)
  local n = #self.controls + 1
  if n > MAX_CONTROLS or not self.form then return nil end
  local size = #(c.name or "") + #(c.value or "")
  for i, l in ipairs(c.labels or {}) do size = size + #l + #c.values[i] end
  self.form_bytes = (self.form_bytes or 0) + size
  if self.form_bytes > MAX_FORM_BYTES then return nil end
  c.form = self.form
  c.menu = self:menu_now()
  self.controls[n] = c
  return n
end

-- Control n on the line: `body` (w columns, redrawn from the control's value) between `left` and
-- `right`.
function R:control_span(n, left, body, right)
  local id = self.sink.link("C" .. n)
  self.controls[n].link, self.controls[n].w = id, width(body)
  self:unit(left .. mark(self.attr, id) .. body .. mark(self.attr, self.link) .. right,
            width(left) + width(body) + width(right))
end

local function squeeze(s)
  return (plain(s):gsub("[%s%c]+", " "):gsub("^ ", ""):gsub(" $", ""))
end

function R:field_width(want)
  want = math.tointeger(want and want == want and math.floor(math.max(1, math.min(want, 100))) or 20)
  return math.max(3, math.min(want, 40, self.W - self:indent() - 4))
end

-- A field's value as the page gave it: one line.
local function one_line(s)
  return (s:gsub("[\r\n]", ""))
end

function R:input(a)
  local t = (a.type or "text"):lower()
  if t == "hidden" then
    self:control{kind = "hidden", name = a.name, value = a.value or ""}
  elseif t == "checkbox" or t == "radio" then
    local n = self:control{kind = t, name = a.name, value = a.value or "on", on = a.checked ~= nil}
    if n then
      if t == "radio" then self:control_span(n, "(", " ", ")") else self:control_span(n, "[", " ", "]") end
    end
  elseif t == "submit" or t == "image" then
    local label = squeeze(a.value or a.alt or "")
    if label == "" then label = "Submit" end
    local n = self:control{kind = "submit", name = a.name, value = a.value or ""}
    if n then self:control_span(n, "", "[ " .. cut(label, 40) .. " ]", "") end
  elseif t == "button" or t == "reset" or t == "file" or t == "range" or t == "color" then
    return                              -- nothing these could do here
  else
    local n = self:control{kind = "text", name = a.name, value = one_line(a.value or ""),
                           secret = t == "password",
                           hint = a.placeholder and cut(squeeze(sub(a.placeholder, 1, boundary(a.placeholder, 400))), 40) or nil}
    if n then self:control_span(n, "[", rep("_", self:field_width(tonumber(a.size))), "]") end
  end
end

-- The option being read is complete.
function R:end_option()
  local o, sel = self.opt, self.sel
  self.opt = nil
  if not o or not sel or #sel.labels >= MAX_OPTIONS then return end
  local label = squeeze(o.label or table.concat(self.cap or {}))
  sel.labels[#sel.labels + 1] = cut(label, 60)
  sel.values[#sel.values + 1] = o.value or label
  if o.selected then sel.at = #sel.labels end
end

-- --- tags ----------------------------------------------------------------------------------------

-- What may be in a head: anything else means the body began.
local HEAD_OK = {head = true, title = true, meta = true, link = true, script = true, style = true,
                 base = true, noscript = true, template = true, html = true}
-- Elements dropped with their content.
local DROP = {template = true, svg = true, datalist = true, audio = true, video = true,
              canvas = true, object = true, map = true}
-- Elements a page can hide (the `hidden` attribute, or display:none in its style): only those
-- whose end tag can't be left out, so the end of what is hidden is certain.
local HIDEABLE = {div = true, span = true, section = true, nav = true, aside = true, header = true,
                  footer = true, ul = true, ol = true, table = true, form = true, a = true,
                  button = true, label = true, dialog = true, menu = true, figure = true,
                  main = true, article = true, h1 = true, h2 = true, h3 = true, h4 = true,
                  h5 = true, h6 = true, details = true}
local BLOCK1 = {div = true, section = true, article = true, aside = true, header = true,
                footer = true, nav = true, main = true, figure = true, figcaption = true,
                address = true, fieldset = true, legend = true, details = true, summary = true,
                tr = true, center = true, caption = true, dl = true, menu = true, dialog = true}
local BLOCK2 = {p = true, table = true}
local HEADING = {h1 = true, h2 = true, h3 = true, h4 = true, h5 = true, h6 = true}
local BOLDS = {b = true, strong = true, th = true}
local DIMS = {del = true, s = true, strike = true}

-- The dot between two items of a list that runs inline.
local function dot(self)
  if self.open_ and self.dot_at ~= self.lw then   -- not after an item with nothing in it
    self.sp = false
    self:words("\u{a0}\u{b7}")        -- with the item before it: no line starts with a dot
    self.dot_at = self.lw
  end
  self.sp = true
end

local OPEN, CLOSE = {}, {}
local IN_SELECT = {option = true, optgroup = true, select = true, hr = true, script = true,
                   noscript = true, template = true}

local function not_shown(class)
  for _, c in ipairs(NOT_SHOWN) do
    if find(class, c, 1, true) then return true end
  end
  return false
end

-- An element the page hides.
local function hidden(name, a)
  if not a then return name == "dialog" end
  if not HIDEABLE[name] then return false end
  return a.hidden ~= nil or a["aria-hidden"] == "true" or (name == "dialog" and a.open == nil) or
         (a.style ~= nil and a.style:lower():find("display%s*:%s*none") ~= nil) or
         (a.class ~= nil and not_shown(a.class))
end

-- What a list can stand in: the end of one of these that didn't start inside the list ends the
-- list too (its own end tag was left out), as in a browser.
local ENDS_ROW = {div = true, section = true, article = true, main = true, nav = true, aside = true,
                  header = true, footer = true, td = true, th = true, tr = true, table = true,
                  body = true, html = true}
-- Elements counted while open (R:open_tag): the end of one that was open before a menu, a long
-- row or something hidden started ends that too, its own end tag left out, as in a browser.
local CONTAINS = {ul = true, ol = true}
for k in pairs(ENDS_ROW) do CONTAINS[k] = true end
for k in pairs(DROP) do CONTAINS[k] = true end
-- Those of them whose end tag can't be left out: only they are counted in the total, which says
-- whether something is still open ("<td>x" inside a table that ends is not).
local MUST_END = {}
for k in pairs(CONTAINS) do MUST_END[k] = true end
MUST_END.td, MUST_END.th, MUST_END.tr, MUST_END.body, MUST_END.html = nil, nil, nil, nil, nil
-- An end tag `name`, n of that name open before it, ends what started with `base` open.
local function below(base, name, n)
  return n > 0 and n <= (base[name] or 0)
end
-- A menu: <nav>, or a block or list that says it is one (an element counted while open, so that
-- its end is found the same way folded or laid out). Never a form: its fields are to be filled in.
local function is_menu(name, a)
  return name == "nav" or (a ~= nil and a.role ~= nil and HIDEABLE[name] and MUST_END[name] and
                           a.role:lower() == "navigation")
end

-- A part of the page that ends with an end tag (a menu, a long row, something hidden): {its
-- tag, how many of them are open in it, what was open when it started}. It ends at its own end
-- tag, or at the end of something it stands in (its own end tag left out), as in a browser; and
-- since tags are counted as they come, whatever is done with them, it ends at the same tag
-- whether the page's menus are folded or laid out.
local function region_more(reg, name, all)   -- a tag opens inside it
  if name == reg[1] and not CONTAINS[name] and (not all or all == (reg[3][1] or 0)) then reg[2] = reg[2] + 1 end
end
-- An end tag `name`, n of that name open before it: nil if the region goes on, true if that
-- was its own end tag, false if it was the end of something around it.
-- `all`: how many counted elements are open in all, if known: the end tag of a <span> isn't
-- the end of one that has a <div> open in it.
local function region_ends(reg, name, n, all)
  if CONTAINS[name] then
    if below(reg[3], name, n) then return name == reg[1] end
  elseif name == reg[1] and (not all or all == (reg[3][1] or 0)) then
    reg[2] = reg[2] - 1
    if reg[2] == 0 then return true end
  end
  return nil
end

-- The count of open elements that a tag now changes: the page's, or a small menu's own while it
-- is laid out after all (R:end_fold). None for a list laid out after being held back: it was
-- counted when it came.
function R:depths_now()
  if self.replaying == 0 then return self.depths end
  return self.replaying == 1 and self.fold_depths or nil
end

-- What is open now, for what starts here to end by.
function R:open_now()
  local b = {}
  for k, n in pairs(self.fold_depths or self.depths) do b[k] = n end
  return b
end

-- From here nothing is shown, to the end of the element `name` that starts here.
function R:skip_from(name, base)
  self.skip, self.skip_reg = name, {name, 1, base or self:open_now()}
end

-- The long row laid out has ended.
function R:row_over()
  self:end_capture()                    -- a button or a choice left open in it ends with it
  self.rowing, self.row_reg, self.row_n = nil, nil, nil
end

-- The number of the menu laid out that this place is in, if any (a long row laid out is one).
function R:menu_now()
  if self.fold_n then return self.fold_n end
  if self.menus > 0 then return self.menu_tags[#self.menu_tags][4] end
  return self.row_n
end

function R:open_tag(name, a, selfclosed)
  local d = self:depths_now()           -- how many of each are open, [1] in all: R:close_tag
  if d and CONTAINS[name] and not selfclosed then
    d[name] = (d[name] or 0) + 1
    if MUST_END[name] then d[1] = (d[1] or 0) + 1 end
  end
  local all = d and (d[1] or 0)
  if self.skip then
    if is_menu(name, a) then self.nfold = self.nfold + 1 end
    if not selfclosed then region_more(self.skip_reg, name, all) end
    if self.fold then self:fold_event("o", name, a, selfclosed, nil, all) end
    return
  end
  if self.rec then return self:record("o", name, a, selfclosed) end
  local menu, hide = is_menu(name, a), hidden(name, a)
  if self.rowing and (name == "ul" or name == "ol") and not hide then
    -- a list in the row: more of the row (R:close_tag has its end tag)
    if menu then self.nfold = self.nfold + 1 end            -- counted, as it is when the row is folded
    return
  end
  -- a list is held back to see whether it is a row of links; not one that is hidden, or a menu
  if name == "ul" and self.pre == 0 and not self.cap and (not menu or self.form) and not hide then
    if self.rec_bypass then
      self.rec_bypass = nil
    else
      self.rec = {ev = {}, depth = 0, items = 0, bytes = 0, base = self:open_now()}
      return self:record("o", name, a, selfclosed)
    end
  end
  if self.in_head and not HEAD_OK[name] then self.in_head = false end
  if menu then self.nfold = self.nfold + 1 end
  local id = a and a.id ~= "" and a.id or nil
  if hide then
    self:skip_from(name)
    if id then self:anchor(id) end
    return
  end
  local main = not self.main_line and (name == "main" or (a ~= nil and a.role ~= nil and a.role:lower() == "main"))
  -- A menu inside a form is laid out as it stands: what a form sends mustn't depend on what is
  -- folded. (A form inside a menu is folded with it, whole.)
  if menu and not selfclosed and self.nfold <= MAX_FOLDS and not self.form then
    local n = self.nfold
    local label = a and a["aria-label"] and cut(squeeze(a["aria-label"]), 40) or nil
    if not label and a and a["aria-labelledby"] then
      -- no name but another element's id: some sites make those from the name itself
      local by = squeeze((a["aria-labelledby"]:gsub("_", " "):gsub("%d+$", "")))
      by = by:match("^[%w %-.,'()]+")   -- as far as it reads as a name
      if by and find(by, "%a+ %a+") then label = cut(by, 40) end
    end
    if label == "" then label = nil end
    if self.unfold == true or (self.unfold and self.unfold[n]) then
      self:fold_line(n, "[-]", label)
      self.menus = self.menus + 1
      self.menu_tags = self.menu_tags or {}
      self.menu_tags[#self.menu_tags + 1] = {name, 1, self:open_now(), n}
    else
      self:skip_from(name)
      self.fold = {n = n, label = label, links = 0, ev = {}, bytes = 0}
      if id then self:anchor(id) end
      return
    end
  elseif self.menus > 0 and not selfclosed then   -- inside a menu laid out: where does it end?
    region_more(self.menu_tags[#self.menu_tags], name, all)
  end
  self:dispatch(name, a, selfclosed)
  -- its id names the line its text starts on: noted now that a block has ended the line before
  if id then self:anchor(id) end
  if main then self:note(self, "main_line") end
end

function R:dispatch(name, a, selfclosed)
  if DROP[name] then
    if not selfclosed then self:skip_from(name) end
    return
  end
  -- a choice holds options and nothing else: any other tag means its end was left out
  if self.cap_kind == "select" and not IN_SELECT[name] then self:end_capture() end
  local f = OPEN[name]
  if f then return f(self, a or {}, name) end
  if name == "tr" or name == "table" then self.fresh = false end
  if BLOCK1[name] then self:brk(1)
  elseif BLOCK2[name] then self:brk((name == "p" and #self.lists > 0) and 1 or 2)
  elseif BOLDS[name] then
    if name == "th" then OPEN.td(self) end
    self.bold = self.bold + 1
    self:restyle()
  elseif DIMS[name] then
    self.dim = self.dim + 1
    self:restyle()
  end
end

-- An end tag inside what isn't shown: true if that is all it was. n: how many of that name
-- were open.
function R:close_skipped(name, n, all)
  local f = self.fold
  local own = region_ends(self.skip_reg, name, n, all)
  if own == nil then
    if f then self:fold_event("c", name, nil, nil, n, all) end
    return true
  end
  self.skip, self.skip_reg, self.fold = nil, nil, nil
  if f then self:end_fold(f) end
  return own                            -- or what it stood in ended: that end tag is still to do
end

function R:close_tag(name)
  -- How many of this name are open? An end tag for none is the page's slip, and ends nothing.
  local n = 0
  local d = self:depths_now()
  local all = d and (d[1] or 0)         -- before this one
  if d and CONTAINS[name] then
    n = d[name] or 0
    if n > 0 then
      d[name] = n - 1
      if MUST_END[name] then d[1] = all - 1 end
    end
  end
  if self.skip and self:close_skipped(name, n, all) then return end
  if self.rec then
    if name == "ul" or not below(self.rec.base, name, n) then return self:record("c", name) end
    self:end_rec()                      -- what the list stands in ends: its own end was left out
  end
  -- A menu or a row laid out started in the page itself: no end tag of a small menu being laid
  -- out after all (R:end_fold) is the end of what they stand in.
  local live = self.replaying == 0
  while live and self.menus > 0 do      -- the menus laid out, from the innermost
    local own = region_ends(self.menu_tags[#self.menu_tags], name, n, all)
    if own == nil then break end
    self:end_capture()                  -- a button or a choice left open in it ends with it
    self.menu_tags[#self.menu_tags] = nil
    self.menus = self.menus - 1
    if own then break end
  end
  if self.rowing then
    local own
    if live then own = region_ends(self.row_reg, name, n, all) end
    if own ~= nil then
      self:row_over()
      self:brk(1)
      if own then return end
    elseif name == "ul" or name == "ol" then
      return                            -- of a list in the row: it was never opened as one
    end
  end
  local f = CLOSE[name]
  if f then return f(self, name) end
  if name == "tr" or name == "table" then self.fresh = false end
  if BLOCK1[name] then self:brk(1)
  elseif BLOCK2[name] then self:brk((name == "p" and #self.lists > 0) and 1 or 2)
  elseif BOLDS[name] then
    if name == "th" then self.fresh = false end
    self.bold = math.max(0, self.bold - 1)
    self:restyle()
  elseif DIMS[name] then
    self.dim = math.max(0, self.dim - 1)
    self:restyle()
  end
end

function OPEN:head() self.in_head = true end
function CLOSE:head() self.in_head = false end
function OPEN:body() self.in_head = false end

function OPEN:title() self.cap, self.cap_kind = {}, "title" end
function CLOSE:title()
  if self.cap_kind ~= "title" then return end
  if not self.title then self.title = cut(squeeze(table.concat(self.cap)), 200) end
  self.cap, self.cap_kind, self.capn = nil, nil, nil
end

function OPEN:base(a)
  if a.href and a.href ~= "" and not self.base then self.base = a.href end
end

-- <meta http-equiv=refresh content="5; url=...">: shown as a link, never followed unasked.
function OPEN:meta(a)
  if (a["http-equiv"] or ""):lower() ~= "refresh" or not a.content then return end
  -- "5; url=/next", "0;/next": what follows the first ; or , (each step here is linear)
  local c = sub(a.content, 1, boundary(a.content, MAX_ADDRESS + 200))
  local at = find(c, "[;,]")
  if not at then return end
  local to = squeeze(sub(c, at + 1))
  to = to:match("^[uU][rR][lL] ?= ?(.*)$") or to
  to = to:gsub("^['\"]", ""):gsub("['\"]$", "")
  if to == "" or #to > MAX_ADDRESS then return end
  local was = self.in_head
  self.in_head = false
  self:brk(1)
  self:words("This page goes on at")
  self.sp = true
  self:set(self.attr, self.sink.link("U" .. to))
  self:words((cut(to, 200):gsub(" ", "%%20")))
  self:set(self.attr, 0)
  self:brk(1)
  self.in_head = was
end

function OPEN:br()
  if self.stray then self:words("") end -- a comma the page itself gave a line
  if self.open_ then self:flush_line() elseif self.started then self.blank = 1 end
end
function OPEN:wbr() end

function OPEN:hr()
  self.fresh = false
  self:brk(1)
  self:start_line()
  self:put(rep("-", self.W - self.lw))
  self:flush_line()
end

local function open_heading(self)
  self:brk(2)
  if #self.heads < MAX_HEADS then self:note(self.heads, #self.heads + 1) end
  self.bold, self.dim = 1, 0            -- a heading starts from a known look
  self:restyle()
end
local function close_heading(self)
  self.bold = 0
  self:restyle()
  self:brk(2)
end
for h in pairs(HEADING) do OPEN[h], CLOSE[h] = open_heading, close_heading end

-- Lists nest to MAX_LISTS; deeper ones are counted (self.deeper) and laid out at that depth.
local function open_list(self, ol)
  self:brk(#self.lists == 0 and 2 or 1)
  if #self.lists >= MAX_LISTS then
    self.deeper = (self.deeper or 0) + 1
  else
    self.lists[#self.lists + 1] = {ol = ol, n = 0}
  end
end
function OPEN:ul() open_list(self, false) end
function OPEN:ol() open_list(self, true) end
local function close_list(self)
  self.fresh = false
  self:flush_line()
  self.bullet = nil
  if (self.deeper or 0) > 0 then
    self.deeper = self.deeper - 1
  else
    self.lists[#self.lists] = nil
  end
  self:brk(#self.lists == 0 and 2 or 1)
end
CLOSE.ul, CLOSE.ol = close_list, close_list

function OPEN:li()
  if self.rowing then return dot(self) end
  self.fresh = false
  self:brk(1)
  local l = self.lists[#self.lists]
  if l and l.ol then
    l.n = l.n + 1
    self.bullet = l.n .. ". "
  else
    self.bullet = "* "
  end
  self:item()
end
function CLOSE:li()
  if self.rowing then return end
  self.fresh = false
  self:brk(1)
end

function OPEN:dt() self.fresh = false self:brk(1) self.dd = false self:item() end
function OPEN:dd() self.fresh = false self:brk(1) self.dd = true self:item() end
function CLOSE:dd() self:brk(1) self.dd = false end
function CLOSE:dl() self:brk(1) self.dd = false end

function OPEN:blockquote() self:brk(2) self.quote = self.quote + 1 end
function CLOSE:blockquote() self:brk(2) self.quote = math.max(0, self.quote - 1) end

function OPEN:pre() self:brk(2) self.pre, self.pre_first = self.pre + 1, true end
function CLOSE:pre() self:brk(2) self.pre, self.cr = math.max(0, self.pre - 1), false end
OPEN.xmp, CLOSE.xmp, OPEN.listing, CLOSE.listing = OPEN.pre, CLOSE.pre, OPEN.pre, CLOSE.pre

function OPEN:td()
  self.fresh = false
  if self.open_ then self.sp = true elseif self.stray then self.stray_sp = true end
  self:item()
end
function CLOSE:td() self.fresh = false end
function OPEN:q() self:add_text('"') end
function CLOSE:q() self:add_text('"') end

local function close_link(self)
  if self.link == 0 then return end
  -- a link with no text: its picture's name, or nothing (a browser shows nothing either)
  if not self.link_text and self.link_img then self:words("[image]") end
  self:set(self.attr, 0)
end

function OPEN:a(a)
  close_link(self)
  if a.name and a.name ~= "" then self:anchor(a.name) end
  local href = a.href and a.href:gsub("%c", ""):gsub("^%s+", "")
  if not href or href == "" or #href > MAX_ADDRESS or href:lower():find("^javascript:") then return end
  self:set(self.attr, self.sink.link("U" .. href))
  self.link_text, self.link_img = false, nil
  -- to the picture's own file (a thumbnail's link): nothing a text browser can show
  local path = href:lower():gsub("[?#].*$", "")
  self.link_pic = find(path, "%.jpe?g$") or find(path, "%.png$") or find(path, "%.gif$") or
                  find(path, "%.svg$") or find(path, "%.webp$")
end
CLOSE.a = close_link

function OPEN:img(a)
  local alt = a.alt and squeeze(a.alt) or ""
  if alt ~= "" then
    local alone = not self.open_ or self.lw == self.lw0
    local shown = self.link > 0 and alt or "[" .. alt .. "]"
    self:add_text(shown)
    -- alone on its line so far, and all of it on this line: see emit()
    if alone and self.open_ and self.lw - self.lw0 == width(shown) then
      self.img_only = {alt = alt, lw = self.lw, keep = self.link > 0 and not self.link_pic}
    end
  elseif self.link > 0 and not self.link_text and a.src then
    self.link_img = true
  end
end

function OPEN:iframe(a)
  local src = a.src and a.src:gsub("%c", "")
  if not src or src == "" or #src > MAX_ADDRESS then return end
  self:brk(1)
  self:set(self.attr, self.sink.link("U" .. src))
  self:words("[frame: " .. cut(squeeze(a.title or src), 60):gsub(" ", "_") .. "]")
  self:set(self.attr, 0)
  self:brk(1)
end

function OPEN:form(a)
  self:end_capture()
  self:brk(1)
  local action = a.action or ""
  if #self.forms >= MAX_FORMS or #action > MAX_ADDRESS then    -- its controls are left out
    self.form = nil
    return
  end
  self.forms[#self.forms + 1] = {action = action, method = (a.method or "get"):lower()}
  self.form = #self.forms
end
function CLOSE:form()
  self:end_capture()
  self.form = nil
  self:brk(1)
end

function OPEN:input(a)
  if self.form and a.disabled == nil then self:input(a) end
end

function OPEN:button(a)
  local t = (a.type or "submit"):lower()
  if not self.form or t ~= "submit" or self.cap then return end
  self.cap, self.cap_kind, self.cap_attrs = {}, "button", a
end
function CLOSE:button()
  if self.cap_kind ~= "button" then return end
  local a, label = self.cap_attrs, squeeze(table.concat(self.cap))
  self.cap, self.cap_kind, self.cap_attrs, self.capn = nil, nil, nil, nil
  if not self.form then return end
  if label == "" then label = squeeze(a.value or "") end
  if label == "" then label = "Submit" end
  local n = self:control{kind = "submit", name = a.name, value = a.value or ""}
  if n then self:control_span(n, "", "[ " .. cut(label, 40) .. " ]", "") end
end

function OPEN:select(a)
  if self.cap then return end
  self.cap, self.cap_kind = {}, "select"
  self.sel = {kind = "select", name = a.name, labels = {}, values = {}, at = 1}
end
function OPEN:option(a)
  if self.cap_kind ~= "select" then return end
  self:end_option()
  self.cap, self.capn = {}, nil
  self.opt = {value = a.value, selected = a.selected ~= nil, label = a.label}
end
function CLOSE:option()
  if self.cap_kind == "select" then self:end_option() end
end
function CLOSE:select()
  if self.cap_kind ~= "select" then return end
  self:end_option()
  local sel = self.sel
  self.cap, self.cap_kind, self.sel, self.capn = nil, nil, nil, nil
  if not self.form or #sel.labels == 0 then return end
  local w = 3
  for _, l in ipairs(sel.labels) do w = math.max(w, width(l)) end
  local n = self:control(sel)
  if n then self:control_span(n, "[", rep("_", math.min(w, self:field_width(30))), "]") end
end

function OPEN:textarea(a)
  if self.cap then return end
  self.cap, self.cap_kind, self.cap_attrs = {}, "textarea", a
end
function CLOSE:textarea()
  if self.cap_kind ~= "textarea" then return end
  local a, value = self.cap_attrs, table.concat(self.cap):gsub("^\r?\n", "")
  self.cap, self.cap_kind, self.cap_attrs, self.capn = nil, nil, nil, nil
  if not self.form then return end
  local n = self:control{kind = "text", name = a.name, value = value}
  if n then self:control_span(n, "[", rep("_", self:field_width(30)), "]") end
end

-- A button's or a select's label that was being collected ends here (its form ends, or the
-- page): the control is made of what there is. `drop`: it is given up instead.
function R:end_capture(drop)
  local kind = self.cap_kind
  if not kind then return end
  if drop or kind == "title" then
    self.cap, self.cap_kind, self.cap_attrs, self.sel, self.opt, self.capn = nil, nil, nil, nil, nil, nil
  else
    CLOSE[kind](self)
  end
end

-- --- menus folded away ---------------------------------------------------------------------------

-- The line that stands for menu n, and opens or folds it.
function R:fold_line(n, sign, label, links, ids, forms)
  self:brk(1)
  local link = self.sink.link("F" .. n)
  self.folds[n] = {link = link}
  self:note(self.folds[n], "line")
  for _, id in ipairs(ids or {}) do self:anchor(id) end   -- places inside it: its line
  self:set(self.attr, link)
  local what = (links or 0) > 0 and (links .. " links") or nil
  if forms then what = (what and what .. ", " or "") .. "a form" end
  self:words(sign .. " " .. (label or "Menu") .. (what and (" (" .. what .. ")") or ""))
  self:set(self.attr, 0)
  self:brk(1)
end

-- Something inside a folded menu: its links are counted, a heading names it if nothing else
-- did, and while it is small it is kept, to be laid out after all.
function R:fold_event(kind, name, a, selfclosed, n, all)
  local f = self.fold
  local h = f.hid                       -- something hidden in it: as when the menu is laid out,
  if h then                             -- nothing in that counts
    if kind == "o" then
      if not selfclosed then region_more(h, name, all) end
    elseif kind == "c" and region_ends(h, name, n, all) ~= nil then
      f.hid = nil
    end
  elseif kind == "o" and (hidden(name, a) or (DROP[name] and not selfclosed)) then
    f.hid = {name, 1, self:open_now()}
  elseif kind == "o" then
    if name == "a" and a and a.href and a.href ~= "" then f.links = f.links + 1 end
    if HEADING[name] and not f.label then f.naming = true end
    if HEADING[name] or name == "button" then f.quiet = (f.quiet or 0) + 1 end
    if name == "form" then f.form_a, f.forms = a or {}, (f.forms or 0) + 1 end
    if a and a.id and a.id ~= "" and #a.id <= 64 then
      f.ids = f.ids or {}
      if #f.ids < FOLD_IDS then f.ids[#f.ids + 1] = a.id end
    end
  elseif kind == "c" then
    if (HEADING[name] or name == "button") and (f.quiet or 0) > 0 then f.quiet = f.quiet - 1 end
    if name == "form" then f.form_a = nil end
  elseif find(name, "%S") then
    if f.naming then f.label, f.naming = cut(squeeze(name), 40), nil end
    if (f.quiet or 0) == 0 then f.said = true end   -- text of its own, not a title or a button's
  end
  local ev = f.ev
  if ev then
    f.bytes = f.bytes + (kind == "t" and #name or 0)
    if a then
      for k, v in pairs(a) do f.bytes = f.bytes + #k + #tostring(v) end
    end
    if #ev >= FOLD_EVENTS or f.links > FOLD_LINKS or f.bytes > FOLD_BYTES or
       (kind == "o" and (is_menu(name, a) or name == "table")) then
      f.ev = nil
    else
      ev[#ev + 1] = {kind, name, a}
    end
  end
end

function R:feed(e)
  if e[1] == "o" then return self:open_tag(e[2], e[3], e[4]) end
  if e[1] == "c" then return self:close_tag(e[2]) end
  return self:add_text(e[2])
end

local function item_ok(r)
  return r.links == 1 and r.cols >= 1 and r.cols <= ITEM_COLUMNS
end

-- A list held back and never closed is laid out, and ends: a row if it is one so far.
function R:end_rec()
  while self.rec do
    local r = self.rec
    self.rec = nil
    if r.items >= 2 and r.depth == 1 and (not r.in_li or item_ok(r)) then
      self:replay(r, "open")
      self:brk(1)
    else
      local open = #self.lists + (self.deeper or 0)
      self:replay(r, false)
      while not self.rec and not self.rowing and #self.lists + (self.deeper or 0) > open do
        CLOSE.ul(self)
      end
    end
  end
end

-- What was folded away has ended.
function R:end_fold(f)
  if not f.ev then                      -- much in it: a line that opens it
    self:fold_line(f.n, "[+]", f.label, f.links, f.ids, f.forms)
    -- a form left open in it is open after it, as it is when the menu is laid out
    if f.form_a and not self.form then self:dispatch("form", f.form_a) end
    return
  end
  -- nothing in it but a title and buttons that do nothing here: no line for that
  if f.links == 0 and not f.said and not f.forms then return end
  self:brk(1)                           -- little: as it is
  if self.replaying == 0 then self.fold_depths = {} end
  local around = self.fold_n
  self.fold_n = f.n                     -- its controls are this menu's, as when it is open
  self.replaying = self.replaying + 1
  for _, e in ipairs(f.ev) do self:feed(e) end
  self.replaying = self.replaying - 1
  self:end_capture()                    -- a button or a choice left open in it ends with it
  self.fold_n = around
  if self.replaying == 0 then self.fold_depths = nil end
  self:end_rec()                        -- a list left open in it ends with it,
  self.skip, self.skip_reg = nil, nil   -- and so does what was hidden in it
  return self:brk(1)
end

-- --- lists that are a row of links ---------------------------------------------------------------

local IN_ITEM = {a = true, span = true, b = true, i = true, em = true, strong = true, small = true,
                 bdi = true, sup = true, sub = true, abbr = true, code = true, cite = true, u = true,
                 font = true, wbr = true, li = true}

-- A <ul> is held back until it ends or shows it is no row of short links; then it is laid out.
function R:record(kind, name, a, selfclosed)
  if kind == "c" and CONTAINS[name] and name ~= "ul" then return end   -- for nothing open (R:close_tag)
  local r = self.rec
  local ev = r.ev
  ev[#ev + 1] = {kind, name, a, selfclosed}
  r.bytes = r.bytes + 16 + (kind == "t" and #name or 0)
  if a then
    for k, v in pairs(a) do r.bytes = r.bytes + #k + #tostring(v) end
  end
  local bad = #ev > REC_EVENTS or r.bytes > REC_BYTES
  if kind == "o" then
    if name == "ul" then
      r.depth = r.depth + 1
      bad = bad or r.depth > 1
    elseif name == "li" then
      bad = bad or (r.in_li and not item_ok(r))
      if not bad and r.items >= ROW_FOLD then return self:long_row(r) end
      r.in_li, r.in_a, r.links, r.cols, r.items = true, false, 0, 0, r.items + 1
    elseif name == "a" then
      bad = bad or not r.in_li or not (a and a.href and a.href ~= "")
      r.in_a, r.links = true, (r.links or 0) + 1
    elseif not IN_ITEM[name] then
      bad = true
    end
    bad = bad or (name ~= "ul" and (is_menu(name, a) or hidden(name, a)))
  elseif kind == "c" then
    if name == "ul" then
      self.rec = nil
      bad = bad or (r.in_li and not item_ok(r))
      return self:replay(r, not bad and r.items >= 2)
    elseif name == "li" then
      bad = bad or not r.in_li or not item_ok(r)
      r.in_li = false
    elseif name == "a" then
      r.in_a = false
    end
  elseif find(name, "%S") then
    if r.in_a and r.in_li then
      r.cols = r.cols + width(squeeze(name))
      if r.items == 1 and not r.first then r.first = cut(squeeze(name), 24) .. ", ..." end
    else
      bad = true
    end
  end
  if bad then
    self.rec = nil
    return self:replay(r, false)
  end
end

-- What was held back is laid out: as it came, or (row: the list is whole, "open": it goes on) as
-- a run of text.
function R:replay(r, row)
  local ev = r.ev
  self.replaying = self.replaying + 1   -- seen once already: R:open_tag
  if not row then
    self.rec_bypass = true              -- the list's own tag isn't held back again
    for i = 1, #ev do self:feed(ev[i]) end
    self.replaying = self.replaying - 1
    return
  end
  self:brk(1)
  local own = ev[1][3]
  -- a menu-list held back (in a form, R:open_tag) is counted here: its tag isn't laid out as one
  if is_menu("ul", own) then self.nfold = self.nfold + 1 end
  if own and own.id and own.id ~= "" then self:anchor(own.id) end
  local first = true
  for i = 2, row == "open" and #ev or #ev - 1 do
    local e = ev[i]
    if e[2] ~= "li" or e[1] == "t" then
      self:feed(e)
    elseif e[1] == "o" then
      if not first then dot(self) end
      first = false
      if e[3] and e[3].id and e[3].id ~= "" then self:anchor(e[3].id) end
    end
  end
  self.replaying = self.replaying - 1
  if row ~= "open" then self:brk(1) end
end

-- A list with ROW_FOLD items that are each one short link starts one more: it is taken for a
-- row of links whatever follows (lists inside it too), so that no more of it need be held back.
-- Outside a menu it is a menu by another name: a line, unless it is to be laid out. Nothing in
-- it but a menu takes a number of its own, so that the numbers are the same folded or not.
function R:long_row(r)
  self.rec = nil
  local n
  if self.menus == 0 and self.nfold < MAX_FOLDS and not self.form then   -- R:open_tag on forms
    self.nfold = self.nfold + 1
    n = self.nfold
    if not (self.unfold == true or (self.unfold and self.unfold[n])) then
      self:skip_from("ul", r.base)
      self.fold = {n = n, label = r.first, links = r.items, bytes = 0, row = true}
      return
    end
    self:fold_line(n, "[-]", r.first)
  end
  self:replay(r, "open")
  self.rowing, self.row_reg, self.row_n = true, {"ul", 1, r.base}, n
end

function R:finish()
  while self.rec or self.fold do        -- a list or a menu never closed, one in the other too
    self:end_rec()
    local f = self.fold
    if f then
      self.skip, self.skip_reg, self.fold = nil, nil, nil
      self:end_fold(f)
    end
  end
  self:end_capture()
  close_link(self)
  self:flush_line()
  self:settle(math.max(1, self.nlines))  -- places with no text after them: the last line
  self:release()
end

return render
