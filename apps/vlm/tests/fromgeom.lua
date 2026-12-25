-- vlm's reading of geom configurations, under plain Lua 5.5: lua vlm/tests/fromgeom.lua [write]
-- (from apps/). §11's examples written as AVL input (geom/DESIGN.md
-- §8 to §10) and checked against §11's tables; the .avl files in vlm/tests/avl that AVL 3.52 ran
-- (vlm/tests/avl/cases.txt, geomfw*) are these files, so `lua vlm/tests/vlm.lua` checks vlm's results on
-- them against AVL's. With `write`, the files are written afresh (then run vlm/tests/avl/make.sh).
package.path = "vlm/?.lua;geom/?.lua;airfoils/?.lua;foil/?.lua;files/?.lua;vlm/tests/?.lua;" .. package.path
local config = require("config")
local shape = require("shape")
local airfoil = require("airfoil")
local naca = require("naca")
local avlfile = require("avlfile")
local fromgeom = require("fromgeom")
local files = require("fs")

local passed, failed = 0, 0
local function ok(cond, what)
  if cond then passed = passed + 1 else failed = failed + 1 print("FAIL  " .. what) end
end
local function near(a, b, tol, what)
  ok(type(a) == "number" and math.abs(a - b) <= tol,
     ("%s: %s, expected %s"):format(what, tostring(a), tostring(b)))
end

-- an airfoil database of the tests' own: the E387 of foil/tests/xfoil and the SD7037 of vlm/tests/avl
local tmp = os.tmpname()
os.remove(tmp)
airfoil.setdir(tmp)
assert(airfoil.import(assert(files.read("foil/tests/xfoil/e387.dat")), "e387"))
assert(airfoil.import(assert(files.read("vlm/tests/avl/sd7037.dat")), "sd7037"))
local opts = {airfoil = airfoil, naca = naca}

-- §11's flying wing with a winglet
local function fw1()
  local cfg = assert(config.new("fw1"))
  assert(config.surface_add(cfg, "wing"))
  assert(config.set_at(cfg, "wing", 0.075, 0, 0))
  assert(config.set_root(cfg, "wing", "chord", 0.30))
  assert(config.set_root(cfg, "wing", "airfoil", "e387"))
  assert(config.panel_insert(cfg, "wing", 1, {span = 0.25, sweep = 20, dihedral = 2, twist = -1.25, chord = 0.24}))
  assert(config.panel_insert(cfg, "wing", 2, {span = 0.35, sweep = 20, dihedral = 2, twist = -1.75, chord = 0.15,
                                              airfoil = "sd7037"}))
  assert(config.control_add(cfg, "wing", {name = "elevon", eta = {0.25, 1.0}, cf = {0.25, 0.25}, gain = 1, sign = 1}))
  assert(config.control_add(cfg, "wing", {name = "aileron", eta = {0.25, 1.0}, cf = {0.25, 0.25}, gain = 1, sign = -1}))
  assert(config.surface_add(cfg, "winglet"))
  assert(config.panel_insert(cfg, "winglet", 1, {span = 0.10, sweep = 30, dihedral = 80, chord = 0.08}))
  assert(config.set_attach(cfg, "winglet", "wing", 2, "qc"))
  return cfg
end

-- The sections of the surfaces of a parsed configuration, from the text: per SURFACE a list of
-- {Xle, Yle, Zle, Chord, Ainc, Nspan, Sspace, controls = {name = xhinge}, airfoil = keyword}.
local function sections(text)
  local out, surf, sec = {}, nil, nil
  local lines = {}
  for l in text:gmatch("[^\n]+") do if not l:match("^#") then lines[#lines + 1] = l end end
  local i = 1
  while i <= #lines do
    local l = lines[i]
    if l == "SURFACE" then
      surf = {name = lines[i + 1]}
      out[#out + 1] = surf
      out[surf.name] = surf
      i = i + 1
    elseif l == "SECTION" then
      local t = {}
      for v in lines[i + 1]:gmatch("%S+") do t[#t + 1] = tonumber(v) end
      t.controls = {}
      sec = t
      surf[#surf + 1] = t
      i = i + 1
    elseif l == "CONTROL" then
      local name, gain, xh, _, _, _, sg = lines[i + 1]:match("^(%S+) (%S+) (%S+) (%S+) (%S+) (%S+) (%S+)$")
      sec.controls[name] = {tonumber(xh), tonumber(gain), tonumber(sg)}
      i = i + 1
    elseif l == "AFILE" or l == "NACA" or l == "AIRFOIL" then
      sec.airfoil, sec.afile = l, lines[i + 1]
    elseif l == "YDUPLICATE" then
      surf.ydup = tonumber(lines[i + 1])
    end
    i = i + 1
  end
  return out
end

local tests_avl = {}

do
  local cfg = fw1()
  local text, notes = fromgeom.avl(cfg, opts)
  ok(text, "fw1 is written: " .. tostring(notes))
  tests_avl.geomfw1 = text
  local S = sections(text)
  local w, wl = S.wing, S.winglet
  ok(#w == 4 and #wl == 2, "fw1: the wing has 4 sections (one inserted at the controls' start), the winglet 2")
  ok(w.ydup == 0 and wl.ydup == 0, "fw1: both mirrored, YDUPLICATE 0")
  -- §11's AVL columns: Xle, Yle, Zle, Chord, Ainc
  local want = {{0, 0, 0, 0.30, 0}, {0.0636, 0.1499, 0.0052, 0.264, -0.68}, {0.1060, 0.2498, 0.0087, 0.24, -1.25},
                {0.2559, 0.5996, 0.0209, 0.15, -3.00}}
  for k, row in ipairs(want) do
    near(w[k][1], row[1], 5e-5, "wing section " .. k .. " Xle")
    near(w[k][2], row[2], 5e-5, "wing section " .. k .. " Yle")
    near(w[k][3], row[3], 5e-5, "wing section " .. k .. " Zle")
    near(w[k][4], row[4], 5e-4, "wing section " .. k .. " chord")
    near(w[k][5], row[5], 5e-3, "wing section " .. k .. " Ainc")
  end
  near(wl[2][1], 0.3311, 5e-5, "winglet tip Xle")
  near(wl[2][3], 0.1194, 5e-5, "winglet tip Zle")
  -- §10: panel 1's 3 strips (12 a metre, 0.25 m) split 0.15 : 0.10 → 2 and 1; panel 2: 4
  ok(w[1][6] == 2 and w[2][6] == 1 and w[3][6] == 4 and w[4][6] == nil, "fw1: Nspan split at the inserted station")
  ok(w[1][7] == 1, "fw1: cosine spacing by default")
  ok(not next(w[1].controls) and w[2].controls.elevon and w[3].controls.elevon and w[4].controls.aileron,
    "fw1: the controls from eta 0.25 to the tip")
  near(w[2].controls.elevon[1], 0.75, 1e-12, "elevon hinge at 1 - cf")
  ok(w[2].controls.aileron[3] == -1 and w[2].controls.elevon[3] == 1, "fw1: the mirror signs")
  ok(w[1].airfoil == "AIRFOIL" and w[1].afile == "1 0" and w[4].afile == "1.000047 0.000498"
    and wl[1].afile == w[4].afile, "fw1: the airfoils' own points, the winglet's inherited")
  ok(#notes == 0, "fw1: nothing written as coordinates")
  local g, err = avlfile.parse(text, files.read)
  ok(g, "fw1 parses: " .. tostring(err))
  if g then
    ok(g.nvor == shape.vlm(cfg, shape.stations(cfg)).n, "fw1: vlm's vortices are what geom counts")
    ok(g.ncontrol == 2 and g.dname[1] == "elevon" and g.dname[2] == "aileron", "fw1: two controls")
    ok(#g.warnings == 0, "fw1: no warnings: " .. table.concat(g.warnings, "; "))
  end

  -- a variant: station 1 interpolated (a blend), the winglet inverted, a NACA 5-digit winglet tip
  -- and vlm settings
  assert(config.panel_set(cfg, "wing", 1, "airfoil", "interpolated"))
  assert(config.set_flag(cfg, "winglet", "inverted", true))
  assert(config.panel_set(cfg, "winglet", 1, "airfoil", "naca23012"))
  assert(config.vlm_set(cfg, "wing", nil, "nc", 6))
  assert(config.vlm_set(cfg, "wing", 2, "spacing", "sine-tip"))
  assert(config.vlm_set(cfg, "winglet", nil, "cdcl", {-0.5, 0.02, 0.1, 0.01, 0.8, 0.03}))
  assert(config.vlm_set(cfg, nil, nil, "cdp", 0.005))
  assert(config.rename(cfg, "fw2"))
  text, notes = fromgeom.avl(cfg, opts)
  ok(text, "fw2 is written: " .. tostring(notes))
  tests_avl.geomfw2 = text
  S = sections(text or "")
  w, wl = S.wing, S.winglet
  ok(w[1].afile == "1 0" and w[2].afile:match("^1 0%.0001") and w[3].afile:match("^1 0%.0002")
    and w[4].afile == "1.000047 0.000498", "fw2: the blended stations as camber coordinates")
  ok(wl[1].airfoil == "AIRFOIL" and wl[2].airfoil == "AIRFOIL", "fw2: the inverted winglet as coordinates")
  ok(#notes == 4, "fw2: four airfoils written as coordinates: " .. table.concat(notes or {}, "; "))
  ok(w[3][7] == -2, "fw2: sine-tip is -2")
  ok(text:find("CDCL\n%-0.5 0.02 0.1 0.01 0.8 0.03\n"), "fw2: the winglet's CDCL")
  ok(text:find("#CDp\n0.005\n"), "fw2: CDp")
  ok(text:find("SURFACE\nwing\n#Nchord Cspace\n6 1\n"), "fw2: nc")
  g, err = avlfile.parse(text, files.read)
  ok(g and #g.warnings == 0, "fw2 parses without warnings: " .. tostring(err))
  if g then
    -- the wing's 7 strips a side at nc 6 instead of 8; the inverted winglet's camber the
    -- upright one's, negated
    local up = assert(avlfile.parse(assert(fromgeom.avl(fw1(), opts)), files.read))
    ok(g.nvor == up.nvor - 2 * 2 * 7, "fw2: nc 6 on the wing: " .. g.nvor)
  end
end

-- §11's T-tail: a fin not mirrored, a stabiliser on its tip
do
  local cfg = assert(config.new("ttail"))
  assert(config.surface_add(cfg, "fin"))
  assert(config.set_at(cfg, "fin", 0.9, 0, 0))
  assert(config.set_flag(cfg, "fin", "mirror", false))
  assert(config.set_root(cfg, "fin", "chord", 0.20))
  assert(config.set_root(cfg, "fin", "airfoil", "flat"))
  assert(config.panel_insert(cfg, "fin", 1, {span = 0.20, sweep = 30, dihedral = 90, chord = 0.12}))
  assert(config.control_add(cfg, "fin", {name = "rudder", eta = {0, 1}, cf = {0.30}}))
  assert(config.surface_add(cfg, "stab"))
  assert(config.panel_insert(cfg, "stab", 1, {span = 0.25, sweep = 5, chord = 0.08}))
  assert(config.set_attach(cfg, "stab", "fin", nil, "qc"))
  assert(config.panel_set(cfg, "stab", 1, "airfoil", "naca0009"))
  assert(config.control_add(cfg, "stab", {name = "elevator", eta = {0, 1}, cf = {0.30}}))
  local text, notes = fromgeom.avl(cfg, opts)
  ok(text, "ttail is written: " .. tostring(notes))
  local S = sections(text or "")
  local f, st = S.fin, S.stab
  ok(f.ydup == nil and st.ydup == 0, "ttail: the fin is not mirrored, the stabiliser is")
  near(f[1][1], 0.85, 5e-5, "fin root Xle")
  near(f[2][1], 0.9855, 5e-5, "fin tip Xle")
  near(f[2][3], 0.20, 1e-12, "fin tip Zle")
  near(st[2][1], 1.0173, 5e-5, "stab tip Xle")
  near(st[2][2], 0.25, 1e-12, "stab tip Yle")
  ok(f[1].airfoil == nil and f[2].airfoil == nil, "ttail: flat writes no airfoil")
  ok(st[1].airfoil == nil and st[2].airfoil == "NACA" and st[2].afile == "0009",
    "ttail: the stabiliser's root inherits flat, its tip NACA 0009")
  near(f[1].controls.rudder[1], 0.70, 1e-12, "rudder hinge")
  ok(f[2].controls.rudder and st[1].controls.elevator and st[2].controls.elevator, "ttail: the controls")
  local g, err = avlfile.parse(text or "", files.read)
  ok(g and g.ncontrol == 2, "ttail parses: " .. tostring(err))
end

-- what is refused
do
  local cfg = fw1()
  assert(config.set_root(cfg, "wing", "airfoil", "nosuch"))
  local text, why = fromgeom.avl(cfg, opts)
  ok(not text and why:find("nosuch: not in the database"), "an airfoil the database lacks: " .. tostring(why))
  cfg = fw1()
  assert(config.set_root(cfg, "wing", "airfoil", nil))
  text, why = fromgeom.avl(cfg, opts)
  ok(not text and why:find("no airfoil at the root"), "a root without an airfoil: " .. tostring(why))
end

if arg[1] == "write" then
  for name, text in pairs(tests_avl) do
    assert(files.write("vlm/tests/avl/" .. name .. ".avl", text))
    print("wrote vlm/tests/avl/" .. name .. ".avl")
  end
else
  for name, text in pairs(tests_avl) do
    ok(files.read("vlm/tests/avl/" .. name .. ".avl") == text, name .. ".avl is what AVL ran")
  end
end

os.execute("rm -rf '" .. tmp .. "'")
print(("%d passed, %d failed"):format(passed, failed))
os.exit(failed == 0 and 0 or 1)
