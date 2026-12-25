-- The airfoil database's tests under plain Lua 5.5: lua tests/airfoils.lua (from the repository's
-- top directory). Uses a database in a new temporary directory, never the real one.
package.path = "airfoils/?.lua;foil/?.lua;files/?.lua;" .. package.path
local airfoil = require("airfoil")
local panel = require("panel")

local passed, failed = 0, 0
local function ok(cond, what)
  if cond then passed = passed + 1 else failed = failed + 1 print("FAIL  " .. what) end
end

local tmp = os.tmpname()
os.remove(tmp)
airfoil.setdir(tmp .. "/db")

local e387 = assert(airfoil.read("tests/xfoil/e387.dat"))

-- names
ok(airfoil.name("E387") == "e387", "names are lower case")
ok(airfoil.name("naca001034a08cli0.2") == "naca001034a08cli0.2", "6-digit NACA names are stored names")
ok(not airfoil.name("naca2412") and not airfoil.name("NACA23012"), "4- and 5-digit NACA names are built in")
ok(not airfoil.name("flat") and airfoil.builtin("flat"), "flat is built in")
ok(select(2, airfoil.load("flat")):match("flat plate"), "flat has no coordinates")
ok(not airfoil.name("a b") and not airfoil.name("") and not airfoil.name(".x"), "bad names are refused")

-- import, as given
ok(airfoil.import(e387, "E387") == "imported", "import")
ok(airfoil.read(airfoil.path("e387")) == e387, "the file is stored byte for byte")
ok(airfoil.import(e387, "e387") == "unchanged", "the same coordinates again are left as they are")
local changed = e387:gsub("0%.00043", "0.00044", 1)
local r, why = airfoil.import(changed, "e387")
ok(not r and why:match("other coordinates"), "other coordinates under a taken name are refused")
ok(airfoil.import(changed, "e387", { replace = true }) == "replaced", "replaced on purpose")
ok(airfoil.read(airfoil.path("e387")) == changed, "the replacement is stored")

-- load and list
local a = assert(airfoil.load("E387"))
local b = assert(panel.parse(e387))
ok(a.n == b.n and a.x[10] == b.x[10], "load gives the points foil reads")
ok(not airfoil.load("nosuch"), "a missing name")
airfoil.import(e387, "sd7037")
local names = airfoil.list()
ok(#names == 2 and names[1] == "e387" and names[2] == "sd7037", "list")
ok(#airfoil.list("^sd") == 1, "list with a pattern")

-- Lednicer, converted to Selig
local led = table.concat({
  "TEST LEDNICER", "# a comment", "3. 3.", "",
  "0.0 0.0", "0.5 0.06", "1.0 0.0", "",
  "0.0 0.0", "0.5 -0.03", "1.0 0.0" }, "\n")
ok(airfoil.import(led, "led") == "imported", "Lednicer is imported")
local l = assert(airfoil.load("led"))
ok(l.n == 5 and l.x[1] == 1.0 and l.y[2] == 0.06 and l.x[3] == 0.0 and l.y[4] == -0.03,
  "Lednicer is stored in Selig order, the leading edge once")
local stored = airfoil.read(airfoil.path("led"))
ok(stored:match("^TEST LEDNICER\n# a comment\n"), "the name and comments are kept")

-- shapes refused
local cw = "cw\n1 0\n0.5 -0.03\n0 0\n0.5 0.06\n1 0\n"
ok(not airfoil.import(cw, "cw"), "clockwise points are refused")
local cowl = "cowl\n0 0\n0.3 0.05\n0.6 0.06\n0.8 0.05\n1 0.03\n"
ok(not airfoil.import(cowl, "cowl"), "a leading edge at an end is refused")
ok(not airfoil.import("x\n1 0\n0 0\n", "short"), "too few points are refused")
ok(not airfoil.import("x\n1 0\n0.5 a\n", "junk"), "a line that isn't x y is refused")

-- the quality report
local q = airfoil.quality()
ok(next(q) == nil, "no report yet")
ok(airfoil.set_quality(q, "e387", { points = 61, c160 = 12.3 }), "a record is appended")
airfoil.set_quality(q, "sd7037", { points = 70, c160 = 45.0, c240 = 41.5 })
airfoil.set_quality(q, "led", { points = 5, c160 = 50.0, c240 = 30.0 })
local q2 = airfoil.quality()
ok(q2.e387.points == 61 and q2.e387.c160 == 12.3 and q2.e387.c240 == nil, "a record reads back")
ok(not airfoil.poor(q2.e387) and airfoil.poor(q2.sd7037) and not airfoil.poor(q2.led),
  "poor: over 40 degrees at 240 nodes too")
airfoil.set_quality(q2, "e387", { points = 61, c160 = 12.0 })
local q3 = airfoil.quality()
ok(q3.e387.c160 == 12.0 and q3.sd7037.c240 == 41.5, "a record replaced, the others kept")
local lines = select(2, airfoil.read(tmp .. "/db/quality.txt"):gsub("\n", ""))
ok(lines == 3, "one line an entry")

os.execute("rm -rf '" .. tmp .. "'")
print(("%d passed, %d failed"):format(passed, failed))
os.exit(failed == 0 and 0 or 1)
