-- polars.lua: profile drag from foil's airfoil polars, strip by strip (geom/DESIGN.md §15).
--
-- Polars are stored in the airfoil database, polars/<name>/re<Re>_n<Ncrit>_m<Mach>.pol
-- (airfoils/DESIGN.md §6), in XFOIL's polar layout, at Reynolds numbers on a √2 grid shared by
-- every configuration and at Mach 0 below M 0.3, else on a 0.05 grid. A strip interpolates in
-- log Re (and linearly in Mach) between the polars around it, and blends the polars of the
-- airfoils its sections blend. Each polar records a checksum of its airfoil's file: one copied
-- from another machine is used only where the airfoil's file is the same.
local M = {}
local floor, log, abs = math.floor, math.log, math.abs

-- Checksums ---------------------------------------------------------------------------------------

-- FNV-1a, 32 bits, of a string, as 8 hex digits.
function M.checksum(text)
  local h = 0x811c9dc5
  for i = 1, #text do
    h = ((h ~ text:byte(i)) * 0x01000193) & 0xffffffff
  end
  return ("%08x"):format(h)
end

-- The grids --------------------------------------------------------------------------------------

-- 10⁵ · 2^(k/2) to two significant figures, k = -6 to 13: 13k, 18k, 25k, ... 6.4M, 9.1M.
local GRID = {}
for k = -6, 13 do
  local v = 1e5 * 2 ^ (k / 2)
  local e = math.tointeger(10 ^ floor(math.log(v, 10) - 1))
  GRID[#GRID + 1] = floor(v / e + 0.5) * e
end
M.GRID = GRID

-- The grid's Reynolds numbers around re, and the weight of the upper one (log Re): lo, hi, w.
-- Outside the grid, its end (w 0 or 1).
function M.bracket(re)
  if re <= GRID[1] then return GRID[1], GRID[1], 0 end
  if re >= GRID[#GRID] then return GRID[#GRID], GRID[#GRID], 0 end
  local i = 1
  while GRID[i + 1] < re do i = i + 1 end
  local lo, hi = GRID[i], GRID[i + 1]
  return lo, hi, (log(re) - log(lo)) / (log(hi) - log(lo))
end

M.MACH_MIN = 0.3
-- The Mach numbers of the polars for a case at mach, and the upper one's weight.
function M.mach_bracket(mach)
  if mach < M.MACH_MIN then return 0, 0, 0 end
  local lo = floor(mach / 0.05 + 1e-9) * 0.05
  local hi = lo + 0.05
  local w = (mach - lo) / 0.05
  if w < 1e-9 then return lo, lo, 0 end
  return lo, hi, w
end

-- Files ------------------------------------------------------------------------------------------

local function fmtre(re) return ("%d"):format(floor(re + 0.5)) end
function M.filename(re, ncrit, mach)
  return ("re%s_n%g_m%.2f.pol"):format(fmtre(re), ncrit, mach)
end
function M.path(airfoil, name, re, ncrit, mach) return airfoil.polar_path(name, re, ncrit, mach) end

-- Reads a polar file's points: {alpha = {}, cl = {}, cd = {}, checksum = hex or nil}, or nil and why.
function M.parse(text)
  local p = {alpha = {}, cl = {}, cd = {}}
  local body = false
  for line in (text .. "\n"):gmatch("([^\n]*)\n") do
    local sum = line:match("airfoil checksum%s+(%x+)")
    if sum then p.checksum = sum end
    if body then
      local a, cl, cd = line:match("^%s*(%S+)%s+(%S+)%s+(%S+)")
      a, cl, cd = tonumber(a), tonumber(cl), tonumber(cd)
      if a and cl and cd then
        p.alpha[#p.alpha + 1], p.cl[#p.cl + 1], p.cd[#p.cd + 1] = a, cl, cd
      end
    elseif line:match("^%s*%-%-%-%-%-%-") then
      body = true
    end
  end
  if #p.cl < 2 then return nil, "fewer than 2 points" end
  return p
end

-- The CL-CD curve of a polar: its points in order of alpha, from the lowest CL to the highest,
-- each CL above the one before ({cl = {}, cd = {}, n}).
function M.curve(p)
  local order = {}
  for i = 1, #p.alpha do order[i] = i end
  table.sort(order, function(a, b) return p.alpha[a] < p.alpha[b] end)
  local imin, imax = 1, 1
  for k = 1, #order do
    local i = order[k]
    if p.cl[i] < p.cl[order[imin]] then imin = k end
    if p.cl[i] > p.cl[order[imax]] then imax = k end
  end
  local c = {cl = {}, cd = {}}
  for k = imin, imax do
    local i = order[k]
    if #c.cl == 0 or p.cl[i] > c.cl[#c.cl] then
      c.cl[#c.cl + 1], c.cd[#c.cd + 1] = p.cl[i], p.cd[i]
    end
  end
  c.n = #c.cl
  return c
end

-- cd and dcd/dcl at cl on a curve, held at its ends; and how far cl is past an end (0 inside).
local function lookup(c, cl)
  local x, y, n = c.cl, c.cd, c.n
  if n == 1 or cl <= x[1] then return y[1], 0, cl < x[1] and cl - x[1] or 0 end
  if cl >= x[n] then return y[n], 0, cl > x[n] and cl - x[n] or 0 end
  local lo, hi = 1, n
  while hi - lo > 1 do
    local mid = (lo + hi) // 2
    if x[mid] <= cl then lo = mid else hi = mid end
  end
  local slope = (y[hi] - y[lo]) / (x[hi] - x[lo])
  return y[lo] + slope * (cl - x[lo]), slope, 0
end
M.lookup = lookup

-- A strip's profile drag (aero.lua's hook): sp = {sign, w1, curve1, w2, curve2, ...}. Returns cd,
-- dcd/dcl and the largest distance past a polar's end (signed, in the strip's cl).
function M.strip_cd(sp, cl)
  local sg = sp[1]
  local c = sg * cl
  local cd, slope, past = 0.0, 0.0, 0.0
  for k = 2, #sp, 2 do
    local w = sp[k]
    local d, s, o = lookup(sp[k + 1], c)
    cd = cd + w * d
    slope = slope + w * s
    if abs(o) > abs(past) then past = o end
  end
  return cd, sg * slope, sg * past
end

-- The polars a configuration uses -----------------------------------------------------------------

-- The airfoil terms of strip j: {{name, weight}, ...} from its two sections' airfoils (meta, from
-- fromgeom.avl), and whether its surface is inverted; nil for a surface with a CDCL of its own.
local function strip_airfoils(g, meta, j, blend)
  local st = g.strip
  local isurf = st.lssurf[j]
  local sf = g.surf[isurf]
  local m = meta.surfaces[sf.source or isurf]
  if not m or m.cdcl then return nil end
  local isec, fc = st.isec[j], st.fsec[j]
  local af = blend(m.sections[isec], m.sections[isec + 1], fc)
  return af, m.inverted
end

-- What each strip needs at a flight condition: per strip j {terms = {{name, weight}, ...},
-- re, inverted}, from the strips' chords: Re = V c / ν.
function M.needs(g, meta, blend, speed, nu)
  local out = {}
  for j = 1, g.nstrip do
    local af, inv = strip_airfoils(g, meta, j, blend)
    if af then
      local terms = {}
      for _, e in ipairs(af) do
        if e[1] ~= "flat" then terms[#terms + 1] = e end
      end
      out[j] = {terms = terms, re = speed * g.strip.chord[j] / nu, inverted = inv, flat = #terms == 0}
    end
  end
  return out
end

-- The polars (name, re, mach) the strips need, as a sorted list of {name, re, ncrit, mach}, added
-- to into `set` (keyed by file) when given.
function M.wanted(needs, ncrit, mach, set)
  set = set or {}
  local m1, m2 = M.mach_bracket(mach)
  for _, n in pairs(needs) do
    local lo, hi = M.bracket(n.re)
    for _, e in ipairs(n.terms) do
      for _, re in ipairs({lo, hi}) do
        for _, m in ipairs({m1, m2}) do
          local key = e[1] .. "/" .. M.filename(re, ncrit, m)
          set[key] = {e[1], re, ncrit, m}
        end
      end
    end
  end
  return set
end

function M.sorted(set)
  local list = {}
  for _, v in pairs(set) do list[#list + 1] = v end
  table.sort(list, function(a, b)
    if a[1] ~= b[1] then return a[1] < b[1] end
    if a[4] ~= b[4] then return a[4] < b[4] end
    return a[2] < b[2]
  end)
  return list
end

-- A loaded polar's curve, or nil and why (missing, or made from a different airfoil file).
-- cache keeps them for the session.
function M.load(airfoil, read, name, re, ncrit, mach, cache)
  local path = M.path(airfoil, name, re, ncrit, mach)
  local hit = cache[path]
  if hit ~= nil then return hit.curve, hit.why end
  local why, curve
  local text = read(path)
  if not text then
    why = "missing"
  else
    local p, err = M.parse(text)
    if not p then
      why = err
    else
      local af = read(airfoil.path(name))
      if not af then why = "the airfoil isn't in the database"
      elseif p.checksum and p.checksum ~= M.checksum(af) then
        why = "made from another " .. name .. " (checksum " .. p.checksum .. ")"
      else
        curve = M.curve(p)
      end
    end
  end
  cache[path] = {curve = curve, why = why}
  return curve, why
end

-- Gives each strip its polars for a flight condition: g.spolar[j] for aero.lua, and the strips'
-- viscous flags. Returns the polars that were missing or refused ({key = why}), and the strips
-- left without profile drag (a count).
function M.attach(g, needs, opts)
  local m1, m2, wm = M.mach_bracket(opts.mach)
  if g.lvisc_cdcl == nil then g.lvisc_cdcl = g.lvisc end
  g.spolar, g.spolar_cd, g.stallby = {}, M.strip_cd, {}
  g.lvisc = true
  local problems, bare = {}, 0
  local st = g.strip
  for j = 1, g.nstrip do
    local n = needs[j]
    if n then
      st.lviscstrp[j] = false
      if n.flat then
        bare = bare + 1
      else
        local lo, hi, wr = M.bracket(n.re)
        local sp = {n.inverted and -1 or 1}
        local ok = true
        for _, e in ipairs(n.terms) do
          for _, t in ipairs({{lo, 1 - wr}, {hi, wr}}) do
            for _, u in ipairs({{m1, 1 - wm}, {m2, wm}}) do
              local w = e[2] * t[2] * u[2]
              if w > 0 then
                local c, why = M.load(opts.airfoil, opts.read, e[1], t[1], opts.ncrit, u[1], opts.cache)
                if c then
                  sp[#sp + 1], sp[#sp + 2] = w, c
                else
                  ok = false
                  problems[e[1] .. "/" .. M.filename(t[1], opts.ncrit, u[1])] = why
                end
              end
            end
          end
        end
        if ok then
          g.spolar[j] = sp
          st.lviscstrp[j] = true
        else
          bare = bare + 1
        end
      end
    end
  end
  return problems, bare
end

-- Back to the configuration's own profile drag (CDCL), no polars.
function M.detach(g)
  if not g.spolar then return end
  g.spolar = nil
  local st = g.strip
  for j = 1, g.nstrip do st.lviscstrp[j] = st.clcd[j][4] ~= 0.0 end
  g.lvisc = g.lvisc_cdcl or false
end

-- The job file for foil (foil/polars.lua): one polar a line, "name Re Ncrit Mach".
function M.job(list)
  local out = {"# polars for foil: foil-polars <this file>",
               "# name  Re  Ncrit  Mach"}
  for _, p in ipairs(list) do out[#out + 1] = ("%s %s %g %.2f"):format(p[1], fmtre(p[2]), p[3], p[4]) end
  return table.concat(out, "\n") .. "\n"
end

return M
