-- cases.lua: a geom configuration's run cases (geom/DESIGN.md §13 to §15) solved by vlm: the air,
-- the speed (given, or from the mass and CL), Mach, the case's constraints as vlm's run case,
-- profile drag from foil's polars, sweeps, and the results, one file a case, each point appended
-- as it is solved so a stopped run resumes.
local oper = require("oper")
local polars = require("polars")
local config = require("config")
local shape = require("shape")

local M = {}
local sqrt, abs = math.sqrt, math.abs
local PI = 4.0 * math.atan(1.0)
local DTR = PI / 180.0
M.G0 = shape.G0

-- The air: rho, nu, the speed of sound (geom's shape.air: ISA, Sutherland's law).
M.air = shape.air

-- vlm's numbers for a case's names.
local VAR = {alpha = 1, beta = 2, p = 3, q = 4, r = 5}
local CON = {cl = 6, cy = 7, rm = 8, pm = 9, ym = 10}

local function control_index(g, name)
  for n = 1, g.ncontrol do if g.dname[n] == name then return n end end
end
local function variable(g, name)
  if VAR[name] then return VAR[name] end
  local n = control_index(g, name)
  return n and oper.IVTOT + n
end
local function constraint(g, name)
  if CON[name] then return CON[name] end
  local n = control_index(g, name)
  return n and oper.ICTOT + n
end
local function own(iv) return iv <= oper.IVTOT and iv or iv - oper.IVTOT + oper.ICTOT end

-- The run case of case c (its first point), and the constraint a sweep moves (nil without one),
-- or nil and why.
function M.runcase(g, c, ref)
  local rc = oper.runcase(g)
  rc.title = c.name
  for v, h in pairs(c.set or {}) do
    local iv = variable(g, v)
    if not iv then return nil, c.name .. ": no variable " .. v end
    if type(h) == "table" then
      local con, val = next(h)
      local ic = constraint(g, con)
      if not ic then return nil, c.name .. ": no constraint " .. con end
      rc.icon[iv], rc.conval[ic] = ic, val
    else
      rc.icon[iv], rc.conval[own(iv)] = own(iv), h
    end
  end
  local cg = c.cg or {}
  rc.xcg, rc.ycg, rc.zcg = cg.x or ref[1], cg.y or ref[2], cg.z or ref[3]
  local sweep
  if c.sweep then
    local key, range = next(c.sweep)
    local iv = variable(g, key)
    local ic = iv and rc.icon[iv] or constraint(g, key)
    if CON[key] then
      ic = constraint(g, key)
      local set = false
      for jv = 1, oper.IVTOT + g.ncontrol do set = set or rc.icon[jv] == ic end
      if not set then return nil, c.name .. ": the sweep is of " .. key .. ", which sets nothing" end
    end
    if not ic then return nil, c.name .. ": no sweep of " .. key end
    sweep = {ic = ic, points = config.sweep_points(range), key = key}
  end
  return rc, sweep
end

-- The CL a case fixes by constraint, if any.
local function fixed_cl(rc, g)
  for iv = 1, oper.IVTOT + g.ncontrol do
    if rc.icon[iv] == CON.cl then return rc.conval[CON.cl] end
  end
end

-- A context for solving a configuration's cases: {g, s, meta, cfg, ref, airfoil, read, ncrit,
-- cache}. g and s are vlm's configuration and state (s carried from point to point, so a sweep
-- starts each point from the last).
--
-- Solves one point of case c with run case rc. Returns a record (§14) and the forces, or the
-- record with ok = false and why.
function M.point(ctx, c, rc, info)
  local g, s = ctx.g, ctx.s
  local rho, nu, a = M.air(c)
  local V = c.speed
  local passes, note = 0, nil
  if not V and c.mass then
    local cl = fixed_cl(rc, g)
    if cl and cl > 0 then V = sqrt(2 * c.mass * M.G0 / (rho * g.sref * cl)) end
  end
  local r, msg, needs, problems, bare
  while true do
    passes = passes + 1
    local mach = c.mach or (V and V / a) or 0
    if not c.mach and g.amach and abs(mach - g.amach) <= 0.01 then mach = g.amach end
    rc.mach = mach
    if V and ctx.meta then
      needs = polars.needs(g, ctx.meta, shape.blend, V, nu)
      problems, bare = polars.attach(g, needs, {airfoil = ctx.airfoil, read = ctx.read,
        ncrit = ctx.ncrit, mach = mach, cache = ctx.cache})
    else
      polars.detach(g)
      needs, problems, bare = nil, {}, 0
    end
    r, msg = oper.exec(g, s, rc, 20, info)
    if msg or c.speed or not c.mass then break end
    if r.cltot <= 0 then
      note = "CL " .. ("%.4f"):format(r.cltot) .. ": no speed flies it at this mass"
      polars.detach(g)
      r, msg = oper.exec(g, s, rc, 20, info)
      V = nil
      break
    end
    local Vn = sqrt(2 * c.mass * M.G0 / (rho * g.sref * r.cltot))
    if V and abs(Vn - V) <= 1e-3 * V then break end
    if passes >= 8 then note = "the speed didn't settle in 8 passes" break end
    V = Vn
  end
  local rec = {i = 0, ok = not msg, msg = msg, note = note, speed = V, mach = g.amach, rho = rho, nu = nu,
               passes = passes}
  if msg then return rec, nil end
  rec.alpha, rec.beta = s.alfa / DTR, s.beta / DTR
  local w = s.wrot
  rec.p, rec.q, rec.r = -w[1] * g.bref / 2, w[2] * g.cref / 2, -w[3] * g.bref / 2
  rec.d = {}
  for n = 1, g.ncontrol do rec.d[g.dname[n]] = s.delcon[n] end
  local ca, sa = math.cos(s.alfa), math.sin(s.alfa)
  local cm = r.cmtot
  rec.CL, rec.CD, rec.CY = r.cltot, r.cdtot, r.cytot
  rec.CDv, rec.CDi, rec.CDff, rec.e = r.cdvtot, r.cdtot - r.cdvtot, r.cdff, r.spanef
  rec.Cl, rec.Cm, rec.Cn = -(cm[1] * ca + cm[3] * sa), cm[2], -(cm[3] * ca - cm[1] * sa)
  local d = oper.derivatives(g, s, r)
  rec.deriv = d
  rec.xcg = rc.xcg
  if d.Xnp then rec.xnp, rec.sm = d.Xnp, (d.Xnp - rc.xcg) / g.cref end
  local st = g.strip
  local sy, sz, sc, scl, sccl, sre, scd = {}, {}, {}, {}, {}, {}, {}
  local remin, remax
  local stall = {}
  for j = 1, g.nstrip do
    sy[j], sz[j], sc[j] = st.rley[j], st.rlez[j], st.chord[j]
    scl[j], sccl[j], scd[j] = r.cl_lstrp[j], r.cnc[j] / g.cref, r.cdv_lstrp[j]
    local n = needs and needs[j]
    sre[j] = n and n.re or 0
    if n then
      remin = math.min(remin or n.re, n.re)
      remax = math.max(remax or n.re, n.re)
    end
    local by = g.spolar and g.spolar[j] and g.stallby[j]
    if by and by ~= 0 then stall[#stall + 1] = {strip = j, by = by} end
  end
  rec.strips = {y = sy, z = sz, chord = sc, cl = scl, ccl = sccl, re = sre, cd = scd}
  if remin then rec.re = {remin, remax} end
  if #stall > 0 then rec.stall = stall end
  if bare > 0 then rec.bare = bare end
  local miss = {}
  for k, why in pairs(problems) do miss[#miss + 1] = k .. ": " .. why end
  table.sort(miss)
  if #miss > 0 then rec.missing = miss end
  return rec, r
end

-- Results files ----------------------------------------------------------------------------------

-- The results' directory of a configuration file: fw1.json → fw1.results.
function M.dir(path)
  return (path:gsub("%.json$", "")) .. ".results"
end

-- What a case's results depend on: the geometry, the vlm scope and the case.
function M.checksum(json, cfg, c)
  return polars.checksum(json.encode({surfaces = cfg.surfaces, ref = cfg.ref or {}, main = cfg.main or "",
    vlm = cfg.vlm or {}, case = c}))
end

-- A case's results file read: {header, points = {...}} or nil.
function M.read(files, json, path)
  local text = files.read(path)
  if not text then return nil end
  local out = {points = {}}
  for line in text:gmatch("[^\n]+") do
    local ok, t = pcall(json.decode, line)
    if ok and type(t) == "table" then
      if not out.header then out.header = t
      elseif t.i == #out.points + 1 then out.points[#out.points + 1] = t end
    end
  end
  if not out.header then return nil end
  return out
end

-- What a case's results are: "none", "stale", "partial k/n" or "done n", and the record.
function M.status(files, json, dirpath, cfg, c, npoints)
  local res = M.read(files, json, dirpath .. "/" .. c.name .. ".json")
  if not res then return "none" end
  if res.header.checksum ~= M.checksum(json, cfg, c) then return "stale", res end
  local k = #res.points
  if k < npoints then return ("partial %d/%d"):format(k, npoints), res end
  return ("done %d"):format(k), res
end

-- Runs case c (all its points, after those already stored), appending each to its file. say(text)
-- reports each point. Returns the number of points solved, or nil and why.
function M.run(ctx, c, say, again)
  local g = ctx.g
  local rc, sweep = M.runcase(g, c, g.xyzref0)
  if not rc then return nil, sweep end
  local pts = sweep and sweep.points or {false}
  local dir = M.dir(ctx.path)
  local ok, why = ctx.files.mkdir(dir)
  if not ok then return nil, why end
  local path = dir .. "/" .. c.name .. ".json"
  local sum = M.checksum(ctx.json, ctx.cfg, c)
  local res = not again and M.read(ctx.files, ctx.json, path)
  local start = 1
  if res and res.header.checksum == sum then
    start = #res.points + 1
  else
    local header = {case = c.name, config = ctx.cfg.name, checksum = sum, points = #pts,
                    format = 1}
    ok, why = ctx.files.write(path, ctx.json.encode(header) .. "\n")
    if not ok then return nil, path .. ": " .. tostring(why) end
  end
  local solved = 0
  for i = start, #pts do
    if sweep then rc.conval[sweep.ic] = pts[i] end
    local t0 = ctx.files.clock()
    local rec = M.point(ctx, c, rc, ctx.info)
    rec.i = i
    if sweep then rec.x = pts[i] end
    rec.time = ctx.files.clock() - t0
    ok, why = ctx.files.append(path, ctx.json.encode(rec) .. "\n")
    if not ok then return nil, path .. ": " .. tostring(why) end
    solved = solved + 1
    if say then say(M.line(c, rec, sweep)) end
  end
  return solved
end

-- One line about a solved point.
function M.line(c, rec, sweep)
  local head = ("%s %s"):format(c.name, sweep and ("%s %g"):format(sweep.key, rec.x) or "")
  if not rec.ok then return head .. ": " .. tostring(rec.msg) end
  local t = {("%s: alpha %.3f  CL %.4f  CD %.5f (CDi %.5f, CDv %.5f)  Cm %.4f"):format(head, rec.alpha,
    rec.CL, rec.CD, rec.CDi, rec.CDv, rec.Cm)}
  if rec.speed then t[#t + 1] = ("V %.2f m/s"):format(rec.speed) end
  if rec.re then t[#t + 1] = ("Re %.0fk-%.0fk"):format(rec.re[1] / 1000, rec.re[2] / 1000) end
  if rec.sm then t[#t + 1] = ("SM %.1f%%"):format(100 * rec.sm) end
  if rec.stall then
    local up, down = 0, 0
    for _, e in ipairs(rec.stall) do if e.by > 0 then up = up + 1 else down = down + 1 end end
    if up > 0 then t[#t + 1] = ("STALLED: %d strips past their polars' highest CL"):format(up) end
    if down > 0 then t[#t + 1] = ("OFF POLAR: %d strips below their polars' lowest CL"):format(down) end
  end
  if rec.bare then t[#t + 1] = ("no profile drag on %d strips"):format(rec.bare) end
  if rec.note then t[#t + 1] = rec.note end
  return table.concat(t, "  ")
end

-- The polars the cases need ----------------------------------------------------------------------

-- For every case and point: the polars needed, as a sorted list, and the points whose speed
-- needed an inviscid solve to find (counted). A point with a mass and no CL constraint is solved
-- without profile drag for its CL first.
function M.needed(ctx, list_cases, say)
  local g, set, solved = ctx.g, {}, 0
  for _, c in ipairs(list_cases) do
    local rc, sweep = M.runcase(g, c, g.xyzref0)
    if not rc then return nil, sweep end
    local rho, nu, a = M.air(c)
    for _, x in ipairs(sweep and sweep.points or {false}) do
      if sweep then rc.conval[sweep.ic] = x end
      local V = c.speed
      if not V and c.mass then
        local cl = fixed_cl(rc, g)
        if not cl then
          polars.detach(g)
          rc.mach = c.mach or 0
          local r, msg = oper.exec(g, ctx.s, rc, 20)
          solved = solved + 1
          cl = not msg and r.cltot
        end
        if cl and cl > 0 then V = sqrt(2 * c.mass * M.G0 / (rho * g.sref * cl)) end
      end
      if V then
        local needs = polars.needs(g, ctx.meta, shape.blend, V, nu)
        polars.wanted(needs, ctx.ncrit, c.mach or V / a, set)
      elseif say then
        say(("%s%s: no speed, so no profile drag"):format(c.name, sweep and (" " .. sweep.key .. " " .. x) or ""))
      end
    end
  end
  return polars.sorted(set), solved
end

return M
