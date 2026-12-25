-- What a configuration gives (geom/DESIGN.md): the stations of every surface (§2, §3, §3a),
-- the symmetry and other checks (§4), the surfaces' figures and the reference values (§5a), the
-- vlm scope's lattice totals (§10). Nothing here is stored. No sos.* calls.
local config = require("config")
local M = {}
local sqrt, abs, rad, floor = math.sqrt, math.abs, math.rad, math.floor
local sin, cos, tan = math.sin, math.cos, math.tan

-- Sine and cosine of an angle in degrees, exact at multiples of 90 (§3).
local function sincos(deg)
  local q = deg / 90
  if q == floor(q) then
    local i = floor(q) % 4
    return ({0, 1, 0, -1})[i + 1], ({1, 0, -1, 0})[i + 1]
  end
  local r = rad(deg)
  return sin(r), cos(r)
end
M.sincos = sincos

local function tand(deg)
  if deg == 0 then return 0 end
  return tan(rad(deg))
end

-- Airfoils (§3a) ----------------------------------------------------------------------------------
-- A station's airfoil is a blend: a list of {name, weight}, weights summing to 1; nil when missing.

local function blend(a, b, t)
  if not a or not b then return nil end
  local w, order = {}, {}
  local function add(list, f)
    for _, e in ipairs(list) do
      if not w[e[1]] then order[#order + 1] = e[1] w[e[1]] = 0 end
      w[e[1]] = w[e[1]] + f * e[2]
    end
  end
  add(a, 1 - t)
  add(b, t)
  local out = {}
  for _, name in ipairs(order) do
    if w[name] > 1e-12 then out[#out + 1] = {name, w[name]} end
  end
  return out
end

M.blend = blend

-- An airfoil as text: "e387", or "e387 60% sd7037 40%"; "missing" when there is none.
function M.airfoil_text(a)
  if not a then return "missing" end
  if #a == 1 then return a[1][1] end
  local parts = {}
  for _, e in ipairs(a) do parts[#parts + 1] = ("%s %.0f%%"):format(e[1], 100 * e[2]) end
  return table.concat(parts, " ")
end

-- Stations ----------------------------------------------------------------------------------------

-- Every surface's stations, keyed by surface name: {st = {[0] = station, ...}, total = Σ b}, or
-- {err = why} when a surface can't be placed. A station: x, y, z (the quarter-chord point), c,
-- theta (twist), s (distance along the surface), af (its airfoil), ey, ez (spanwise axis),
-- m (mitre stretch), and the root's `inherits` ({chord=, twist=, airfoil=} true when inherited).
function M.stations(cfg)
  local out = {}
  for _, s in ipairs(cfg.surfaces) do
    local r = {}
    out[s.name] = r
    local root = s.root or {}
    local P, c0, th0, af0, inh = nil, root.chord, root.twist or 0, nil, {}
    if root.airfoil then af0 = {{root.airfoil, 1}} end
    if s.attach then
      local a = s.attach
      local pr = out[a.to]
      if not pr or pr.err then
        r.err = "attached to " .. a.to .. (pr and ", which can't be placed" or ", which is missing")
        goto next
      end
      local k = a.station or (#pr.st)
      local ps = pr.st[k]
      if not ps then r.err = a.to .. " has no station " .. k goto next end
      if root.chord == nil then c0, inh.chord = ps.c, true end
      if root.twist == nil then th0, inh.twist = ps.theta, true end
      if root.airfoil == nil then af0, inh.airfoil = ps.af, true end
      local f = config.ALIGN[a.align or "qc"]
      local o = a.offset or {}
      P = {ps.x + f * ps.c - f * c0 + (o.x or 0), ps.y + (o.y or 0), ps.z + (o.z or 0)}
    else
      if not c0 then r.err = "no root chord" goto next end
      P = {s.at.x, s.at.y, s.at.z}
    end
    do
      local st, n = {}, #s.panels
      st[0] = {x = P[1], y = P[2], z = P[3], c = c0, theta = th0, s = 0, af = af0, inherits = inh}
      local sv, cv = {}, {}                 -- each panel's spanwise direction
      for k = 1, n do
        local p, q = s.panels[k], st[k - 1]
        local sg, cg = sincos(p.dihedral or 0)
        sv[k], cv[k] = sg, cg
        local b = p.span
        st[k] = {x = q.x + b * tand(p.sweep or 0), y = q.y + b * cg, z = q.z + b * sg, c = p.chord,
                 theta = q.theta + (p.twist or 0), s = q.s + b}
      end
      for k = 0, n do                       -- the station's axes (§3a)
        local a, b = math.max(k, 1), math.min(k + 1, n)
        local ey, ez = cv[a] + cv[b], sv[a] + sv[b]
        local len = sqrt(ey * ey + ez * ez)
        local t = st[k]
        if len < 1e-12 then                 -- a fold back on itself: take the left panel's
          ey, ez, len = cv[a], sv[a], 1
        end
        t.ey, t.ez = ey / len, ez / len
        t.m = 1
        if a ~= b and k > 0 and k < n then
          local d = (s.panels[b].dihedral or 0) - (s.panels[a].dihedral or 0)
          t.m = 1 / cos(rad(d) / 2)
        end
      end
      -- Airfoils: a name; previous (the nearest station before that isn't interpolated); or
      -- interpolated between the nearest ones before and after that aren't.
      local last = 0
      for k = 1, n do
        local a = s.panels[k].airfoil
        if a == nil then st[k].af = st[last].af last = k
        elseif a ~= "interpolated" then st[k].af = {{a, 1}} last = k end
      end
      local prev = 0
      for k = 1, n do
        if s.panels[k].airfoil == "interpolated" then
          local nx = k + 1
          while s.panels[nx].airfoil == "interpolated" do nx = nx + 1 end
          local t = (st[k].s - st[prev].s) / (st[nx].s - st[prev].s)
          st[k].af = blend(st[prev].af, st[nx].af, t)
        else
          prev = k
        end
      end
      r.st, r.total = st, st[n].s
    end
    ::next::
  end
  return out
end

-- The section at distance d along a surface (§3a, §9): {x, y, z, c, theta, s, k (its panel)}.
-- Position and chord are linear; the twist is AVL's, atan2 of the linear c sin θ and c cos θ.
function M.point(r, d)
  local st, n = r.st, #r.st
  local k = 1
  while k < n and d > st[k].s do k = k + 1 end
  local a, b = st[k - 1], st[k]
  local t = (d - a.s) / (b.s - a.s)
  local function lin(f) return a[f] + t * (b[f] - a[f]) end
  local sa, ca = sincos(a.theta)
  local sb, cb = sincos(b.theta)
  local th = math.deg(math.atan((1 - t) * a.c * sa + t * b.c * sb, (1 - t) * a.c * ca + t * b.c * cb))
  return {x = lin("x"), y = lin("y"), z = lin("z"), c = lin("c"), theta = th, s = d, k = k}
end

-- Figures -----------------------------------------------------------------------------------------

-- A surface's planform, projected on x-y (§5a) and along the surface: {span, area, mac, ymac,
-- xmac (the MAC's leading edge, as ∫ c x_le dy / ∫ c dy), zmac}, from one side; doubled for
-- span and area when mirrored, as `bspan`, `barea`; with `ar` and `taper`. Twist ignored: the
-- chord is in x.
local function planform(s, r, projected)
  local st, n = r.st, #s.panels
  local area, c2, cy, cx, cz = 0, 0, 0, 0, 0
  local ylo, yhi = st[0].y, st[0].y
  for k = 1, n do
    local a, b = st[k - 1], st[k]
    local L = projected and abs(b.y - a.y) or (b.s - a.s)
    local ca, cb = a.c, b.c
    local ya, yb = projected and a.y or a.s, projected and b.y or b.s
    -- c, the leading edge and z are linear along the panel: integrate products exactly
    local function int(fa, fb, ga, gb) return L * (fa * ga / 3 + (fa * gb + fb * ga) / 6 + fb * gb / 3) end
    area = area + L * (ca + cb) / 2
    c2 = c2 + int(ca, cb, ca, cb)
    cy = cy + int(ca, cb, ya, yb)
    cx = cx + int(ca, cb, a.x - ca / 4, b.x - cb / 4)
    cz = cz + int(ca, cb, a.z, b.z)
    ylo, yhi = math.min(ylo, b.y), math.max(yhi, b.y)
  end
  local f = {area = area, span = projected and (yhi - ylo) or r.total}
  if area > 0 then
    f.mac, f.ymac, f.xmac, f.zmac = c2 / area, cy / area, cx / area, cz / area
  end
  local mir = config.mirrored(s)
  f.bspan = mir and (projected and 2 * yhi or 2 * f.span) or f.span
  f.barea = mir and 2 * area or area
  if f.barea > 0 then f.ar = f.bspan ^ 2 / f.barea end
  f.taper = st[n].c / st[0].c
  return f
end

-- A surface's figures as the editor shows them, along the surface.
function M.figures(cfg, stations, name)
  local s = config.surface(cfg, name)
  local r = stations[name]
  if not s or not r or r.err then return nil end
  return planform(s, r, false)
end

-- The main surface (§5a): the named one, else the first mirrored one, else the first.
function M.main(cfg)
  if cfg.main then return config.surface(cfg, cfg.main) end
  for _, s in ipairs(cfg.surfaces) do
    if config.mirrored(s) then return s end
  end
  return cfg.surfaces[1]
end

-- The reference values (§5a): {area, chord, span, x, y, z, given = {field = true}, main = name},
-- or nil and why when the main surface can't give the ones not given.
function M.ref(cfg, stations)
  local given = cfg.ref or {}
  local out = {given = {}}
  for _, f in ipairs(config.REF_FIELDS) do
    if given[f] ~= nil then out[f], out.given[f] = given[f], true end
  end
  local s = M.main(cfg)
  out.main = s and s.name
  local r = s and stations[s.name]
  if not r or r.err then
    for _, f in ipairs(config.REF_FIELDS) do
      if out[f] == nil then return out, "no main surface to compute the reference values from" end
    end
    return out
  end
  local p = planform(s, r, true)
  if not p.mac then
    for _, f in ipairs({"area", "chord", "x", "z"}) do
      if out[f] == nil then return out, s.name .. " has no area seen from above" end
    end
  end
  local comp = {area = p.barea, chord = p.mac, span = p.bspan, x = p.xmac and p.xmac + p.mac / 4,
                y = 0, z = p.zmac}
  for _, f in ipairs(config.REF_FIELDS) do
    if out[f] == nil then out[f] = comp[f] end
  end
  out.ymac = p.ymac
  return out
end

-- Checks (§4, §3a) --------------------------------------------------------------------------------

-- A list of {level = "error" | "warning", text}; empty when everything is in order. Errors are
-- what a program refuses; warnings may be meant. known(name), if given, says whether the airfoil
-- database (or the built-in names) has an airfoil.
function M.checks(cfg, stations, known)
  local out = {}
  local function add(level, fmt, ...) out[#out + 1] = {level = level, text = fmt:format(...)} end
  if known then
    local seen = {}
    for _, s in ipairs(cfg.surfaces) do
      local names = {s.root and s.root.airfoil}
      for _, p in ipairs(s.panels) do names[#names + 1] = p.airfoil end
      for _, a in pairs(names) do
        if a ~= "interpolated" and not seen[a] then
          seen[a] = true
          if not known(a) then add("warning", "%s: %s is not in the airfoil database", s.name, a) end
        end
      end
    end
  end
  for _, s in ipairs(cfg.surfaces) do
    local r = stations[s.name]
    if r.err then
      add("error", "%s: %s", s.name, r.err)
    else
      local st = r.st
      if not st[0].af then add("error", "%s: no airfoil at the root", s.name) end
      if config.mirrored(s) then
        for k = 0, #s.panels do
          if st[k].y < 0 then
            add("error", "%s: station %d is at y %.4g, below 0 on a mirrored surface", s.name, k, st[k].y)
            break
          end
        end
      end
      local p = s.attach and config.surface(cfg, s.attach.to)
      if p and config.mirrored(p) and not config.mirrored(s) and st[0].y > 0 then
        add("warning", "%s: not mirrored, attached off the centreline to mirrored %s: one side only",
          s.name, p.name)
      end
    end
  end
  for _, c in ipairs(cfg.cases or {}) do
    local key = next(c.sweep or {})
    local constraint_only = false
    for _, n in ipairs(config.CONSTRAINTS) do constraint_only = constraint_only or n == key end
    if constraint_only and not config.case_constrained(c, key) then
      add("error", "case %s: the sweep is of %s, which sets no variable", c.name, key)
    end
  end
  return out
end

-- Run cases (Part E, §13) ------------------------------------------------------------------------

M.G0 = 9.80665

-- A case's air (ISA troposphere, Sutherland's law): rho (kg/m³), nu (m²/s), the speed of sound.
function M.air(c)
  local h = c.altitude or 0
  local T = 288.15 - 0.0065 * h
  local p = 101325.0 * (T / 288.15) ^ 5.255877
  local R = 287.05287
  local rho = p / (R * T)
  local mu = 1.458e-6 * T * sqrt(T) / (T + 110.4)
  rho = c.rho or rho
  local nu = c.nu or mu / rho
  return rho, nu, sqrt(1.4 * R * T)
end

-- A case's speed before solving: given, or from its mass and the CL it asks for (a constraint);
-- nil when it needs the solved CL. The second value says which.
function M.speed(c, sref)
  if c.speed then return c.speed, "given" end
  if not c.mass then return nil, "none" end
  local v = config.case_constrained(c, "cl")
  local cl = v and c.set[v].cl
  if cl and cl > 0 and sref and sref > 0 then
    local rho = M.air(c)
    return sqrt(2 * c.mass * M.G0 / (rho * sref * cl)), "mass"
  end
  return nil, "solved"
end

-- The vlm scope (§7, §10) -------------------------------------------------------------------------

M.NC, M.NS_PER_M = 8, 12

local function scope(cfg, name)
  local v = cfg.vlm and cfg.vlm.surfaces and cfg.vlm.surfaces[name]
  return v or {}
end

-- A panel's spanwise vortices: given, or 12 a metre of its span, rounded, at least 1.
function M.ns(cfg, name, k, span)
  local v = scope(cfg, name).panels
  v = v and v[tostring(k)]
  if v and v.ns then return v.ns, true end
  return math.max(1, floor(M.NS_PER_M * span + 0.5)), false
end

function M.nc(cfg, name)
  local v = scope(cfg, name).nc
  return v or M.NC, v ~= nil
end

-- Where vlm cuts surface s for its controls' ends (§9): per panel k, a sorted list of distances
-- along the surface strictly inside the panel.
function M.cuts(s, r)
  local cuts = {}
  local eps = 1e-9 * r.total
  for _, c in ipairs(s.controls or {}) do
    for _, eta in ipairs(c.eta) do
      local d = eta * r.total
      for k = 1, #s.panels do
        if d > r.st[k - 1].s + eps and d < r.st[k].s - eps then
          local list = cuts[k] or {}
          cuts[k] = list
          local dup = false
          for _, e in ipairs(list) do dup = dup or abs(e - d) <= eps end
          if not dup then list[#list + 1] = d end
        end
      end
    end
  end
  for _, list in pairs(cuts) do table.sort(list) end
  return cuts
end

-- The lattice's totals (§10): {n = vortices, bytes = about 36 n², surfaces = {[name] = {nc,
-- strips = {per panel}}}}, or nil and why when a surface can't be placed.
function M.vlm(cfg, stations)
  local total, per = 0, {}
  for _, s in ipairs(cfg.surfaces) do
    local r = stations[s.name]
    if r.err then return nil, s.name .. ": " .. r.err end
    local nc = M.nc(cfg, s.name)
    local cuts = M.cuts(s, r)
    local strips, sum = {}, 0
    for k, p in ipairs(s.panels) do
      local ns = M.ns(cfg, s.name, k, p.span)
      local list = cuts[k]
      if list then                       -- split ns in proportion to the pieces, at least 1 each
        local a, m = r.st[k - 1].s, 0
        list = {table.unpack(list)}
        list[#list + 1] = r.st[k].s
        for _, d in ipairs(list) do
          m = m + math.max(1, floor(ns * (d - a) / p.span + 0.5))
          a = d
        end
        ns = m
      end
      strips[k] = ns
      sum = sum + ns
    end
    local n = nc * sum * (config.mirrored(s) and 2 or 1)
    per[s.name] = {nc = nc, strips = strips, n = n}
    total = total + n
  end
  return {n = total, bytes = 36 * total * total, surfaces = per}
end

return M
