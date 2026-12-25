-- vlm's tests under plain Lua 5.5: lua vlm/tests/vlm.lua [case ...] (from apps/).
-- Each case in vlm/tests/avl/cases.txt is run as AVL 3.52 ran it (vlm/tests/avl/README.md), and the results
-- are written in AVL's machine-readable layouts and compared with AVL's own files: the text must be
-- the same, the numbers the same to 1e-10 of their size (or of a thousandth of the file's largest
-- number, for the ones that are rounding noise around zero). The count of numbers that are the same to the last bit
-- is printed too: on x86-64 with gfortran's arithmetic, all of them are, but for about 150 of the
-- geomfw cases' (the .avl files vlm/fromgeom.lua writes from geom configurations, vlm/tests/fromgeom.lua),
-- which differ in the last bit or two (1e-15 relative), or are rounding noise around zero.
package.path = "vlm/?.lua;files/?.lua;vlm/tests/?.lua;" .. package.path
local files = require("fs")
local avlfile = require("avlfile")
local oper = require("oper")
local solve = require("solve")
local output = require("output")

local REF = "vlm/tests/avl/"
local passed, failed = 0, 0
local function ok(cond, what)
  if cond then passed = passed + 1 else failed = failed + 1 print("FAIL  " .. what) end
end

local NUM = "[%+%-]?%d%.%d+E[%+%-]%d+"

-- Text with its numbers taken out, and the numbers.
local function split(text)
  local nums = {}
  for x in text:gmatch(NUM) do nums[#nums + 1] = tonumber(x) end
  return (text:gsub(NUM, "#"):gsub("[ \t]+", " "):gsub(" \n", "\n")), nums
end

-- Compares the port's text with AVL's file: returns pass, a note, and the exact count. The first
-- skip numbers (the reference area and so on, larger than the results) don't count as the largest.
-- floor: the least size a number is compared by, as a part of the largest (0.001).
local function compare(mine, path, tol, skip, floor)
  local f = io.open(path, "rb")
  if not f then return false, "no reference " .. path end
  local theirs = f:read("a")
  f:close()
  local t1, n1 = split(mine)
  local t2, n2 = split(theirs)
  if t1 ~= t2 then
    local l1, l2 = {}, {}
    for l in t1:gmatch("[^\n]*") do l1[#l1 + 1] = l end
    for l in t2:gmatch("[^\n]*") do l2[#l2 + 1] = l end
    for i = 1, math.max(#l1, #l2) do
      if l1[i] ~= l2[i] then
        return false, ("line %d: %q, AVL %q"):format(i, l1[i] or "", l2[i] or "")
      end
    end
  end
  local scale = 0
  for i = 1 + (skip or 0), #n2 do scale = math.max(scale, math.abs(n2[i])) end
  local exact, worst, wi = 0, 0, 0
  for i = 1, #n2 do
    if n1[i] == n2[i] then exact = exact + 1 end
    local d = math.abs(n1[i] - n2[i]) / math.max(math.abs(n2[i]), (floor or 1e-3) * scale, 1e-300)
    if d > worst then worst, wi = d, i end
  end
  return worst <= (tol or 1e-10), ("number %d of %d: %.17g, AVL %.17g"):format(wi, #n2, n1[wi] or 0, n2[wi] or 0),
    exact, #n2
end

-- Settings like "a:c=0.6", as AVL's "a c 0.6": variable a (alpha) set by constraint c (CL).
local VARS = { a = 1, b = 2, r = 3, p = 4, y = 5 }
local function apply(g, rc, setting)
  local v, c, val = setting:match("^(%w+):(%w+)=(.+)$")
  local iv = VARS[v] or oper.IVTOT + tonumber(v:match("^d(%d+)$"))
  local ic = oper.ICTOT + (tonumber(c:match("^d(%d+)$") or "") or 0)
  for n, key in ipairs(oper.CONKEY) do if key == c:upper() then ic = n end end
  rc.icon[iv] = ic
  rc.conval[ic] = tonumber(val)
end

local only = {}
for _, a in ipairs(arg) do only[a] = true end
-- What compare leaves out of a file's largest number, and its floor, by the file's kind.
local SKIP = { hm = 2, fb = 6 }
local FLOOR = { fb = 1e-6 }
local exact, total, cases = 0, 0, 0
local t0 = os.clock()

-- Runs the cases of cases.txt that pick(name) accepts and compares their files with AVL's, to
-- tol (default 1e-10); counts the exact numbers when count is set. In single precision a control's
-- hinge moment that is zero by symmetry is the difference of its two sides' (an aileron's), so it
-- comes out as their rounding: hmfloor 1 compares it by the size of the largest hinge moment.
local function run_cases(pick, tol, count, hmfloor)
  for line in io.lines(REF .. "cases.txt") do
    local name, input, also, rest = line:match("^(%S+)%s+(%S+)%s+(%S+)%s*(.*)$")
    if name and name ~= "#" and pick(name) then
      if count then cases = cases + 1 end
      local g, err = avlfile.load(REF .. input .. ".avl", files.read)
      ok(g, name .. ": " .. tostring(err))
      if g then
        local s, rc = oper.prepare(g)
        for setting in rest:gmatch("%S+") do apply(g, rc, setting) end
        local r, msg = oper.exec(g, s, rc, 20)
        ok(r and not msg, name .. ": " .. tostring(msg))
        local d = oper.derivatives(g, s, r)
        local outs = { ft = output.mrftot(g, s, r, rc, "TOT"), st = output.mrfst(g, s, r, rc, d) }
        if also:find("fs") then outs.fs = output.mrfstrp(g, s, r) end
        if also:find("hm") then outs.hm = output.mrfhinge(g, r) end
        if also:find("fb") then             -- AVL prints blank titles
          outs.fb = output.mrfbody(g, s, r):gsub("(\nBODY\n)[^\n]*", "%1")
        end
        for _, k in ipairs({ "ft", "st", "fs", "hm", "fb" }) do
          if outs[k] then
            local pass, note, ex, n = compare(outs[k], REF .. name .. "." .. k, tol, SKIP[k],
              k == "hm" and hmfloor or FLOOR[k])
            if os.getenv("VLM_TEST_VERBOSE") and count and ex ~= n then print(name .. "." .. k, ex, n, note) end
            ok(pass, ("%s.%s: %s"):format(name, k, note))
            if count then exact, total = exact + (ex or 0), total + (n or 0) end
          end
        end
      end
    end
  end
end

run_cases(function(name) return next(only) == nil or only[name] end, nil, true)

-- the board's way: sos.la's LU, solve and mv, here a Lua stand-in (vlm/tests/fakela.lua). In doubles
-- only the LU's pivoting differs from AVL's; in single precision the firmware's results, which
-- agree with this stand-in's to about 1e-12, are within 1e-4 of AVL's (the worst seen is 3e-5).
if next(only) == nil then
  local fakela = require("fakela")
  local small = { pods = true, podsym = true, plane = true, plane_lat = true, cdcl_surf = true, zsym = true, ysym = true,
    vanilla = true, fw_trim = true }
  solve.la = fakela(false)
  run_cases(function(name) return small[name] end, 1e-10)
  small.vanilla, small.fw_trim = nil, nil              -- single precision is slow in Lua
  solve.la = fakela(true)
  run_cases(function(name) return small[name] end, 1e-4, nil, 1)
  solve.la = nil
end

-- the reader's messages ----------------------------------------------------------------------
if next(only) == nil then
  local head = "t\n0\n0 0 0\n1 1 1\n0 0 0\n"
  local g = avlfile.parse(head .. "BODY\nb\n4 1\nBFIL\nx.dat\nTRAN\n1 0 0\n", files.read, REF)
  ok(g and g.nbody == 0 and g.warnings[1]:find("body b left out", 1, true)
    and g.warnings[2]:find("misplaced"), "a body whose file is missing is left out with a warning")
  g = avlfile.parse(head .. "BODY\nb\n4 1\nBODY\nc\n5 1\nBFIL\nsub.dat\n", files.read, REF)
  ok(g and g.nbody == 1 and g.body[1].title == "c" and g.body[1].nl == 5 and #g.warnings == 1
    and g.warnings[1]:find("no shape"), "a body without a shape is left out with a warning")
  local bad, why = avlfile.parse(head .. "BODY\nb\n4 1\nYDUP\n0\nBFIL\nsub.dat\n", files.read, REF)
  ok(not bad and why:find("symmetry plane"), "a body on its own mirror plane is an error")
  bad, why = avlfile.parse(head:gsub("0 0 0", "1 0 0", 1) .. "BODY\nb\n4 1\nYDUP\n0\n", files.read, REF)
  ok(not bad and why:find("Redundant y"), "a body duplicated about a Y symmetry plane is an error")
  ok(not avlfile.parse(head .. "BODY\nb\nx\n", files.read, REF), "a bad BODY line is an error")
  ok(not avlfile.load(REF .. "nonesuch.avl", files.read), "a missing file is an error")
end

-- the commands ------------------------------------------------------------------------------
if next(only) == nil then
  package.loaded.cli = nil
  local cli = require("cli")
  local function session(lines)
    local out, i = {}, 0
    cli(function() i = i + 1 return lines[i] end, function(t) out[#out + 1] = t end, {})
    return table.concat(out, "\n")
  end
  local tmp = os.tmpname()
  local text = session({ "a 3", "load " .. REF .. "flywing.avl", "st", "x", "a c 0.4", "d1 pm 0",
    "d2 c 0", "zz", "d9 1", "a q 1", "mach 1.5", "x", "ft " .. tmp .. ".ft", "st " .. tmp .. ".st",
    "fs " .. tmp .. ".fs", "hm " .. tmp .. ".hm", "hm", "fb", "case", "quit", "x" })
  ok(text:find("no configuration: 'load <file>'", 1, true), "a variable before load is refused")
  ok(text:find("320 vortices, 2 controls\n  d1  elevon\n  d2  aileron", 1, true), "load: the summary")
  ok(text:find("not solved yet: 'x'", 1, true), "st before x is refused")
  ok(text:find("no bodies in this configuration", 1, true), "fb without bodies")
  ok(text:find("CL is already set by alpha", 1, true), "a constraint used twice is refused")
  ok(text:find("unknown command 'zz'", 1, true) and text:find("unknown variable 'd9'", 1, true)
    and text:find("unknown constraint 'q'", 1, true), "unknown names are refused")
  ok(text:find("Mach is from 0 to below 1", 1, true), "a supersonic Mach is refused")
  ok(text:find("CLtot =   0.40000", 1, true) and text:find("elevon          =  -1.82819", 1, true),
    "x trims for CL and Cm")
  ok(text:find("elevon       -> Cm pitchmom  = 0", 1, true), "case lists the constraints")
  ok(text:find(" elevon            0.5558E-03     -1.828", 1, true), "hm: AVL's screen layout")
  local fb = session({ "load " .. REF .. "pods.avl", "mach 0", "a a 4", "fb", "x", "fb", "quit" })
  ok(fb:find(" 2 controls, 3 bodies\n", 1, true),
    "load: the bodies in the summary")
  ok(fb:find("  2%s+0%.483375%s+0%.079966%s+0%.001111.*Pod %(YDUP%)\n") and fb:find("Fuselage\n"),
    "fb: AVL's screen columns, and the bodies' titles")
  for _, k in ipairs({ "ft", "st", "fs", "hm" }) do
    local f = io.open(tmp .. "." .. k, "rb")
    local mine = f and f:read("a") or ""
    if f then f:close() end
    local pass, note = compare(mine, REF .. "fw_trim." .. k)
    ok(pass, "the written " .. k .. " file is AVL's: " .. note)
    os.remove(tmp .. "." .. k)
  end
  os.remove(tmp)
  text = session({ "load " .. REF .. "nonesuch.avl" })
  ok(text:find("nonesuch.avl") and not text:find("vortices"), "load: a missing file is reported")
end

print(("%d cases, %d of %d numbers the same to the last bit, %.1f s"):format(cases, exact, total,
  os.clock() - t0))
print(("%d passed, %d failed"):format(passed, failed))
os.exit(failed == 0 and 0 or 1)
