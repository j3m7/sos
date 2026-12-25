-- fromgeom.lua: a geom configuration (geom/DESIGN.md, format 2) as AVL's input, the text of a
-- .avl file (geom/DESIGN.md Part C, §7 to §10). vlm reads that text as it reads any .avl file, and
-- `wavl` writes it, so AVL 3.52 can run the same configuration.
--
--   M.avl(cfg [, opts]) -> text, notes, meta | nil, why
--
-- meta is what the polars need: by AVL's surface number (an image's is its source's), the
-- surface's name, whether it is inverted or has a CDCL of its own, and its sections' airfoils.
--
-- opts.airfoil is the airfoil database's module (airfoils/airfoil.lua), opts.naca foil's naca.lua;
-- without them only `flat` and NACA 4-digit sections can be written. notes lists what the reader
-- should know (an airfoil written as coordinates, ...). Needs geom's config.lua and shape.lua.
local config = require("config")
local shape = require("shape")
local avlfile = require("avlfile")

local M = {}
local fmt = string.format
local floor, abs = math.floor, math.abs

local function num(v)
  if v == 0 then return "0" end
  return fmt("%.8g", v)
end

-- The camber line and thickness of a named airfoil at NC cosine-spaced points, x from 0 to 1.
local NC = 50
local function camber(name, opts, cache)
  if cache[name] then return cache[name] end
  local x, y, n
  if name == "flat" then
    local xc, yc, tc = {}, {}, {}
    for k = 1, NC do xc[k], yc[k], tc[k] = 0.5 * (1 - math.cos(math.pi * (k - 1) / (NC - 1))), 0, 0 end
    cache[name] = {xc, yc, tc}
    return cache[name]
  end
  local digits = name:match("^naca(%d+)$")
  if digits then
    if not opts.naca then return nil, name .. ": NACA sections need foil's naca.lua" end
    x, y, n = opts.naca.section(digits)
    if not x then return nil, name .. ": " .. tostring(y) end
  else
    if not opts.airfoil then return nil, name .. ": the airfoil database isn't installed" end
    local a, why = opts.airfoil.load(name)
    if not a then return nil, why end
    x, y, n = a.x, a.y, a.n
  end
  local xs, ys = {}, {}
  for i = 1, n do xs[i], ys[i] = x[i], y[i] end
  local xc, yc, tc = avlfile.getcam(xs, ys, n, NC, true)
  cache[name] = {xc, yc, tc}
  return cache[name]
end

-- The lines of a section's airfoil: NACA for a 4-digit section, nothing for flat, and AIRFOIL
-- coordinates otherwise. A database airfoil as it is gets its file's points, as AVL would read
-- them through AFILE: inline, the file runs on any machine, and a UIUC name line such as "E387",
-- which AVL's READBL takes for numbers (and then uses no camber), can't trip it. A blend (an
-- interpolated or inserted station, airfoils/DESIGN.md §7), an inverted surface or a 5-digit
-- section is written as the blended camber line with the blended thickness about it.
local function airfoil_lines(af, inverted, opts, cache, out, notes)
  if #af == 1 and not inverted then
    local name = af[1][1]
    if name == "flat" then return true end
    if name:match("^naca%d%d%d%d$") then
      out[#out + 1] = "NACA"
      out[#out + 1] = name:sub(5)
      return true
    end
    if not name:match("^naca%d+$") then
      if not opts.airfoil then return nil, name .. ": the airfoil database isn't installed" end
      local a, why = opts.airfoil.load(name)
      if not a then return nil, why end
      out[#out + 1] = "AIRFOIL"
      for i = 1, a.n do out[#out + 1] = num(a.x[i]) .. " " .. num(a.y[i]) end
      return true
    end
  end
  local yc, tc, xc = {}, {}, nil
  for k = 1, NC do yc[k], tc[k] = 0, 0 end
  for _, e in ipairs(af) do
    local c, why = camber(e[1], opts, cache)
    if not c then return nil, why end
    xc = xc or c[1]
    for k = 1, NC do
      yc[k] = yc[k] + e[2] * c[2][k]
      tc[k] = tc[k] + e[2] * c[3][k]
    end
  end
  local flat = true
  for k = 1, NC do
    if inverted then yc[k] = -yc[k] end
    if yc[k] ~= 0 then flat = false end
  end
  if flat and tc[NC // 2] == 0 then return true end
  out[#out + 1] = "AIRFOIL"
  for k = NC, 1, -1 do out[#out + 1] = num(xc[k]) .. " " .. num(yc[k] + 0.5 * tc[k]) end
  for k = 2, NC do out[#out + 1] = num(xc[k]) .. " " .. num(yc[k] - 0.5 * tc[k]) end
  notes[#notes + 1] = shape.airfoil_text(af) .. (inverted and ", inverted" or "") .. ": written as coordinates"
  return true
end

-- The sections of one surface (§8, §9, §10): its stations and those vlm inserts at its controls'
-- ends, in order along the surface: {x, y, z, c, theta, s, af, ns, spacing}, ns the strips to the
-- next section.
local function sections(cfg, s, r)
  local st, total = r.st, r.total
  local cuts = shape.cuts(s, r)
  local vp = cfg.vlm and cfg.vlm.surfaces and cfg.vlm.surfaces[s.name]
  vp = vp and vp.panels or {}
  local out = {}
  for k = 0, #s.panels do
    local t = st[k]
    out[#out + 1] = {x = t.x, y = t.y, z = t.z, c = t.c, theta = t.theta, s = t.s, af = t.af}
    if k < #s.panels then
      local p = s.panels[k + 1]
      local ns = shape.ns(cfg, s.name, k + 1, p.span)
      local set = vp[tostring(k + 1)]
      local spacing = config.SPACINGS[set and set.spacing or "cosine"]
      local a, b = st[k], st[k + 1]
      local list = cuts[k + 1] or {}
      local from = a.s
      for _, d in ipairs(list) do
        out[#out].ns, out[#out].spacing = math.max(1, floor(ns * (d - from) / p.span + 0.5)), spacing
        local q = shape.point(r, d)
        local f = (d - a.s) / (b.s - a.s)
        q.af = shape.blend(a.af, b.af, f)
        out[#out + 1] = q
        from = d
      end
      out[#out].ns = #list > 0 and math.max(1, floor(ns * (b.s - from) / p.span + 0.5)) or ns
      out[#out].spacing = spacing
    end
  end
  local eps = 1e-9 * total
  for _, sec in ipairs(out) do
    sec.controls = {}
    for _, c in ipairs(s.controls or {}) do
      local d1, d2 = c.eta[1] * total, c.eta[2] * total
      if sec.s >= d1 - eps and sec.s <= d2 + eps then
        local cf1 = c.cf[1]
        local cf2 = c.cf[2] or cf1
        local e = sec.s / total
        local cf = cf1 + (cf2 - cf1) * (e - c.eta[1]) / (c.eta[2] - c.eta[1])
        sec.controls[#sec.controls + 1] = {name = c.name, gain = c.gain or 1, xhinge = 1 - cf,
                                           sign = c.sign or 1}
      end
    end
  end
  return out
end

-- The .avl text of a configuration, or nil and why. The header's Mach is 0 and its reference
-- point §5a's: a run case sets its own.
function M.avl(cfg, opts)
  opts = opts or {}
  local stations = shape.stations(cfg)
  for _, c in ipairs(shape.checks(cfg, stations)) do
    if c.level == "error" then return nil, c.text end
  end
  local ref, rerr = shape.ref(cfg, stations)
  if rerr then return nil, rerr end
  local out, notes, cache = {}, {}, {}
  local meta, isurf = {surfaces = {}}, 0
  local function add(...) out[#out + 1] = table.concat({...}, " ") end
  add(cfg.name)
  add("#Mach")
  add("0")
  add("#IYsym IZsym Zsym")
  add("0 0 0")
  add("#Sref Cref Bref")
  add(num(ref.area), num(ref.chord), num(ref.span))
  add("#Xref Yref Zref")
  add(num(ref.x), num(ref.y), num(ref.z))
  add("#CDp")
  add(num(cfg.vlm and cfg.vlm.cdp or 0))
  for _, s in ipairs(cfg.surfaces) do
    local r = stations[s.name]
    local vs = cfg.vlm and cfg.vlm.surfaces and cfg.vlm.surfaces[s.name] or {}
    add("#" .. string.rep("=", 60))
    add("SURFACE")
    add(s.name)
    add("#Nchord Cspace")
    add(tostring(shape.nc(cfg, s.name)), num(config.SPACINGS[vs.cspacing or "cosine"]))
    if config.mirrored(s) then
      add("YDUPLICATE")
      add("0")
    end
    if vs.cdcl then
      add("CDCL")
      add(num(vs.cdcl[1]), num(vs.cdcl[2]), num(vs.cdcl[3]), num(vs.cdcl[4]), num(vs.cdcl[5]),
        num(vs.cdcl[6]))
    end
    local secs = sections(cfg, s, r)
    isurf = isurf + 1                   -- AVL's surface number (a mirrored one's copy is the next)
    local m = {name = s.name, inverted = config.inverted(s), cdcl = vs.cdcl ~= nil, sections = {}}
    meta.surfaces[isurf] = m
    if config.mirrored(s) then isurf = isurf + 1 end
    for i, sec in ipairs(secs) do m.sections[i] = sec.af end
    for i, sec in ipairs(secs) do
      add("#" .. string.rep("-", 60))
      add("SECTION")
      add("#Xle Yle Zle Chord Ainc Nspan Sspace")
      local line = {num(sec.x - sec.c / 4), num(sec.y), num(sec.z), num(sec.c), num(sec.theta)}
      if i < #secs then line[6], line[7] = tostring(sec.ns), num(sec.spacing) end
      add(table.unpack(line))
      if not sec.af then return nil, s.name .. ": no airfoil at station " .. i - 1 end
      local ok, why = airfoil_lines(sec.af, config.inverted(s), opts, cache, out, notes)
      if not ok then return nil, s.name .. ": " .. why end
      for _, c in ipairs(sec.controls) do
        add("CONTROL")
        add(c.name, num(c.gain), num(c.xhinge), "0 0 0", num(c.sign))
      end
    end
  end
  local seen, uniq = {}, {}
  for _, n in ipairs(notes) do
    if not seen[n] then seen[n] = true uniq[#uniq + 1] = n end
  end
  return table.concat(out, "\n") .. "\n", uniq, meta
end

return M
