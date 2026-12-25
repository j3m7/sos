-- tui's tests under plain Lua 5.5: lua tests/tui.lua (from the repository's top directory). A fake
-- screen stands in for sos.screen: it keeps the rows as text, and its keys come from a list.
package.path = "tui/?.lua;" .. package.path
local tui = require("tui")

local passed, failed = 0, 0
local function ok(cond, what)
  if cond then passed = passed + 1 else failed = failed + 1 print("FAIL  " .. what) end
end

-- A fake sos.screen: rows as plain text and as attribute marks, keys from a queue.
local function fake(rows, cols, keys)
  local s = {rows = rows, cols = cols, text = {}, attrs = {}, sent = 0, flushes = 0,
             keys = keys or {}, cur = nil}
  function s:size() return self.rows, self.cols end
  function s:row(r, spans)
    self.sent = self.sent + 1
    if type(spans) ~= "table" then spans = {spans} end
    local t, a = {}, {}
    for _, item in ipairs(spans) do
      local text, attr = item, nil
      if type(item) == "table" then text, attr = item[1], item[2] end
      t[#t + 1] = text
      a[#a + 1] = attr and ("<" .. attr .. ">" .. text) or text
    end
    self.text[r] = table.concat(t)
    self.attrs[r] = table.concat(a)
  end
  function s:cursor(r, c) self.cur = r and {r, c} or nil end
  function s:flush() self.flushes = self.flushes + 1 return true end
  function s:key()
    local k = table.remove(self.keys, 1)
    if k == nil then error("no more keys") end
    if type(k) == "table" then self.rows, self.cols = k[1], k[2] return "resize" end
    return k
  end
  function s:close() self.closed = true end
  return s
end

-- text
ok(tui.width("abc") == 3 and tui.width("é") == 1 and tui.width("中文") == 4, "widths")
ok(tui.width("e\u{301}") == 1, "a combining mark takes no column")
ok(tui.cut("abcdef", 3) == "abc" and select(2, tui.cut("中文x", 3)) == 2, "cut stops before a wide character that doesn't fit")
ok(tui.fit("ab", 4) == "ab  " and tui.fit("ab", 4, "r") == "  ab" and tui.fit("ab", 5, "c") == " ab  ", "fit pads")
ok(tui.fit("abcdef", 3) == "abc" and tui.fit(1.5, 4, "r") == " 1.5", "fit cuts, and takes numbers")
ok(tui.drop("中文", 1) == " 文" and tui.drop("abc", 2) == "c", "drop")

ok(tui.width("a\xff\xc3b") == 4 and tui.cut("a\xffb", 2) == "a\xff", "invalid UTF-8 counts a byte a column")
ok(tui.width("\xe4\xb8") == 2 and tui.drop("\xe2\x94\x80x", 1) == "x", "a character cut short; drop past one")
ok(tui.width("\u{2500}\u{2500}") == 2 and tui.width("\u{2500}\u{2500}") == 2, "a width kept is the same")
ok(tui.cut("\u{2502}ab", 3) == "\u{2502}ab" and tui.cut("\u{2502}ab", 2) == "\u{2502}a", "cut past ASCII")

-- the canvas against cells: random pieces over each other, each column's character and attributes
do
  local rows, cols = 1, 30
  local got = {}
  local scr = {}
  function scr:size() return rows, cols end
  function scr:row(_, spans)
    if type(spans) ~= "table" then spans = {spans} end
    local t = {}
    for _, it in ipairs(spans) do
      local text, attr = it, "-"
      if type(it) == "table" then text, attr = it[1], it[2] end
      for _, ch in utf8.codes(text) do t[#t + 1] = utf8.char(ch) .. attr end
    end
    got = t
  end
  function scr:cursor() end
  function scr:flush() return true end
  local c = tui.canvas(scr)
  local seed, bad = 7, 0
  local function rnd(n) seed = (seed * 1103515245 + 12345) % 2147483648 return seed % n + 1 end
  local letters = {"a", "b", "\u{2500}", "é", "c"}
  for _ = 1, 300 do
    c:begin()
    local cells = {}
    for _ = 1, rnd(6) do
      local col, len = rnd(cols + 4) - 3, rnd(12)
      local attr = ({"bold", "dim", false})[rnd(3)] or nil
      local t = {}
      for k = 1, len do t[k] = letters[rnd(#letters)] end
      local text = table.concat(t)
      c:put(1, col, text, attr)
      local k = 0
      for _, ch in utf8.codes(text) do
        local at = col + k
        if at >= 1 and at <= cols then cells[at] = utf8.char(ch) .. (attr or "-") end
        k = k + 1
      end
    end
    c.sent = {}
    c:show()
    local want = {}
    local last = 0
    for k = 1, cols do if cells[k] then last = k end end
    for k = 1, last do want[k] = cells[k] or " -" end
    if table.concat(want, "|") ~= table.concat(got, "|") then bad = bad + 1 end
  end
  ok(bad == 0, "pieces over each other, in any order, against cells (" .. bad .. " of 300 wrong)")
end

-- the canvas
do
  local s = fake(5, 20)
  local c = tui.canvas(s)
  c:put(1, 3, "hello")
  c:put(1, 10, "world", "bold")
  c:put(2, 1, "0123456789", nil)
  c:put(2, 5, "XY", "reverse")              -- over the earlier piece
  c:put(3, 18, "overflow")                  -- cut at the right edge
  c:cursor(1, 4)
  c:show()
  ok(s.text[1] == "  hello  world", "pieces at columns, gaps filled")
  ok(s.attrs[1] == "  hello  <bold>world", "a piece keeps its attributes")
  ok(s.text[2] == "0123XY6789", "a later piece over an earlier one")
  ok(s.text[3] == string.rep(" ", 17) .. "ove", "cut at the right edge")
  ok(s.cur[1] == 1 and s.cur[2] == 4, "the cursor")
  local sent = s.sent
  c:begin()
  c:put(1, 3, "hello")
  c:put(1, 10, "world", "bold")
  c:put(2, 1, "0123456789", nil)
  c:put(2, 5, "XY", "reverse")
  c:put(3, 18, "overflow")
  c:show()
  ok(s.sent == sent, "an unchanged frame sends no rows")
  c:begin()
  c:put(1, 3, "hello")
  c:show()
  ok(s.text[1] == "  hello" and s.text[2] == "" and s.cur == nil, "rows not drawn are blank; the cursor hidden")
  s.rows, s.cols = 3, 10
  c:resize()
  c:begin()
  c:put(1, 1, "x")
  c:show()
  ok(c.rows == 3 and c.cols == 10 and s.text[1] == "x", "a resize lays out again")
end

-- the line editor
do
  local e = tui.lineedit("abc")
  ok(e.pos == 3, "the cursor starts at the end")
  e:key("left") e:key("left") e:key("X")
  ok(e:text() == "aXbc" and e.pos == 2, "typing inserts at the cursor")
  e:key("backspace")
  ok(e:text() == "abc" and e.pos == 1, "backspace")
  e:key("delete")
  ok(e:text() == "ac", "delete")
  e:key("home") e:key("é")
  ok(e:text() == "éac" and e.pos == 1, "home, a character past ASCII")
  e:key("C-k")
  ok(e:text() == "é", "C-k cuts to the end")
  ok(e:key("enter") == "enter" and e:key("esc") == "cancel" and e:key("tab") == false, "the ends")
  e:set("one two.three")
  e:key("C-left")
  ok(e.pos == 4, "a word left")
  e:key("C-u")
  ok(e:text() == "two.three" and e.pos == 0, "C-u cuts to the start")
  -- scrolling: the cursor always shows
  local s = fake(3, 30)
  local c = tui.canvas(s)
  e:set(string.rep("x", 20) .. "END")
  e:draw(c, 1, 1, 10)
  c:show()
  ok(s.text[1]:sub(-4, -2) == "END" and s.cur[2] <= 10, "a long line scrolls to the cursor")
end

-- the list
do
  local picked
  local l = tui.list{count = 30, item = function(i) return "item " .. i end,
                     enter = function(i) picked = i end}
  local s = fake(12, 20)
  local c = tui.canvas(s)
  l:draw(c, 1, 1, 5, 20, true)
  c:show()
  ok(s.attrs[1] == "<reverse>item 1              ", "the selection in reverse when focused")
  for _ = 1, 7 do l:key("down") end
  c:begin() l:draw(c, 1, 1, 5, 20, true) c:show()
  ok(l.sel == 8 and l.top == 4 and s.text[5]:match("^item 8"), "it scrolls with the selection")
  l:key("end")
  ok(l.sel == 30, "end")
  l:key("enter")
  ok(picked == 30, "enter picks")
  ok(l:key("x") == false, "other keys are not its")
end

-- the grid
do
  local data = {{a = 1, b = 2}, {a = 3, b = 4}}
  local cleared
  local g = tui.grid{
    columns = {{title = "#", width = 2, edit = false}, {title = "a", width = 5, key = "a", align = "r"},
               {title = "b", width = 5, key = "b", align = "r"}},
    count = function() return #data end,
    cell = function(r, col)
      if not col.key then return tostring(r) end
      return tostring(data[r][col.key]), col.key == "b" and "dim" or nil
    end,
    edit = function(r, col, text)
      local v = tonumber(text)
      if not v then return nil, "not a number" end
      data[r][col.key] = v
      return true
    end,
    clear = function(r, col) cleared = {r, col.key} return true end,
  }
  ok(g.col == 2, "the cursor starts on the first editable column")
  local s = fake(6, 30)
  local c = tui.canvas(s)
  g:draw(c, 1, 1, 4, 30, true)
  c:show()
  ok(s.text[1] == "#      a     b", "the titles")
  ok(s.attrs[2]:match("<reverse>    1") and s.attrs[2]:match("<dim>    2"), "the cell under the cursor, a dim cell")
  g:key("enter")
  ok(g.editing and g.editing:text() == "1", "Enter edits the value shown")
  g:key("backspace") g:key("7") g:key("enter")
  ok(data[1].a == 7 and not g.editing, "Enter keeps the value")
  g:key("9")
  ok(g.editing and g.editing:text() == "9", "typing over a cell starts editing it")
  g:key("x")
  local used, why = g:key("enter")
  ok(used and why == "not a number" and g.editing, "a refused value says why and stays in the editor")
  g:key("esc")
  ok(not g.editing and data[1].a == 7, "Esc drops the edit")
  g:key("right")
  ok(g.col == 3, "right moves to the next editable column")
  ok(g:key("right") == true and g.col == 3, "and stops at the last")
  g:key("left") g:key("left")
  ok(g.col == 2, "left stops at the first editable column")
  g:key("down")
  g:key("delete")
  ok(cleared and cleared[1] == 2 and cleared[2] == "a", "Delete clears a cell")
  g:key("enter") g:key("C-u") g:key("5") g:key("up")
  ok(data[2].a == 5 and g.row == 1, "up keeps the value and moves")
  ok(g:key("q") == false, "other keys are not its")
end

-- the application
do
  local log = {}
  local l = tui.list{count = 3, item = function(i) return "row " .. i end}
  local g = tui.grid{columns = {{title = "v", width = 4, key = "v"}}, count = 1,
                     cell = function() return "x" end, edit = function() return true end}
  local app
  app = tui.app{
    panes = {{widget = l, place = function() return 1, 1, 3, 10 end},
             {widget = g, place = function() return 1, 12, 3, 10 end}},
    draw = function(_, c) c:put(5, 1, "footer") end,
    key = function(a, k)
      log[#log + 1] = k
      if k == "r" then log.answer = a:ask("name: ", "old") end
      if k == "Q" then log.sure = a:confirm("sure?") end
      if k == "m" then a:message("hello there") end
      if k == "q" then a:quit() end
    end,
  }
  local s = fake(6, 30, {"down", "tab", "x", "m", {8, 40}, "r", "C-u", "n", "e", "w", "enter",
                         "Q", "z", "y", "q"})
  app:run(s)
  ok(l.sel == 2, "keys go to the focused pane")
  ok(app.focus == 2, "Tab moves the focus")
  ok(log[1] == "x" or log[1] == "m", "keys no pane takes go to the app")
  ok(log.answer == "new", "ask: a line typed on the message row")
  ok(log.sure == true, "confirm: y")
  ok(s.rows == 8 and app.canvas.rows == 8 and app.canvas.cols == 40, "a resize reaches the canvas")
  ok(s.text[5] == "footer", "the app's own drawing")
  ok(log[#log] == "q" and app.done, "quit ends the loop")
end

-- tui.run closes the screen when the function fails
do
  local s = fake(4, 10)
  local opened = tui.open
  tui.open = function() return s end
  local okr, err = pcall(tui.run, function() error("boom", 0) end)
  tui.open = opened
  ok(not okr and err == "boom" and s.closed, "run closes the screen, then raises")
end

-- the grid: an edit from the full value, choices stepped, spilling at the edges
do
  local vals = {{v = 0.123456, side = "le"}, {v = 2, side = "qc"}}
  local got
  local g = tui.grid{
    columns = {{title = "v", width = 5, key = "v"}, {title = "side", width = 4, key = "side", choices = {"le", "qc", "te"}}},
    count = 2, spill = true,
    cell = function(r, col) return col.key == "v" and ("%.2f"):format(vals[r].v) or vals[r].side end,
    value = function(r, col) return col.key == "v" and tostring(vals[r].v) or nil end,
    edit = function(r, col, text)
      got = text
      vals[r][col.key] = col.key == "v" and tonumber(text) or text
      return true
    end,
  }
  g:key("enter")
  ok(g.editing:text() == "0.123456", "an edit starts from value(), not the rounded cell")
  g:key("enter")
  ok(vals[1].v == 0.123456, "and Enter keeps it whole")
  ok(g:key("up") == false, "spill: Up on the first row isn't used")
  g:key("right")
  ok(g:key("enter") and vals[1].side == "qc" and got == "qc", "Enter steps a choice")
  g:key(" ")
  g:key(" ")
  ok(vals[1].side == "le", "Space steps it too, round to the first")
  g:key("down")
  ok(g.row == 2 and g:key("down") == false, "spill: Down on the last row isn't used")
end

print(("%d passed, %d failed"):format(passed, failed))
os.exit(failed == 0 and 0 or 1)
