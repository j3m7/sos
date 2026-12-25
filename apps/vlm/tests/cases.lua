-- Run cases, results and polars (geom/DESIGN.md Part E) under plain Lua 5.5: lua vlm/tests/cases.lua
-- (from apps/). Cases in the configuration, vlm solving them with
-- profile drag from polars (made up here, with known numbers), the results files, the polars a
-- configuration needs, and foil's job runner on a short polar.
package.path = "vlm/?.lua;geom/?.lua;airfoils/?.lua;files/?.lua;vlm/tests/?.lua;" .. package.path
local config = require("config")
local store = require("store")
local json = store.json
local airfoil = require("airfoil")
local files = require("fs")
local avlfile = require("avlfile")
local oper = require("oper")
local output = require("output")
local fromgeom = require("fromgeom")
local cases = require("cases")
local polars = require("polars")

local passed, failed = 0, 0
local function ok(cond, what)
  if cond then passed = passed + 1 else failed = failed + 1 print("FAIL  " .. what) end
end
local function near(a, b, tol, what)
  ok(type(a) == "number" and type(b) == "number" and math.abs(a - b) <= tol,
     ("%s: %s, expected %s"):format(what, tostring(a), tostring(b)))
end

local tmp = os.tmpname()
os.remove(tmp)
files.mkdir(tmp)
airfoil.setdir(tmp .. "/db")
local E387 = assert(files.read("foil/tests/xfoil/e387.dat"))
assert(airfoil.import(E387, "e387"))
assert(airfoil.import(assert(files.read("vlm/tests/avl/sd7037.dat")), "sd7037"))

-- §11's flying wing, as a file, with cases
local FW = [[
{"format": 2, "name": "fw1", "main": "wing",
 "surfaces": [
  {"name": "wing", "at": {"x": 0.075, "y": 0, "z": 0},
   "root": {"chord": 0.30, "twist": 0, "airfoil": "e387"},
   "panels": [
     {"span": 0.25, "sweep": 20, "dihedral": 2, "twist": -1.25, "chord": 0.24},
     {"span": 0.35, "sweep": 20, "dihedral": 2, "twist": -1.75, "chord": 0.15, "airfoil": "sd7037"}],
   "controls": [
     {"name": "elevon",  "eta": [0.25, 1.0], "cf": [0.25, 0.25], "gain": 1, "sign": 1},
     {"name": "aileron", "eta": [0.25, 1.0], "cf": [0.25, 0.25], "gain": 1, "sign": -1}]},
  {"name": "winglet", "attach": {"to": "wing", "station": 2, "align": "qc"},
   "panels": [{"span": 0.10, "sweep": 30, "dihedral": 80, "chord": 0.08}]}],
 "cases": [
  {"name": "trim", "set": {"alpha": {"cl": 0.4}, "elevon": {"pm": 0}}},
  {"name": "cruise", "speed": 15, "set": {"alpha": {"cl": 0.4}, "elevon": {"pm": 0}}},
  {"name": "heavy", "mass": 1.2, "altitude": 300, "cg": {"x": 0.16},
   "set": {"alpha": 4, "elevon": {"pm": 0}}},
  {"name": "bycl", "mass": 1.2, "set": {"alpha": {"cl": 0.5}}},
  {"name": "polar", "speed": 12, "set": {"elevon": {"pm": 0}}, "sweep": {"alpha": [0, 4, 2]}},
  {"name": "stall", "speed": 12, "set": {"alpha": 14}}]}
]]

-- the configuration's cases ----------------------------------------------------------------------
local cfg = assert(config.adopt(json.decode(FW)))
do
  ok(#cfg.cases == 6 and config.case(cfg, "heavy").mass == 1.2, "cases are read")
  local again = assert(config.adopt(json.decode(json.encode(cfg))))
  ok(json.encode(again) == json.encode(cfg), "cases go through the file unchanged")
  local c = config.copy(cfg)
  ok(select(2, config.case_hold(c, "trim", "beta", "cl", 0.2)):find("cl already sets alpha"),
    "a constraint sets one variable")
  ok(select(2, config.case_hold(c, "trim", "flap", 3)):find("a variable is"), "an unknown variable")
  ok(select(2, config.case_hold(c, "trim", "beta", "lift", 3)):find("a constraint is"), "an unknown constraint")
  ok(select(2, config.case_set(c, "trim", "mach", 1.2)):find("Mach"), "Mach below 1")
  ok(select(2, config.case_set(c, "trim", "speed", -3)):find("above 0"), "a speed above 0")
  ok(select(2, config.case_sweep(c, "trim", "alpha", {0, 4, -1})):find("towards the end"), "a sweep's step")
  ok(select(2, config.case_add(c, "trim")):find("exists"), "case names are unique")
  ok(config.case_hold(c, "trim", "aileron", "rm", 0), "a control set by a constraint")
  -- renaming a control renames it in the cases; deleting it takes it out
  local s = config.surface(c, "wing")
  assert(config.control_set(c, "wing", 1, "name", "flap"))
  ok(config.case(c, "trim").set.flap and config.case(c, "trim").set.flap.pm == 0
    and not config.case(c, "trim").set.elevon, "a renamed control follows in the cases")
  assert(config.control_del(c, "wing", 2))
  ok(config.case(c, "trim").set.aileron == nil, "a deleted control leaves the cases")
  ok(#s.controls == 1, "one control left")
  local t = json.decode(FW)
  t.cases[1].set.zeta = 2
  ok(select(2, config.adopt(t)):find("case trim: a variable is"), "a file's unknown variable is refused")
  t = json.decode(FW)
  t.cases[5].sweep = {alpha = {0, 4}}
  ok(select(2, config.adopt(t)):find("start, end, step"), "a file's bad sweep is refused")
  local c4 = config.copy(cfg)
  assert(config.case_sweep(c4, "trim", "cy", {0, 0.1, 0.05}))
  local chk = require("shape").checks(c4, require("shape").stations(c4))
  ok(#chk == 1 and chk[1].text:find("case trim: the sweep is of cy, which sets no variable"),
    "a sweep of a constraint nothing uses is an error")
  local pts = config.sweep_points({0, 1, 0.25})
  ok(#pts == 5 and pts[5] == 1, "a sweep includes its end")
end

-- the air ---------------------------------------------------------------------------------------
do
  local rho, nu, a = cases.air({})
  near(rho, 1.2250, 5e-5, "ISA sea level density")
  near(nu, 1.4607e-5, 5e-9, "ISA sea level kinematic viscosity")
  near(a, 340.294, 5e-3, "ISA sea level speed of sound")
  rho = cases.air({altitude = 1000})
  near(rho, 1.11164, 5e-5, "ISA density at 1000 m")
  local r2, n2 = cases.air({altitude = 1000, rho = 1.0, nu = 2e-5})
  ok(r2 == 1.0 and n2 == 2e-5, "rho and nu override")
end

-- polars made up: cd = cd0(Re) + k (cl - cl0)², cl from -0.3 to 1.1, cd0 falling with Re
local function cd0(name, re) return (name == "e387" and 0.006 or 0.007) + 1500 / re end
local CL0, K = 0.4, 0.01
local function fake(name, re, sum)
  local L = {"", " Calculated polar for: " .. name,
             " airfoil checksum " .. (sum or airfoil.checksum(airfoil.read(airfoil.path(name)))), "",
             "   alpha    CL        CD       CDp       CM     Top_Xtr  Bot_Xtr  Top_Itr  Bot_Itr",
             "  ------ -------- --------- --------- -------- -------- -------- -------- --------"}
  for k = 0, 14 do
    local cl = -0.3 + 0.1 * k
    local cd = cd0(name, re) + K * (cl - CL0) ^ 2
    L[#L + 1] = ("%8.3f%9.4f%10.5f%10.5f%9.4f"):format(-6 + k, cl, cd, cd / 2, -0.08)
  end
  assert(airfoil.mkdir(airfoil.dir() .. "/polars"))
  assert(airfoil.mkdir(airfoil.polar_dir(name)))
  assert(airfoil.write(airfoil.polar_path(name, re, 9, 0), table.concat(L, "\n") .. "\n"))
end
-- what a strip should get: the made-up points, linear between them, in log Re between polars
local function cd_table(name, re, cl)
  local c = {cl = {}, cd = {}, n = 15}
  for k = 0, 14 do
    c.cl[k + 1] = tonumber(("%.4f"):format(-0.3 + 0.1 * k))
    c.cd[k + 1] = tonumber(("%.5f"):format(cd0(name, re) + K * (-0.3 + 0.1 * k - CL0) ^ 2))
  end
  return (polars.lookup(c, cl))
end
local function cd_expected(name, re, cl)
  local lo, hi, w = polars.bracket(re)
  return (1 - w) * cd_table(name, lo, cl) + w * cd_table(name, hi, cl)
end
for _, re in ipairs(polars.GRID) do
  if re >= 50000 and re <= 571000 then fake("e387", re) fake("sd7037", re) end
end

-- vlm on the configuration ------------------------------------------------------------------------
local path = tmp .. "/fw1.json"
assert(store.save(path, cfg))
local text, _, meta = assert(fromgeom.avl(cfg, {airfoil = airfoil}))
local g = assert(avlfile.parse(text, files.read))
local s = oper.prepare(g)
local ctx = {g = g, s = s, meta = meta, cfg = cfg, path = path, airfoil = airfoil, read = files.read,
             ncrit = 9, cache = {}, files = files, json = json}

do
  -- no speed: no profile drag, Mach 0: AVL's own result for the same trim
  local c = config.case(cfg, "trim")
  local rc = assert(cases.runcase(g, c, g.xyzref0))
  local rec, r = cases.point(ctx, c, rc)
  ok(rec.ok and rec.speed == nil and rec.CDv == 0 and rec.mach == 0, "trim: no speed, no profile drag")
  local mine = output.mrftot(g, ctx.s, r, rc, "TOT")
  local ref = assert(files.read("vlm/tests/avl/geomfw1_tr.ft"))
  local a, b = {}, {}
  for x in mine:gmatch("[%+%-]?%d%.%d+E[%+%-]%d+") do a[#a + 1] = tonumber(x) end
  for x in ref:gmatch("[%+%-]?%d%.%d+E[%+%-]%d+") do b[#b + 1] = tonumber(x) end
  local worst = 0
  for i = 1, #b do worst = math.max(worst, math.abs(a[i] - b[i]) / math.max(math.abs(b[i]), 1e-3)) end
  ok(#a == #b and worst < 1e-10, "trim as a case is AVL's geomfw1_tr: " .. worst)
  near(rec.d.elevon, r and ctx.s.delcon[1], 0, "the deflections by name")
end

do
  -- a speed: each strip's drag from the polars, interpolated in Re, blended between airfoils
  local c = config.case(cfg, "cruise")
  local rc = assert(cases.runcase(g, c, g.xyzref0))
  local rec = cases.point(ctx, c, rc)
  local _, nu, a = cases.air(c)
  ok(rec.ok and not rec.missing and not rec.bare, "cruise: every strip has its polars")
  near(rec.mach, 15 / a, 1e-12, "cruise: Mach from the speed")
  near(rec.CL, 0.4, 1e-6, "cruise: trimmed to CL 0.4")
  ok(rec.CDv > 0.005 and rec.CDv < 0.03, "cruise: some profile drag: " .. rec.CDv)
  local worst, wj = 0, 0
  local st = g.strip
  for j = 1, g.nstrip do
    local re = 15 * st.chord[j] / nu
    near(rec.strips.re[j], re, 1e-6 * re, "strip " .. j .. " Re")
    local surf = g.surf[st.lssurf[j]]
    local m = meta.surfaces[surf.source or st.lssurf[j]]
    local af = require("shape").blend(m.sections[st.isec[j]], m.sections[st.isec[j] + 1], st.fsec[j])
    local want = 0
    for _, e in ipairs(af) do want = want + e[2] * cd_expected(e[1], re, rec.strips.cl[j]) end
    local err = math.abs(rec.strips.cd[j] - want)
    if err > worst then worst, wj = err, j end
  end
  ok(worst < 1e-12, ("cruise: strip drag is the blended, interpolated polar (worst %.3g, strip %d)"):format(worst, wj))
  ok(rec.re[1] > 50000 and rec.re[2] < 330000, "cruise: the Re range")
  ok(rec.deriv.CLa > 3 and rec.xnp and rec.sm, "cruise: derivatives, neutral point, static margin")
  ok(#rec.strips.y == g.nstrip, "cruise: the span loading")
end

do
  -- a mass: the speed that flies the point's CL, iterated with the polars' drag
  local c = config.case(cfg, "heavy")
  local rc = assert(cases.runcase(g, c, g.xyzref0))
  local rec = cases.point(ctx, c, rc)
  local rho = cases.air(c)
  ok(rec.ok and rec.speed, "heavy: a speed from the mass")
  near(rec.speed, math.sqrt(2 * 1.2 * cases.G0 / (rho * g.sref * rec.CL)), 1e-3 * rec.speed,
    "heavy: W = 1/2 rho V^2 S CL")
  ok(rec.passes >= 2 and rec.passes <= 8, "heavy: a few passes: " .. rec.passes)
  ok(rec.xcg == 0.16, "heavy: the CG is the moment point")
  near(rec.Cm, 0, 1e-6, "heavy: trimmed about the CG")
  c = config.case(cfg, "bycl")
  rec = cases.point(ctx, c, assert(cases.runcase(g, c, g.xyzref0)))
  rho = cases.air(c)
  near(rec.speed, math.sqrt(2 * 1.2 * cases.G0 / (rho * g.sref * 0.5)), 1e-9, "bycl: the speed from the CL asked")
  ok(rec.passes == 1, "bycl: one pass when the CL is fixed")
end

do
  -- off the polars: held at their ends, the point flagged
  local c = config.case(cfg, "stall")
  local rec = cases.point(ctx, c, assert(cases.runcase(g, c, g.xyzref0)))
  ok(rec.ok and rec.stall and #rec.stall > 0, "stall: strips off their polars are reported")
  local j = rec.stall[1].strip
  near(rec.stall[1].by, rec.strips.cl[j] - 1.1, 1e-9, "stall: by how much")
  ok(cases.line(c, rec):find("STALLED: %d+ strips past their polars. highest CL"), "stall: the line says so")
end

do
  -- a polar made from another airfoil file is refused
  fake("sd7037", 200000, "00000000")
  ctx.cache = {}
  local c = config.case(cfg, "cruise")
  local rec = cases.point(ctx, c, assert(cases.runcase(g, c, g.xyzref0)))
  ok(rec.missing and rec.missing[1]:find("sd7037/re200000_n9_m0.00.pol: made from another sd7037"),
    "a polar whose checksum differs is refused: " .. tostring(rec.missing and rec.missing[1]))
  ok(rec.bare and rec.bare > 0, "and its strips have no profile drag")
  fake("sd7037", 200000)
  ctx.cache = {}
end

-- results -----------------------------------------------------------------------------------------
do
  local c = config.case(cfg, "polar")
  local n = assert(cases.run(ctx, c))
  ok(n == 3, "polar: 3 points solved")
  local dir = cases.dir(path)
  local st, res = cases.status(files, json, dir, cfg, c, 3)
  ok(st == "done 3" and res.points[3].x == 4 and res.points[3].alpha == 4, "polar: done, the sweep's points")
  ok(assert(cases.run(ctx, c)) == 0, "polar: run again, nothing to do")
  -- a stopped run goes on: drop the last point
  local text2 = files.read(dir .. "/polar.json")
  files.write(dir .. "/polar.json", text2:gsub("[^\n]*\n$", ""))
  ok(cases.status(files, json, dir, cfg, c, 3) == "partial 2/3", "polar: partial after a stop")
  ok(assert(cases.run(ctx, c)) == 1, "polar: the last point solved on resuming")
  -- a changed case makes them stale
  local c2 = config.copy(cfg)
  assert(config.case_set(c2, "polar", "speed", 13))
  ok(cases.status(files, json, dir, c2, config.case(c2, "polar"), 3) == "stale", "a changed case: stale")
  local c3 = config.copy(cfg)
  assert(config.panel_set(c3, "wing", 1, "twist", -1))
  ok(cases.status(files, json, dir, c3, config.case(c3, "polar"), 3) == "stale", "a changed geometry: stale")
  ok(assert(cases.run(ctx, c, nil, true)) == 3, "polar: again, from the start")
end

-- the polars the cases need ------------------------------------------------------------------------
do
  local list, solved = assert(cases.needed(ctx, cfg.cases))
  local names = {}
  for _, p in ipairs(list) do names[p[1]] = (names[p[1]] or 0) + 1 end
  ok(names.e387 and names.sd7037 and not names.flat, "needed: both airfoils")
  ok(solved == 1, "needed: one point solved for its CL (heavy: mass, alpha held): " .. solved)
  local job = polars.job(list)
  local foilpolars = dofile("foil/polars.lua")
  local back = assert(foilpolars.parse(job))
  ok(#back == #list and back[1][1] == list[1][1] and back[1][2] == list[1][2], "the job file reads back")
end

-- vlm's commands on a geom configuration ----------------------------------------------------------
do
  package.loaded.cli = nil
  local cli = require("cli")
  local out, i = {}, 0
  local lines = {"load " .. path, "cases", "case cruise", "x", "run stall", "wavl " .. tmp .. "/fw1.avl",
                 "polars " .. tmp .. "/job",
                 "n", "m ixx 0.02", "m iyy 0.006", "m izz 0.025", "m m 0.6", "n", "m", "case trim", "x", "m", "case bycl", "n", "m", "quit"}
  cli(function() i = i + 1 return lines[i] end, function(t) out[#out + 1] = t end, {})
  local t = table.concat(out, "\n")
  ok(t:find("fw1: 4 surfaces"), "load: a geom configuration")
  ok(t:find("6 run cases"), "load: its cases")
  ok(t:find("polar%s+12 m/s%s+3 points%s+done 3"), "cases: the polar is done")
  ok(t:find("trim%s+no speed%s+1 point%s+none"), "cases: trim not run")
  ok(t:find("cruise: 15 m/s, rho 1.2250"), "case: the flight condition")
  ok(t:find("cruise : alpha [%d.]+  CL 0.4000") and t:find("V 15.00 m/s"), "x: the case's point, with drag")
  ok(t:find("stall: 1 point solved"), "run: a case")
  ok(files.read(tmp .. "/fw1.avl") == text, "wavl: the AVL file")
  ok(t:find("polars needed, %d+ in the database, 0 missing"), "polars: none missing")
  ok(select(2, t:gsub("\n  mode%s?%d+:", "")) >= 12, "n: the eigenmodes of a geom case")
  ok(t:find("V   velocity  =  15.00", 1, true) and t:find("D   air dens. =  1.225", 1, true)
    and t:find("G   grav.acc. =  9.807", 1, true), "m: the case's speed, air and gravity")
  local v = tonumber(t:match(".*V   velocity%s+=%s+(%S+)"))
  ok(v and math.abs(0.5 * 1.225 * v * v * assert(tonumber(t:match("Sref =%s+(%S+)"))) * 0.5 / (1.2 * 9.80665) - 1) < 2e-3,
    "n: a case with a mass and no speed flies its modes at the speed found")
end

-- foil's job runner on a short polar ---------------------------------------------------------------
do
  package.path = "foil/?.lua;" .. package.path
  for _, m in ipairs({"cli", "fs"}) do package.loaded[m] = nil end
  local fp = dofile("foil/polars.lua")
  fp.UP, fp.DOWN, fp.STEP = 1, -1, 1
  local said = {}
  os.remove(airfoil.polar_path("e387", 200000, 9, 0))      -- the made-up one
  local made, skipped, nfail = fp.run({{"e387", 200000, 9, 0}}, function(x) said[#said + 1] = x end)
  ok(made == 1 and skipped == 0 and nfail == 0, "foil's polars: one made: " .. table.concat(said, " | "))
  local p = assert(polars.parse(assert(airfoil.read(airfoil.polar_path("e387", 200000, 9, 0)))))
  ok(#p.cl == 3 and p.alpha[1] == 0 and p.alpha[3] == -1, "foil's polars: 0, 1, then -1 degrees")
  ok(p.checksum == airfoil.checksum(E387), "foil's polars: the airfoil's checksum")
  near(p.cl[1], 0.4042, 5e-4, "foil's polars: E387 CL at 0 degrees, Re 200k, as XFOIL's (foil/tests/xfoil)")
  made, skipped = fp.run({{"e387", 200000, 9, 0}}, function() end)
  ok(made == 0 and skipped == 1, "foil's polars: one already there is skipped")
  -- replacing the airfoil forgets its polars
  assert(airfoil.import(E387 .. "\n", "e387", {replace = true}))
  ok(not airfoil.exists(airfoil.polar_path("e387", 200000, 9, 0)), "replacing an airfoil deletes its polars")
end

os.execute("rm -rf '" .. tmp .. "'")
print(("%d passed, %d failed"):format(passed, failed))
os.exit(failed == 0 and 0 or 1)
