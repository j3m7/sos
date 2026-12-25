-- A configuration as a 3D page for a browser (geom/DESIGN.md §12b): the surfaces' sections placed
-- as §3a says, in one HTML file with its own viewer (viewpage.lua), nothing fetched from elsewhere.
--   M.write(cfg, stations [, path]) -> where, url path or nil, notes | nil, why
-- On the board the file is ~/public_html/<configuration>.html, which SOS's httpd serves as
-- /~<user>/<configuration>.html; on a workstation it goes beside the configuration's file.
-- Airfoils come from the database (../airfoils) and NACA sections and splines from ../foil.
local config = require("config")
local files = require("fs")
local shape = require("shape")
local M = {}
local sin, cos, rad, pi = math.sin, math.cos, math.rad, math.pi

M.NX = 24                                -- chordwise steps on each side, cosine-spaced
M.MARK = "<!-- geom 3D view -->"         -- a page without it isn't geom's to replace

-- Sections ----------------------------------------------------------------------------------------

local function coordinates(name)
  local digits = name:match("^naca(%d+)$")
  if digits then
    local ok, naca = pcall(require, "naca")
    if not ok then return nil, "foil isn't installed, which makes the NACA sections" end
    local x, y, n = naca.section(digits)
    if not x then return nil, tostring(y) end
    return x, y, n
  end
  local ok, airfoil = pcall(require, "airfoil")
  if not ok then return nil, "the airfoil database isn't installed" end
  local a, why = airfoil.load(name)
  if not a then return nil, why end
  return a.x, a.y, a.n
end

-- A named airfoil, normalised (§3a), at M.NX + 1 chord fractions: {up, lo}, each from 0, the
-- leading edge, to NX; or nil and why.
function M.section(name)
  local NX = M.NX
  local up, lo = {}, {}
  if name == "flat" then
    for j = 0, NX do up[j], lo[j] = 0, 0 end
    return {up, lo}
  end
  local x, y, n = coordinates(name)
  if not x then return nil, y end
  local ok, spline = pcall(require, "spline")
  if not ok then return nil, "foil isn't installed, which splines the sections" end
  local lefind = require("panel").lefind
  local s, xp, yp = {}, {}, {}
  spline.scalc(x, y, s, n)
  spline.segspl(x, xp, s, n)
  spline.segspl(y, yp, s, n)
  local sle = lefind(x, xp, y, yp, s, n)
  local xle, yle = spline.seval(sle, x, xp, s, n), spline.seval(sle, y, yp, s, n)
  local dx, dy = 0.5 * (x[1] + x[n]) - xle, 0.5 * (y[1] + y[n]) - yle
  local c2 = dx * dx + dy * dy
  if not (c2 > 0) then return nil, "no chord" end
  local function at(ss)
    local px, py = spline.seval(ss, x, xp, s, n) - xle, spline.seval(ss, y, yp, s, n) - yle
    return (px * dx + py * dy) / c2, (py * dx - px * dy) / c2
  end
  for side, out in ipairs({up, lo}) do
    local send = side == 1 and s[1] or s[n]
    out[0] = 0
    for j = 1, NX - 1 do
      local xi = 0.5 * (1 - cos(pi * j / NX))
      local a, b = sle, send
      for _ = 1, 22 do
        local m = 0.5 * (a + b)
        if at(m) < xi then a = m else b = m end
      end
      local _, zeta = at(0.5 * (a + b))
      out[j] = zeta
    end
    local _, zeta = at(send)
    out[NX] = zeta
  end
  return {up, lo}
end

-- The section of a station: its airfoils blended, upper with upper and lower with lower.
local function blended(af, cache, note)
  local NX = M.NX
  local up, lo = {}, {}
  for j = 0, NX do up[j], lo[j] = 0, 0 end
  for _, e in ipairs(af or {}) do
    local name = e[1]
    if cache[name] == nil then
      local sec, why = M.section(name)
      if not sec then note(name .. " is drawn flat: " .. why) end
      cache[name] = sec or false
    end
    local sec = cache[name]
    if sec then
      for j = 0, NX do
        up[j] = up[j] + e[2] * sec[1][j]
        lo[j] = lo[j] + e[2] * sec[2][j]
      end
    end
  end
  return up, lo
end

-- One station's points {x, y, z, x, y, z, ...}: from the trailing edge over the upper side to the
-- leading edge, and back along the lower: 2 NX + 1 of them (§3a's placement).
function M.rib(t, up, lo, inverted)
  local NX, out = M.NX, {}
  local st, ct = sin(rad(t.theta)), cos(rad(t.theta))
  local function put(j, zeta)
    if inverted then zeta = -zeta end
    local a, h = (0.5 * (1 - cos(pi * j / NX)) - 0.25) * t.c, zeta * t.c
    local along, across = a * ct + h * st, (t.m or 1) * (h * ct - a * st)
    local n = #out
    out[n + 1], out[n + 2], out[n + 3] = t.x + along, t.y - across * t.ez, t.z + across * t.ey
  end
  for j = NX, 0, -1 do put(j, up[j]) end
  for j = 1, NX do put(j, lo[j]) end
  return out
end

-- The page's data --------------------------------------------------------------------------------

-- A JSON string that is also safe inside <script>.
local function quote(s)
  return '"' .. s:gsub('[%c"\\<>&\u{7f}]', function(c) return ("\\u%04x"):format(c:byte()) end) .. '"'
end

local function numbers(t, fmt)
  local out = {}
  for i, v in ipairs(t) do
    v = fmt:format(v)
    out[i] = v:match("^%-?0%.?0*$") and "0" or v
  end
  return "[" .. table.concat(out, ",") .. "]"
end

-- The model as JSON, and the notes on what isn't drawn as given; or nil and why.
function M.model(cfg, S)
  local notes, seen, cache, surfaces = {}, {}, {}, {}
  local function note(text)
    if not seen[text] then seen[text] = true notes[#notes + 1] = text end
  end
  for _, s in ipairs(cfg.surfaces) do
    local r = S[s.name]
    if r.err then
      note(s.name .. " is not drawn: " .. r.err)
    elseif #s.panels > 0 then
      if not r.st[0].af then note(s.name .. " is drawn flat: no airfoil at the root") end
      local ribs, along, foils = {}, {}, {}
      for k = 0, #s.panels do
        local t = r.st[k]
        local up, lo = blended(t.af, cache, note)
        ribs[k + 1] = numbers(M.rib(t, up, lo, config.inverted(s)), "%.5f")
        along[k + 1] = t.s
        foils[k + 1] = quote(shape.airfoil_text(t.af))
      end
      local controls = {}
      for _, c in ipairs(s.controls or {}) do
        controls[#controls + 1] = ('{"name":%s,"eta":%s,"cf":%s}'):format(quote(c.name),
          numbers(c.eta, "%.6g"), numbers({c.cf[1], c.cf[2] or c.cf[1]}, "%.6g"))
      end
      local f = shape.figures(cfg, S, s.name)
      surfaces[#surfaces + 1] = ('{"name":%s,"mirror":%s,"span":%.5g,"area":%.5g,"ar":%.4g,"s":%s,'
        .. '"foils":[%s],"controls":[%s],\n"ribs":[%s]}'):format(quote(s.name),
        tostring(config.mirrored(s)), f.bspan, f.barea, f.ar or 0, numbers(along, "%.6g"),
        table.concat(foils, ","), table.concat(controls, ","), table.concat(ribs, ",\n"))
    end
  end
  if #surfaces == 0 then return nil, notes[1] or "no surface has a panel" end
  local quoted = {}
  for i, t in ipairs(notes) do quoted[i] = quote(t) end
  return ('{"name":%s,"nx":%d,"notes":[%s],"surfaces":[\n%s\n]}'):format(quote(cfg.name), M.NX,
    table.concat(quoted, ","), table.concat(surfaces, ",\n")), notes
end

function M.page(cfg, S)
  local json, notes = M.model(cfg, S)
  if not json then return nil, notes end
  local before, after = require("viewpage"):match("^(.-)@MODEL@(.*)$")
  return table.concat({(before:gsub("@NAME@", cfg.name)), json, after}), notes
end

-- Writing it --------------------------------------------------------------------------------------

function M.write(cfg, S, path)
  local file, url = cfg.name .. ".html", nil
  local dir
  if sos then
    -- SOS puts a user's /home/<name>/lib on their scripts' package.path: it tells whose this is.
    local user = package.path:match("/home/([^/;]+)/lib/%?%.lua")
    dir = user and "/home/" .. user .. "/public_html" or "/var/www"
    url = (user and "/~" .. user or "") .. "/" .. file
    local ok, err = files.mkdir(dir)
    if not ok then return nil, dir .. ": " .. tostring(err) end
  else
    dir = path and path:match("^(.*)/[^/]*$") or "."
  end
  local out = dir .. "/" .. file
  local old = files.read(out)
  if old and not old:find(M.MARK, 1, true) then
    return nil, out .. " is another page, not geom's: rename the configuration (r)"
  end
  old = nil
  local text, notes = M.page(cfg, S)
  if not text then return nil, notes end
  local ok, why = files.replace(out, text)
  if not ok then return nil, out .. ": " .. tostring(why) end
  return out, url, notes
end

return M
