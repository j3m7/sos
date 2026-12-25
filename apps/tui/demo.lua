-- tui's demo: a small wing editor, to try the widgets on SOS and on a workstation.
--   lua tui/demo.lua           (a workstation)
--   lua apps/tui/demo.lua     (SOS)
if not (rawget(_G, "sos") and sos.screen) then
  local dir = arg and arg[0] and arg[0]:match("^(.*)/[^/]*$") or "."
  package.path = dir .. "/?.lua;" .. package.path
end
local tui = require("tui")

local surfaces = {
  {name = "wing", root = 0.30, panels = {{span = 0.25, chord = 0.24, sweep = 20},
                                         {span = 0.35, chord = 0.15, sweep = 20}}},
  {name = "fin", root = 0.12, panels = {{span = 0.10, chord = 0.07, sweep = 35}}},
}
local cur = 1
local modified = false

local function surf() return surfaces[cur] end

-- Area, span and MAC of one side, from trapezoids; the mirrored wing doubles area and span.
local function derive(s)
  local area, mac_num, span, c0 = 0, 0, 0, s.root
  for _, p in ipairs(s.panels) do
    local c1 = p.chord
    area = area + p.span * (c0 + c1) / 2
    mac_num = mac_num + p.span * (c0 * c0 + c0 * c1 + c1 * c1) / 3
    span = span + p.span
    c0 = c1
  end
  local mac = area > 0 and mac_num / area or 0
  return {area = 2 * area, span = 2 * span, mac = mac,
          ar = area > 0 and (2 * span) ^ 2 / (2 * area) or 0,
          taper = s.root > 0 and c0 / s.root or 0}
end

local columns = {
  {title = "#", width = 2, align = "r", edit = false, key = "n"},
  {title = "span", width = 7, align = "r", key = "span"},
  {title = "chord", width = 7, align = "r", key = "chord"},
  {title = "sweep", width = 6, align = "r", key = "sweep"},
}

local grid = tui.grid{
  columns = columns,
  count = function() return #surf().panels end,
  cell = function(row, col)
    local p = surf().panels[row]
    if col.key == "n" then return tostring(row) end
    return string.format(col.key == "sweep" and "%.1f" or "%.3f", p[col.key])
  end,
  edit = function(row, col, text)
    local v = tonumber(text)
    if not v then return nil, "'" .. text .. "' isn't a number" end
    if col.key ~= "sweep" and v <= 0 then return nil, col.key .. " must be more than 0" end
    surf().panels[row][col.key] = v
    modified = true
    return true
  end,
}

local list = tui.list{
  count = function() return #surfaces end,
  item = function(i) return (i == cur and "> " or "  ") .. surfaces[i].name end,
  enter = function(i) cur = i grid.row = 1 end,
}

local app = tui.app{
  panes = {
    {widget = list, place = function(rows) return 3, 2, rows - 8, 12 end},
    {widget = grid, place = function(rows, cols) return 5, 17, rows - 10, cols - 18 end},
  },
  draw = function(_, c)
    c:fill(1, 1, c.cols, "reverse")
    c:put(1, 2, "tui demo", "reverse bold")
    c:put(1, c.cols - 9, modified and "modified" or "", "reverse")
    c:put(2, 2, "SURFACES", "dim")
    for r = 2, c.rows - 5 do c:put(r, 15, "\u{2502}", "dim") end
    local s = surf()
    c:put(3, 17, s.name, "bold")
    c:put(3, 17 + #s.name + 2, string.format("root chord %.3f", s.root))
    local d = derive(s)
    c:fill(c.rows - 4, 1, c.cols, "dim", "\u{2500}")
    c:put(c.rows - 3, 2, string.format("%s: span %.3f  area %.4f  AR %.2f  taper %.2f  MAC %.3f",
      s.name, d.span, d.area, d.ar, d.taper, d.mac))
    c:put(c.rows - 1, 2, "\u{2190}\u{2192}\u{2191}\u{2193} move  Enter edit  a add  d delete  " ..
      "r rename  Tab pane  q quit", "dim")
  end,
  key = function(a, k)
    if k == "q" then
      if not modified or a:confirm("quit without saving?") then a:quit() end
    elseif k == "a" then
      local ps = surf().panels
      local last = ps[#ps]
      ps[#ps + 1] = {span = 0.1, chord = last and last.chord or surf().root, sweep = 0}
      grid.row = #ps
      modified = true
    elseif k == "d" then
      local ps = surf().panels
      if #ps > 1 then table.remove(ps, grid.row) modified = true
      else a:message("a surface keeps one panel at least") end
    elseif k == "r" then
      local name = a:ask("rename to: ", surf().name)
      if name and name ~= "" then surf().name = name modified = true end
    end
  end,
}

local ok, why = tui.run(function(scr) app:run(scr) end)
if ok == nil and why then print("tui demo: " .. why) end
