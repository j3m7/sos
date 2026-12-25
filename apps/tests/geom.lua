-- geom's tests under plain Lua 5.5: lua tests/geom.lua (from the repository's top directory).
-- The worked examples of geom/DESIGN.md §11, the editing operations, the checks, the reference
-- values, the vlm totals and the file.
package.path = "geom/?.lua;tui/?.lua;files/?.lua;" .. package.path
local config = require("config")
local shape = require("shape")
local store = require("store")
local json = require("hostjson")

local passed, failed = 0, 0
local function ok(cond, what)
  if cond then passed = passed + 1 else failed = failed + 1 print("FAIL  " .. what) end
end
local function near(a, b, tol, what)
  ok(type(a) == "number" and math.abs(a - b) <= tol,
     ("%s: %s, expected %s"):format(what, tostring(a), tostring(b)))
end

-- §11 and §12's flying wing with a winglet, built through the editing operations.
local function fw1()
  local cfg = assert(config.new("fw1"))
  assert(config.surface_add(cfg, "wing"))
  assert(config.set_at(cfg, "wing", 0.075, 0, 0))
  assert(config.set_flag(cfg, "wing", "mirror", true))
  assert(config.set_root(cfg, "wing", "chord", 0.30))
  assert(config.set_root(cfg, "wing", "twist", 0))
  assert(config.set_root(cfg, "wing", "airfoil", "e387"))
  assert(config.panel_insert(cfg, "wing", 1, {span = 0.25, sweep = 20, dihedral = 2, twist = -1.25, chord = 0.24}))
  assert(config.panel_insert(cfg, "wing", 2, {span = 0.35, sweep = 20, dihedral = 2, twist = -1.75, chord = 0.15,
                                              airfoil = "sd7037"}))
  assert(config.control_add(cfg, "wing", {name = "elevon", eta = {0.25, 1.0}, cf = {0.25, 0.25}, gain = 1, sign = 1}))
  assert(config.control_add(cfg, "wing", {name = "aileron", eta = {0.25, 1.0}, cf = {0.25, 0.25}, gain = 1, sign = -1}))
  assert(config.surface_add(cfg, "winglet"))
  assert(config.panel_insert(cfg, "winglet", 1, {span = 0.10, sweep = 30, dihedral = 80, chord = 0.08}))
  assert(config.set_flag(cfg, "winglet", "mirror", true))
  assert(config.set_attach(cfg, "winglet", "wing", 2, "qc"))
  return cfg
end

-- A station row of §11's tables: P_x, P_y, P_z, Xle, chord, Ainc, to their printed decimals.
local function row(st, want, what)
  near(st.x, want[1], 5e-5, what .. " P_x")
  near(st.y, want[2], 5e-5, what .. " P_y")
  near(st.z, want[3], 5e-5, what .. " P_z")
  near(st.x - st.c / 4, want[4], 5e-5, what .. " Xle")
  near(st.c, want[5], 5e-4, what .. " chord")
  if want[6] then near(st.theta, want[6], 5e-3, what .. " Ainc") end
end

-- §11: the flying wing --------------------------------------------------------------------------
do
  local cfg = fw1()
  local S = shape.stations(cfg)
  local w, wl = S.wing, S.winglet
  ok(not w.err and not wl.err, "fw1 places")
  row(w.st[0], {0.0750, 0, 0, 0, 0.30, 0}, "wing 0")
  row(w.st[1], {0.1660, 0.2498, 0.0087, 0.1060, 0.24, -1.25}, "wing 1")
  row(w.st[2], {0.2934, 0.5996, 0.0209, 0.2559, 0.15, -3.00}, "wing 2")
  near(w.st[1].s, 0.25, 1e-15, "wing 1 s")
  near(w.st[2].s, 0.60, 1e-15, "wing 2 s")
  row(wl.st[0], {0.2934, 0.5996, 0.0209, 0.2559, 0.15, -3.00}, "winglet 0")
  row(wl.st[1], {0.3511, 0.6170, 0.1194, 0.3311, 0.08, -3.00}, "winglet 1")
  near(wl.st[1].s, 0.10, 1e-15, "winglet 1 s")
  ok(wl.st[0].inherits.chord and wl.st[0].inherits.twist and wl.st[0].inherits.airfoil, "winglet's root inherits")
  -- vlm's inserted station at the controls' start, η = 0.25 (§9): Ainc -0.68 by AVL's rule (the
  -- ends weighted by chord), not the linear -0.75
  local cut = shape.cuts(config.surface(cfg, "wing"), w)
  ok(cut[1] and #cut[1] == 1 and math.abs(cut[1][1] - 0.15) < 1e-12 and not cut[2], "one cut, at s 0.15")
  local p = shape.point(w, 0.15)
  row(p, {0.1296, 0.1499, 0.0052, 0.0636, 0.264}, "wing at eta 0.25")
  -- atan2(0.4·0.30·sin 0 + 0.6·0.24·sin(-1.25°), 0.4·0.30 + 0.6·0.24·cos(-1.25°))
  local want = math.deg(math.atan(0.144 * math.sin(math.rad(-1.25)), 0.12 + 0.144 * math.cos(math.rad(-1.25))))
  near(p.theta, want, 1e-12, "wing at eta 0.25, Ainc by AVL's rule")
  near(p.theta, -0.68, 5e-3, "wing at eta 0.25, Ainc as §11 prints it")
  -- airfoils: e387 at the root and station 1 (previous), sd7037 at the tip, inherited by the winglet
  ok(shape.airfoil_text(w.st[1].af) == "e387" and shape.airfoil_text(w.st[2].af) == "sd7037"
     and shape.airfoil_text(wl.st[1].af) == "sd7037", "airfoils: previous and inherited")
  ok(#shape.checks(cfg, S) == 0, "fw1 has no complaints")
end

-- §11: the T-tail ------------------------------------------------------------------------------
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
  assert(config.control_add(cfg, "stab", {name = "elevator", eta = {0, 1}, cf = {0.30}, sign = 1}))
  local S = shape.stations(cfg)
  row(S.fin.st[0], {0.9000, 0, 0, 0.8500, 0.20}, "fin 0")
  row(S.fin.st[1], {1.0155, 0, 0.20, 0.9855, 0.12}, "fin 1")
  row(S.stab.st[0], {1.0155, 0, 0.20, 0.9855, 0.12}, "stab 0")
  row(S.stab.st[1], {1.0373, 0.25, 0.20, 1.0173, 0.08}, "stab 1")
  ok(S.fin.st[1].y == 0 and S.stab.st[0].y == 0, "the fin's tip is exactly on the centreline (§3)")
  ok(S.fin.st[1].ey == 0 and S.fin.st[1].ez == 1, "the fin's spanwise axis is up, exactly")
  ok(#shape.checks(cfg, S) == 0, "the T-tail passes §4's checks")
  ok(not next(shape.cuts(config.surface(cfg, "fin"), S.fin)), "controls from 0 to 1 cut nothing")
end

-- §12's file: loads, gives §12a's figures, and saves back what it read --------------------------
local FW1 = [[
{"format": 2, "name": "fw1", "main": "wing",
 "surfaces": [
  {"name": "wing", "mirror": true,
   "at": {"x": 0.075, "y": 0, "z": 0},
   "root": {"chord": 0.30, "twist": 0, "airfoil": "e387"},
   "panels": [
     {"span": 0.25, "sweep": 20, "dihedral": 2, "twist": -1.25, "chord": 0.24},
     {"span": 0.35, "sweep": 20, "dihedral": 2, "twist": -1.75, "chord": 0.15, "airfoil": "sd7037"}],
   "controls": [
     {"name": "elevon",  "eta": [0.25, 1.0], "cf": [0.25, 0.25], "gain": 1, "sign": 1},
     {"name": "aileron", "eta": [0.25, 1.0], "cf": [0.25, 0.25], "gain": 1, "sign": -1}]},
  {"name": "winglet", "mirror": true,
   "attach": {"to": "wing", "station": 2, "align": "qc"},
   "panels": [{"span": 0.10, "sweep": 30, "dihedral": 80, "chord": 0.08}]}],
 "vlm": {"cdp": 0,
   "surfaces": {"wing": {"nc": 8, "panels": {"1": {"ns": 4}, "2": {"ns": 6, "spacing": "sine-tip"}}}}}}
]]
local file = os.tmpname()
local function written(text)
  local fh = io.open(file, "w") fh:write(text) fh:close()
  return store.load(file)
end
do
  local cfg, err = written(FW1)
  ok(cfg, "§12's file loads: " .. tostring(err))
  local S = shape.stations(cfg)
  row(S.winglet.st[1], {0.3511, 0.6170, 0.1194, 0.3311, 0.08, -3.00}, "file: winglet 1")
  -- §12a's sketch: surface figures along the surface, references projected
  local f = shape.figures(cfg, S, "wing")
  ok(("%.3f %.3f %.2f %.2f %.3f %.3f"):format(f.bspan, f.barea, f.ar, f.taper, f.mac, f.ymac)
     == "1.200 0.271 5.30 0.50 0.235 0.267", "wing's figures along the surface")
  local wl = shape.figures(cfg, S, "winglet")
  ok(("%.3f %.4f"):format(wl.bspan, wl.barea) == "0.200 0.0230", "a winglet's figures are real")
  local r = shape.ref(cfg, S)
  ok(("%.3f %.3f %.3f  %.3f %.3f %.3f"):format(r.area, r.chord, r.span, r.x, r.y, r.z)
     == "0.271 0.235 1.199  0.172 0.000 0.009", "reference values and moment point (§5a)")
  ok(r.main == "wing" and not next(r.given), "all computed, from the main surface")
  local v = shape.vlm(cfg, S)
  ok(v.n == 176 and ("%.1f"):format(v.bytes / 1e6) == "1.1", "176 vortices, 1.1 MB (§12a)")
  ok(table.concat(v.surfaces.wing.strips, ",") == "4,6" and v.surfaces.winglet.strips[1] == 1,
     "ns 4 split 2 + 2 at the cut; the winglet's default 12/m · 0.1 = 1")
  -- saved, it reads back the same, and as the same text
  ok(store.save(file, cfg), "save")
  local text1 = io.open(file):read("a")
  local back = store.load(file)
  ok(back and json.encode(back) == json.encode(cfg), "what is saved loads back the same")
  local t = json.decode(FW1)
  ok(json.encode(t) .. "\n" == text1, "the file holds exactly what was entered")
  -- the vlm scope by hand: default ns rounds, nc given, cuts split ns
  ok(shape.ns(cfg, "wing", 1, 0.25) == 4 and select(1, shape.ns(cfg, "winglet", 1, 0.125)) == 2
     and shape.ns(cfg, "winglet", 1, 0.01) == 1, "ns: given, 12/m rounded, at least 1")
end

-- What a file can't bring in (§12) --------------------------------------------------------------
do
  local function refused(edit, why, what)
    local t = json.decode(FW1)
    edit(t)
    local cfg, err = config.adopt(t)
    ok(not cfg and err and err:find(why, 1, true), what .. ": " .. tostring(err))
  end
  refused(function(t) t.format = 1 end, "format 1 is not known", "format 1")
  refused(function(t) t.surfaces[2].attach.to = "tail" end, "no surface tail", "unknown parent")
  refused(function(t) t.surfaces[1], t.surfaces[2] = t.surfaces[2], t.surfaces[1] end,
          "no surface wing", "a child before its parent")
  refused(function(t) t.surfaces[2].attach.to = "winglet" end, "itself", "attached to itself")
  refused(function(t) t.surfaces[2].attach.station = 3 end, "stations 0 to 2", "a station past the tip")
  refused(function(t) t.vlm.surfaces.fin = {nc = 4} end, "vlm, surface fin: no such surface", "a scope's unknown surface")
  refused(function(t) t.vlm.surfaces.wing.panels["3"] = {ns = 2} end, "has no panel 3", "a scope's panel past the last")
  refused(function(t) t.surfaces[1].panels[2].airfoil = "interpolated" end, "tip can't be interpolated", "interpolated tip")
  refused(function(t) t.surfaces[1].panels[1].dihedal = 3 end, "a panel has span", "a misspelt key")
  refused(function(t) t.surfaces[1].at = nil end, "give at or attach", "neither at nor attach")
  refused(function(t) t.surfaces[1].panels[1].span = 0 end, "span is a number above 0", "span 0")
  refused(function(t) t.surfaces[1].controls[1].eta = {0.5, 0.25} end, "start before the end", "eta backwards")
  refused(function(t) t.surfaces[1].controls[2].name = "elevon" end, "control elevon already", "a control twice")
  refused(function(t) t.surfaces[2].name = "wing" end, "exists already", "a surface name twice")
  refused(function(t) t.main = "tail" end, "main: no surface tail", "an unknown main surface")
  refused(function(t) t.vlm.surfaces.wing.panels["1"].ns = 2.5 end, "whole number", "ns not whole")
  refused(function(t) t.surfaces = {} end, "no surfaces", "no surfaces")
  local t = json.decode(FW1)
  t.mesh = {quality = "fine"}
  local cfg = config.adopt(t)
  ok(cfg and cfg.mesh and cfg.mesh.quality == "fine", "another program's scope is kept as it is")
  ok(not store.load("/nonexistent/x.json"), "a missing file is refused")
  ok(not written("{\"format\": 2,"), "broken JSON is refused")
end

-- Editing keeps scopes and attachments in step (§6, §2) -----------------------------------------
do
  local cfg = config.adopt(json.decode(FW1))
  local vp = cfg.vlm.surfaces.wing.panels
  -- a panel inserted at 1: the scope's 1 and 2 become 2 and 3, the winglet moves to station 3
  ok(config.panel_insert(cfg, "wing", 1, {span = 0.1, chord = 0.3}), "insert a panel")
  vp = cfg.vlm.surfaces.wing.panels
  ok(vp["2"].ns == 4 and vp["3"].ns == 6 and not vp["1"], "the scope follows an insert")
  ok(cfg.surfaces[2].attach.station == 3, "the attachment follows an insert")
  local S = shape.stations(cfg)
  near(S.winglet.st[0].y, S.wing.st[3].y, 0, "the winglet is still on the wing's tip")
  -- deleting the station the winglet holds is refused; deleting another renumbers
  local done, why = config.panel_del(cfg, "wing", 3)
  ok(not done and why == "winglet is attached to station 3 of wing", "a child's station can't go: " .. tostring(why))
  ok(config.panel_del(cfg, "wing", 1) and cfg.surfaces[2].attach.station == 2
     and cfg.vlm.surfaces.wing.panels["1"].ns == 4, "a delete renumbers back")
  done, why = config.surface_del(cfg, "wing")
  ok(not done and why == "winglet is attached to wing", "a parent can't go: " .. tostring(why))
  -- renaming: attachments, main and scope follow
  ok(config.surface_rename(cfg, "wing", "main_wing") and cfg.surfaces[2].attach.to == "main_wing"
     and cfg.main == "main_wing" and cfg.vlm.surfaces.main_wing and not cfg.vlm.surfaces.wing,
     "a rename reaches attachments, main and scopes")
  ok(not config.surface_rename(cfg, "main_wing", "winglet"), "a rename to a name taken is refused")
  -- a child attached to the tip (no station) follows the tip
  assert(config.set_attach(cfg, "winglet", "main_wing"))
  assert(config.panel_insert(cfg, "main_wing", nil, {span = 0.1, chord = 0.1}))
  S = shape.stations(cfg)
  near(S.winglet.st[0].y, S.main_wing.st[3].y, 0, "a tip child follows a panel added at the end")
  ok(config.panel_del(cfg, "main_wing", 3), "the tip panel goes, with a child at the tip")
  S = shape.stations(cfg)
  near(S.winglet.st[0].y, S.main_wing.st[2].y, 0, "and the child follows")
  -- the winglet deleted, then the wing: its scope and main go with it
  ok(config.surface_del(cfg, "winglet") and config.surface_del(cfg, "main_wing")
     and cfg.main == nil and cfg.vlm.surfaces == nil and cfg.vlm.cdp == 0, "deleting clears scope and main")
  ok(config.panel_del(cfg, "nosuch", 1) == nil, "no surface")
end

-- Inheriting and overriding the root (§2), alignment ---------------------------------------------
do
  local cfg = fw1()
  local S = shape.stations(cfg)
  -- le alignment with the chord inherited places the child the same as qc
  assert(config.set_attach(cfg, "winglet", "wing", 2, "le"))
  local S2 = shape.stations(cfg)
  near(S2.winglet.st[0].x, S.winglet.st[0].x, 1e-15, "le with an inherited chord places as qc")
  -- a root chord of its own: le keeps the leading edges together
  assert(config.set_root(cfg, "winglet", "chord", 0.10))
  S2 = shape.stations(cfg)
  near(S2.winglet.st[0].x - 0.10 / 4, S.wing.st[2].x - 0.15 / 4, 1e-15, "le: the leading edges meet")
  ok(not S2.winglet.st[0].inherits.chord and S2.winglet.st[0].inherits.twist, "chord overridden, twist inherited")
  assert(config.set_attach(cfg, "winglet", "wing", 2, "te", {z = 0.01}))
  S2 = shape.stations(cfg)
  near(S2.winglet.st[0].x + 0.75 * 0.10, S.wing.st[2].x + 0.75 * 0.15, 1e-15, "te: the trailing edges meet")
  near(S2.winglet.st[0].z, S.wing.st[2].z + 0.01, 1e-15, "the offset is added")
  -- the twist inherited follows the parent's changes, until overridden; clearing returns to it
  assert(config.panel_set(cfg, "wing", 2, "twist", -2.75))
  near(shape.stations(cfg).winglet.st[0].theta, -4, 1e-12, "the inherited twist is θ_k, and follows")
  assert(config.set_root(cfg, "winglet", "twist", 0))
  near(shape.stations(cfg).winglet.st[0].theta, 0, 0, "overridden: toe 0")
  assert(config.set_root(cfg, "winglet", "twist", nil))
  near(shape.stations(cfg).winglet.st[0].theta, -4, 1e-12, "cleared: inherited again")
  ok(not config.set_root(cfg, "winglet", "chord", 0) and not config.set_root(cfg, "winglet", "span", 1),
     "the root refuses a chord of 0 and an unknown field")
  -- attached to the wing's root (centre fin)
  assert(config.set_attach(cfg, "winglet", "wing", 0))
  near(shape.stations(cfg).winglet.st[0].y, 0, 0, "station 0 is the root")
  ok(not config.set_attach(cfg, "wing", "winglet"), "a parent can't attach to a child that comes after it")
  ok(not config.set_attach(cfg, "winglet", "wing", 1.5) and not config.set_attach(cfg, "winglet", "wing", 2, "mid"),
     "bad station and alignment are refused")
end

-- Airfoils: previous, interpolated, missing, inverted (§3a) ------------------------------------
do
  local cfg = assert(config.new("af"))
  assert(config.surface_add(cfg, "w"))
  assert(config.set_root(cfg, "w", "chord", 0.2))
  for _ = 1, 3 do assert(config.panel_insert(cfg, "w", nil, {span = 0.1, chord = 0.2})) end
  local S = shape.stations(cfg)
  ok(not S.w.st[0].af and not S.w.st[3].af, "no root airfoil: every station is missing")
  local C = shape.checks(cfg, S)
  ok(#C == 1 and C[1].level == "error" and C[1].text == "w: no airfoil at the root", "and the check says so")
  assert(config.set_root(cfg, "w", "airfoil", "E387"))
  assert(config.panel_set(cfg, "w", 1, "airfoil", "interpolated"))
  assert(config.panel_set(cfg, "w", 2, "airfoil", "interpolated"))
  assert(config.panel_set(cfg, "w", 3, "airfoil", "sd7037"))
  S = shape.stations(cfg)
  ok(cfg.surfaces[1].root.airfoil == "e387", "names are kept in lower case")
  ok(shape.airfoil_text(S.w.st[1].af) == "e387 67% sd7037 33%" and shape.airfoil_text(S.w.st[2].af)
     == "e387 33% sd7037 67%", "interpolated across two stations, by span")
  ok(not config.panel_set(cfg, "w", 3, "airfoil", "interpolated"), "the tip can't be interpolated")
  assert(config.panel_set(cfg, "w", 2, "airfoil", nil))
  S = shape.stations(cfg)
  ok(shape.airfoil_text(S.w.st[2].af) == "e387", "previous skips the interpolated station")
  ok(shape.airfoil_text(S.w.st[1].af) == "e387", "interpolated between e387 and e387 is e387")
  -- a child inheriting a blend
  assert(config.panel_set(cfg, "w", 2, "airfoil", "interpolated"))
  assert(config.surface_add(cfg, "c"))
  assert(config.panel_insert(cfg, "c", 1, {span = 0.05, chord = 0.1}))
  assert(config.set_attach(cfg, "c", "w", 1))
  S = shape.stations(cfg)
  ok(shape.airfoil_text(S.c.st[1].af) == "e387 67% sd7037 33%", "a child inherits a blend, and previous keeps it")
  -- the database's names: a warning for each unknown name, once
  C = shape.checks(cfg, S, function(n) return n == "e387" end)
  ok(#C == 1 and C[1].level == "warning" and C[1].text == "w: sd7037 is not in the airfoil database",
     "an airfoil not in the database is a warning")
  -- the panel airfoil "interpolated" removed with the tip it needs: the new tip falls back
  assert(config.panel_del(cfg, "w", 3))
  ok(cfg.surfaces[1].panels[2].airfoil == nil, "a removed tip leaves no interpolated tip")
  ok(not config.panel_set(cfg, "w", 1, "airfoil", ".x") and not config.panel_set(cfg, "w", 1, "airfoil", "a b"),
     "a bad airfoil name is refused")
end

-- Symmetry checks (§4) -------------------------------------------------------------------------
do
  local cfg = fw1()
  assert(config.panel_set(cfg, "wing", 1, "dihedral", 180))     -- folds to y < 0
  local C = shape.checks(cfg, shape.stations(cfg))
  ok(C[1] and C[1].level == "error" and C[1].text:find("wing: station 1 is at y %-0.25, below 0 on a mirrored surface"),
     "a mirrored station below y = 0 is an error: " .. tostring(C[1] and C[1].text))
  cfg = fw1()
  assert(config.set_flag(cfg, "winglet", "mirror", false))
  C = shape.checks(cfg, shape.stations(cfg))
  ok(#C == 1 and C[1].level == "warning" and C[1].text:find("one side only"), "one side only is a warning")
  -- a centre fin, not mirrored, at the root of a mirrored wing: no warning
  assert(config.set_attach(cfg, "winglet", "wing", 0))
  ok(#shape.checks(cfg, shape.stations(cfg)) == 0, "a centre fin is fine")
  -- a parent that can't be placed: its children can't either
  cfg = assert(config.new("x"))
  assert(config.surface_add(cfg, "a"))
  assert(config.panel_insert(cfg, "a", 1, {span = 1, chord = 1}))
  assert(config.surface_add(cfg, "b"))
  assert(config.panel_insert(cfg, "b", 1, {span = 1, chord = 1}))
  assert(config.set_attach(cfg, "b", "a"))
  local S = shape.stations(cfg)
  ok(S.a.err == "no root chord" and S.b.err:find("can't be placed"), "no root chord, and its child")
  ok(not shape.vlm(cfg, S), "no lattice while a surface can't be placed")
  local r, why = shape.ref(cfg, S)
  ok(why and r.main == "a", "no reference values either")
  assert(config.set_ref(cfg, "area", 2) and config.set_ref(cfg, "chord", 1) and config.set_ref(cfg, "span", 2))
  for _, f in ipairs({"x", "y", "z"}) do assert(config.set_ref(cfg, f, 0)) end
  r, why = shape.ref(cfg, S)
  ok(not why and r.area == 2 and r.given.area, "given values need no main surface")
end

-- Reference values given, main surface, flags, controls, vlm scope ------------------------------
do
  local cfg = fw1()
  assert(config.set_ref(cfg, "area", 0.3))
  local r = shape.ref(cfg, shape.stations(cfg))
  ok(r.area == 0.3 and r.given.area and not r.given.chord, "one given, the rest computed")
  ok(not config.set_ref(cfg, "area", -1) and not config.set_ref(cfg, "volume", 1), "bad references refused")
  assert(config.set_ref(cfg, "area", nil))
  ok(cfg.ref == nil, "clearing the last given leaves no ref")
  assert(config.set_flag(cfg, "wing", "mirror", false))
  ok(shape.main(cfg).name == "winglet", "the main surface: the first mirrored one")
  assert(config.set_main(cfg, "wing"))
  ok(shape.main(cfg).name == "wing" and not config.set_main(cfg, "tail"), "main given; unknown refused")
  ok(config.set_flag(cfg, "wing", "inverted", true) and cfg.surfaces[1].inverted
     and not config.set_flag(cfg, "wing", "upside", true), "inverted; unknown flag refused")
  ok(not config.control_add(cfg, "wing", {name = "flap", eta = {0, 0.5}, cf = {1.2}})
     and not config.control_add(cfg, "wing", {name = "flap", eta = {0, 0.5}, cf = {0.2}, sign = 0})
     and not config.control_add(cfg, "wing", {name = "flap", eta = {0.5}, cf = {0.2}}), "bad controls refused")
  local i = config.control_add(cfg, "wing", {name = "flap", eta = {0, 0.5}, cf = {0.2, 0.3}})
  ok(i == 3 and config.control_set(cfg, "wing", 3, "eta", {0.1, 0.5}), "a control added and moved")
  ok(not config.control_set(cfg, "wing", 3, "name", "elevon"), "a control's name twice is refused")
  local S = shape.stations(cfg)
  local cuts = shape.cuts(config.surface(cfg, "wing"), S.wing)
  ok(#cuts[1] == 2 and #cuts[2] == 1, "cuts: 0.06 and 0.15 on panel 1, 0.30 on panel 2")
  ok(config.control_del(cfg, "wing", 3) and not config.control_del(cfg, "wing", 3), "control del")
  -- vlm settings
  ok(config.vlm_set(cfg, "wing", 2, "ns", 9) and config.vlm_set(cfg, "wing", nil, "cspacing", "sine-tip"),
     "vlm: ns per panel, spacing per surface")
  ok(not config.vlm_set(cfg, "wing", nil, "ns", 9) and not config.vlm_set(cfg, "wing", 3, "ns", 9)
     and not config.vlm_set(cfg, nil, nil, "nc", 4) and not config.vlm_set(cfg, "wing", 1, "spacing", "log")
     and not config.vlm_set(cfg, "wing", nil, "cdcl", {0, 0.01, 0.5}), "vlm settings in the wrong place refused")
  ok(config.vlm_set(cfg, "wing", nil, "cdcl", {-0.5, 0.02, 0.3, 0.01, 1.1, 0.03}), "CDCL")
  for _, f in ipairs({"cspacing", "cdcl"}) do assert(config.vlm_set(cfg, "wing", nil, f, nil)) end
  assert(config.vlm_set(cfg, "wing", 2, "ns", nil))
  assert(config.vlm_set(cfg, nil, nil, "cdp", nil))
  ok(cfg.vlm == nil, "clearing every setting removes the scope")
end

-- The editor (§12a), on a fake screen: rows kept as text, keys from a list ----------------------
local editor = require("editor")
local function fake(keys, rows, cols)
  local s = {rows = rows or 24, cols = cols or 80, text = {}, keys = keys, all = {}}
  function s:size() return self.rows, self.cols end
  function s:row(r, spans)
    if type(spans) ~= "table" then spans = {spans} end
    local t = {}
    for _, it in ipairs(spans) do t[#t + 1] = type(it) == "table" and it[1] or it end
    self.text[r] = table.concat(t)
    self.all[#self.all + 1] = self.text[r]
  end
  function s:cursor() end
  function s:flush() return true end
  function s:key()
    local k = table.remove(self.keys, 1)
    if k == nil then error("no more keys") end
    return k
  end
  return s
end
-- Runs the editor on fw1 with keys (then q, and y if it asks); the final state and the screen as
-- it was before the quitting keys.
local function session(keys, cfg, path)
  local scr = fake(keys)
  local seen
  local key = scr.key
  function scr:key()
    if self.keys[1] == "q" and not seen then
      seen = {}
      for r = 1, self.rows do seen[r] = self.text[r] or "" end
    end
    return key(self)
  end
  keys[#keys + 1] = "q"
  keys[#keys + 1] = "y"
  local E = editor(scr, cfg or config.adopt(json.decode(FW1)), path)
  return E, seen, scr
end
local function has(screen, pattern, r)
  if r then return screen[r] and screen[r]:find(pattern) ~= nil end
  for _, line in ipairs(screen) do if line:find(pattern) then return true end end
  return false
end

do
  local E, sc = session({})
  ok(has(sc, "^ fw1  ── geom", 1), "title")
  ok(has(sc, "%*wing +│ fixed +0.075   0.000   0.000 yes +no", 3), "the surface: fixed, mirrored, main")
  ok(has(sc, "root   0.300   0.00 e387", 5), "the root")
  ok(has(sc, " 2  0.350  20.0   2.0  %-1.75  0.150 sd7037 +│0.293  0.600  0.021", 9), "panel 2 and its station")
  ok(has(sc, "elevon +0.25  1.00  0.25  0.25  1.00   %+1"), "a control")
  ok(has(sc, "wing: span 1.200  area 0.271  AR 5.30  taper 0.50  MAC 0.235 at s 0.267", 20), "surface figures")
  ok(has(sc, "ref from wing +S  0.271 c  0.235 b  1.199  moment pt  0.172  0.000  0.009", 21), "reference values")
  ok(has(sc, "vlm: 176 vortices, 1.1 MB +checks: ok", 22), "vlm and checks")
  ok(not E.modified, "nothing changed")

  -- typing over a span edits it, the station follows; a refused value leaves a message
  E, sc = session({"0", ".", "5", "enter"})
  ok(E.cfg.surfaces[1].panels[1].span == 0.5 and E.modified, "span typed: 0.5")
  ok(has(sc, " 1  0.500 .-│0.257  0.500  0.017", 8), "the station follows: " .. tostring(sc[8]))
  local scr
  E, sc, scr = session({"-", "1", "enter", "esc"})
  ok(E.cfg.surfaces[1].panels[1].span == 0.25 and has(scr.all, "the span is a number above 0"), "a refused span")
  -- Enter on a field and Enter again changes nothing, though the value is shown rounded
  local cfg = config.adopt(json.decode(FW1))
  cfg.surfaces[1].panels[1].span = 0.25004
  E = session({"enter", "enter"}, cfg)
  ok(E.cfg.surfaces[1].panels[1].span == 0.25004, "an edit starts from the full value")
  -- Delete returns a field to its default; undo brings it back
  E, sc = session({"right", "right", "right", "delete"})
  ok(E.cfg.surfaces[1].panels[1].twist == nil and has(sc, " 1  0.250  20.0   2.0   0.00", 8), "twist to its default")
  E = session({"right", "right", "right", "delete", "u"})
  ok(E.cfg.surfaces[1].panels[1].twist == -1.25, "undo")
  -- a panel added after the selected one, continuing it; deleting the one a child holds is refused
  E = session({"a"})
  ok(#E.cfg.surfaces[1].panels == 3 and E.cfg.surfaces[1].panels[2].chord == 0.24
     and E.cfg.surfaces[2].attach.station == 3, "a panel added after panel 1; the winglet renumbered")
  E, sc, scr = session({"down", "d"})
  ok(#E.cfg.surfaces[1].panels == 2 and has(scr.all, "winglet is attached to station 2 of wing"), "d refused, with why")
  -- the winglet: attached; fixed where it is, its inherited root becoming its own
  E, sc = session({"tab", "tab", "tab", "down", "right", "enter", "C-u", "f", "i", "x", "e", "d", "enter"})
  local w = E.cfg.surfaces[2]
  ok(has(sc, "^ +│ control +η1 +η2 +cf1 +cf2 +gain sign$") and has(sc, "│ no controls %(a adds one%)"),
     "a surface without controls: the header clean, the hint below it")
  ok(w.at and not w.attach and math.abs(w.at.y - 0.5996) < 1e-4 and w.root.chord == 0.15
     and math.abs(w.root.twist + 3) < 1e-12 and w.root.airfoil == "sd7037", "fixed in place")
  E = session({"tab", "tab", "tab", "down", "right", "right", "right", "enter"})
  ok(E.cfg.surfaces[2].attach.align == "te", "align steps qc -> te with Enter")
  -- the main surface, the reference values given and cleared
  E = session({"tab", "tab", "tab", "down", "m"})
  ok(E.cfg.main == "winglet", "m makes the surface main")
  E, sc = session({"tab", "tab", "right", "0", ".", "3", "enter"})
  ok(E.cfg.ref and E.cfg.ref.area == 0.3 and has(sc, "S  0.300", 21), "Sref given")
  -- a new surface, a control, a rename
  E = session({"tab", "tab", "tab", "a", "f", "i", "n", "enter"})
  ok(E.cfg.surfaces[3] and E.cfg.surfaces[3].name == "fin" and E.cfg.surfaces[3].root.chord == 0.2, "a surface added")
  E = session({"tab", "tab", "tab", "r", "C-u", "w", "enter"})
  ok(E.cfg.surfaces[1].name == "w" and E.cfg.surfaces[2].attach.to == "w" and E.cfg.vlm.surfaces.w, "a rename")
  E = session({"tab", "a", "f", "l", "a", "p", "enter"})
  ok(E.cfg.surfaces[1].controls[3].name == "flap", "a control added")
  -- the vlm screen: ns given, then back to its default
  E, sc = session({"v", "8", "enter"})
  ok(E.cfg.vlm.surfaces.wing.panels["1"].ns == 8 and has(sc, "vlm: 240 vortices"), "ns on the vlm screen")
  E = session({"v", "delete"})
  ok(E.cfg.vlm.surfaces.wing.panels["1"] == nil, "ns back to its default")
  -- checks: a missing airfoil, listed on their own screen
  cfg = config.adopt(json.decode(FW1))
  config.set_root(cfg, "wing", "airfoil", nil)
  E, sc = session({"c"}, cfg)
  ok(has(sc, "error: wing: no airfoil at the root", 3), "the checks' screen")
  -- the cases' screen: a case added, its speed typed, alpha set by CL, a sweep
  E, sc = session({"k", "a", "c", "r", "u", "i", "s", "e", "enter", "right", "1", "5", "enter",
                   "down", "down", "enter", "C-u", "c", "l", "enter", "right", "0", ".", "4", "enter"})
  local cs = E.cfg.cases and E.cfg.cases[1]
  ok(cs and cs.name == "cruise" and cs.speed == 15, "a case added on the cases' screen, its speed typed")
  ok(cs and cs.set and cs.set.alpha and cs.set.alpha.cl == 0.4, "alpha set by CL 0.4: " .. json.encode(cs or {}))
  ok(has(sc, "^ fw1  ── cases", 1), "the cases' title")
  ok(has(sc, "cruise: V 15.00 m/s  Re wing: root 308k, tip 154k"), "the speed and Reynolds numbers")
  ok(has(sc, "elevon %(deg%)"), "the controls are variables")
  cfg = config.adopt(json.decode(FW1))
  config.case_add(cfg, "heavy")
  config.case_set(cfg, "heavy", "mass", 1.2)
  config.case_hold(cfg, "heavy", "alpha", "cl", 0.5)
  E, sc = session({"k"}, cfg)
  ok(has(sc, "heavy: V 11.9%d m/s %(from the mass and CL%)"), "a speed from the mass and the CL asked")
  E = session({"k", "down", "down", "down", "down", "down", "down", "down", "down", "down",
               "enter", "a", "l", "p", "h", "a", "enter", "right", "enter", "C-u", "-", "2", "enter"}, cfg)
  local sw = E.cfg.cases[1].sweep
  ok(sw and sw.alpha and sw.alpha[1] == -2 and sw.alpha[2] == 10, "a sweep of alpha from -2: " .. json.encode(sw or {}))
  E = session({"k", "tab", "tab", "tab", "tab", "d", "y"}, cfg)
  ok(E.cfg.cases == nil, "a case deleted")
  -- saving, and quitting without asking once saved
  local out = os.tmpname()
  scr = fake({"0", ".", "3", "enter", "s", "q"})
  E = editor(scr, config.adopt(json.decode(FW1)), out)
  ok(not E.modified and store.load(out).surfaces[1].panels[1].span == 0.3, "saved, and q quits at once")
  os.remove(out)
end
os.remove(file)

-- §12b: the 3D page ------------------------------------------------------------------------------
do
  package.path = package.path .. ";airfoils/?.lua;foil/?.lua"
  local db = os.tmpname()
  os.remove(db)
  os.execute(("mkdir '%s' && cp tests/xfoil/e387.dat '%s/'"):format(db, db))
  require("airfoil").setdir(db)
  local view = require("view")
  local NX = view.NX
  local function pt(rib, i) return rib[3 * i + 1], rib[3 * i + 2], rib[3 * i + 3] end
  local sec = assert(view.section("e387"))
  local t, m = 0, 0
  for j = 0, NX do
    t = math.max(t, sec[1][j] - sec[2][j])
    m = math.max(m, 0.5 * (sec[1][j] + sec[2][j]))
  end
  near(t, 0.0907, 3e-4, "the E387's thickness")
  near(m, 0.038, 1e-3, "the E387's camber")
  -- the same section drawn turned, scaled and moved places the same
  local x, y = {}, {}
  local a = require("airfoil").load("e387")
  for i = 1, a.n do
    x[i] = 3 + 2 * (a.x[i] * math.cos(0.1) - a.y[i] * math.sin(0.1))
    y[i] = 1 + 2 * (a.x[i] * math.sin(0.1) + a.y[i] * math.cos(0.1))
  end
  local f = io.open(db .. "/turned.dat", "w")
  f:write("turned\n")
  for i = 1, a.n do f:write(("%.9f %.9f\n"):format(x[i], y[i])) end
  f:close()
  local turned, worst = assert(view.section("turned")), 0
  for side = 1, 2 do
    for j = 0, NX do worst = math.max(worst, math.abs(turned[side][j] - sec[side][j])) end
  end
  ok(worst < 2e-5, "an airfoil drawn turned and scaled: normalised, off by " .. worst)
  local n12 = assert(view.section("naca0012"))
  near(n12[1][NX // 2], 0.0529, 2e-4, "naca0012's half thickness at mid-chord")
  near(n12[1][NX // 2] + n12[2][NX // 2], 0, 1e-6, "naca0012 is symmetric")
  -- §3a's placement: twist nose up about the quarter chord; a fin's upper side to the left
  local flat = view.section("flat")
  local st = {x = 1, y = 0, z = 0, c = 0.4, theta = 10, ey = 1, ez = 0, m = 1}
  local rib = view.rib(st, flat[1], flat[2])
  ok(#rib == 3 * (2 * NX + 1), "a rib's points")
  local px, _, pz = pt(rib, NX)
  near(px, 1 - 0.1 * math.cos(math.rad(10)), 1e-12, "the leading edge's x, nose up")
  near(pz, 0.1 * math.sin(math.rad(10)), 1e-12, "the leading edge's z, nose up")
  local fin = {x = 0, y = 0, z = 0.2, c = 1, theta = 0, ey = 0, ez = 1, m = 1}
  local _, py, qz = pt(view.rib(fin, n12[1], n12[2]), NX // 2)
  near(py, -n12[1][NX // 2], 1e-12, "a fin's upper side faces left")
  near(qz, 0.2, 1e-12, "a fin's section is level")
  _, _, pz = pt(view.rib({x = 0, y = 0, z = 0, c = 1, theta = 0, ey = 1, ez = 0, m = 1}, sec[1], sec[2], true), NX // 2)
  near(pz, -sec[1][NX // 2], 1e-12, "inverted: the upper side down")
  -- the page: the model reads back, an airfoil the database lacks is noted, text can't end the script
  local cfg = config.adopt(json.decode(FW1))
  local S = shape.stations(cfg)
  local model, notes = view.model(cfg, S)
  local t3 = json.decode(model)
  ok(#t3.surfaces == 2 and #t3.surfaces[1].ribs == 3 and t3.surfaces[1].mirror == true
     and t3.surfaces[1].controls[2].name == "aileron", "the model's surfaces, ribs and controls")
  px, py, pz = pt(t3.surfaces[1].ribs[1], NX)
  near(px, 0, 1e-5, "the root's leading edge x")
  ok(#notes == 1 and notes[1]:find("^sd7037 is drawn flat: "), "a missing airfoil is noted: " .. tostring(notes[1]))
  cfg.surfaces[1].root.airfoil = "</script>"
  ok(not view.model(cfg, shape.stations(cfg)):find("</", 1, true), "no text ends the script")
  -- the key, on a workstation: beside the file; again over its own page; never over another
  local dir = db .. "/w"
  os.execute("mkdir '" .. dir .. "'")
  cfg = config.adopt(json.decode(FW1))
  local E = editor(fake({"w", "w", "q"}), cfg, dir .. "/a.json")
  f = io.open(dir .. "/fw1.html")
  local page = f and f:read("a") or ""
  if f then f:close() end
  ok(page:find("^<!DOCTYPE html>\n" .. view.MARK:gsub("%-", "%%-")) and page:find("</html>\n$")
     and not page:find("@%u+@") and page:find("<title>fw1</title>", 1, true), "w writes the page")
  ok(not E.modified, "w changes nothing")
  f = io.open(dir .. "/fw1.html", "w") f:write("mine") f:close()
  local _, sc = session({"w"}, cfg, dir .. "/a.json")
  f = io.open(dir .. "/fw1.html")
  ok(f:read("a") == "mine" and has(sc, "is another page"), "another page is left alone")
  f:close()
  ok(has(sc, "w web  u undo  s save  q quit"), "the keys fit the row")
  _, sc = session({"tab", "tab", "tab"}, cfg)
  ok(has(sc, "a add d del  r name  m main .*w web  s save  q quit"), "the list's keys fit the row")
  os.execute("rm -rf '" .. db .. "'")
end

print(("%d passed, %d failed"):format(passed, failed))
os.exit(failed == 0 and 0 or 1)
