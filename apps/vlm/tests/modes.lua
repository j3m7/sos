-- modes.lua: mass files, run case files, trim setups and eigenmodes against AVL 3.52's
-- (avl/modes.txt; the references are from an AVL built with avl/modes.patch, which writes all
-- digits), and their commands' sessions: lua vlm/tests/modes.lua [case ...]
local here = arg[0]:match("^(.*)/[^/]*$") or "."
package.path = here .. "/../?.lua;" .. here .. "/../../airfoils/?.lua;" .. here .. "/../../files/?.lua;" .. here .. "/?.lua;" .. package.path
local avlfile = require("avlfile")
local oper = require("oper")
local solve = require("solve")
local files = require("fs")
local eispack = require("eispack")
local mass = require("mass")
local mode = require("mode")
local flight = require("flight")
local REF = here .. "/avl/"
local VERBOSE = os.getenv("VLM_TEST_VERBOSE")

-- the system matrices computed, for the comparison
local systems = {}
local sysmat = mode.sysmat
function mode.sysmat(...)
  local a, b = sysmat(...)
  systems[#systems + 1] = { a, b }
  return a, b
end

local passed, failed = 0, 0
local function ok(cond, what, note)
  if cond then passed = passed + 1 return end
  failed = failed + 1
  print("FAIL  " .. what .. (note and ": " .. note or ""))
end
local abs, max = math.abs, math.max
local DTR = 4 * math.atan(1) / 180

-- flight.lua on configuration input, as cli.lua holds it; out collects what it says.
local function commands(input)
  local g = assert(avlfile.load(REF .. input .. ".avl", files.read))
  local s, rc = oper.prepare(g)
  local c = { g = g, out = {}, runs = {} }
  local forces
  c.F = flight({
    g = g, say = function(t) c.out[#c.out + 1] = t end,
    need = function(v, err) if not v then error(tostring(err), 0) end return v end,
    num = function(w, what) return assert(tonumber(w), what) end,
    rc = function() return rc end, use = function(r) rc, forces = r, nil end,
    finds_speed = function() end, solved = function() return s, forces end,
    reset = function() s = oper.state(g) end,
    solve = function(r, niter)
      rc = r
      local msg
      forces, msg = oper.exec(g, s, r, niter)
      if not msg then
        rc.cl = forces.cltot
        c.runs[#c.runs + 1] = { rc = r, alfa = s.alfa, beta = s.beta, wrot = { table.unpack(s.wrot) } }
      end
      return s, forces, msg
    end })
  c.rc = function() return rc end
  return c
end

-- The numbers of an .eg file: a list of run cases {par, a (12 rows and the controls), modes}.
local function reference(name)
  local cases, c = {}, nil
  local f = assert(io.open(REF .. name .. ".eg"))
  for line in f:lines() do
    local t = {}
    for x in line:gmatch("%S+") do t[#t + 1] = tonumber(x) end
    if line:find("^MODES") then
      c = { par = {}, a = {}, modes = {} }
      cases[#cases + 1] = c
    elseif #c.par < 30 then
      c.par[#c.par + 1] = t[1]
    elseif #c.a < 12 then
      c.a[#c.a + 1] = t
    elseif not c.n then
      c.n = t[1]
    else
      c.modes[#c.modes + 1] = t
    end
  end
  f:close()
  return cases
end

-- What is compared: numbers and how many are the same to the last bit, by kind; and the worst
-- relative differences.
local count, worst = {}, {}
local function tally(kind, a, b, scale)
  local n = count[kind] or { 0, 0 }
  count[kind] = n
  n[1], n[2] = n[1] + 1, n[2] + (a == b and 1 or 0)
  local d = abs(a - b) / max(abs(b), scale)
  worst[kind] = max(worst[kind] or 0, d)
  return d
end

-- The largest difference of two eigenvectors, each a list of re, im, after the second is turned
-- and scaled onto the first (an eigenvector's phase and length are free): relative to its largest
-- component.
local function vectors(m, t)
  local rr, ri, tt = 0, 0, 0             -- <t, m> and <t, t>
  for i = 1, 12 do
    local tr, ti = t[2 * i + 1], t[2 * i + 2]
    rr = rr + tr * m.vr[i] + ti * m.vi[i]
    ri = ri + tr * m.vi[i] - ti * m.vr[i]
    tt = tt + tr * tr + ti * ti
  end
  local cr, ci = rr / tt, ri / tt
  local big, d = 0, 0
  for i = 1, 12 do
    local tr, ti = t[2 * i + 1], t[2 * i + 2]
    big = max(big, abs(m.vr[i]), abs(m.vi[i]))
    d = max(d, abs(cr * tr - ci * ti - m.vr[i]), abs(cr * ti + ci * tr - m.vi[i]))
  end
  return d / big
end

-- systol: the tolerance of the system matrix's entries, each relative to its size or to 1/1000
-- of its row's largest.
local function check_run(name, i, g, run, ref, tol, systol)
  local rc = run.rc
  local w = run.wrot
  local par = { run.alfa / DTR, run.beta / DTR, w[1] * 0.5 * g.bref,
    w[2] * 0.5 * g.cref, w[3] * 0.5 * g.bref }
  for k = 6, 30 do par[k] = rc[mass.PARAMS[k][2]] end
  local d, big = 0, 0
  for k = 1, 30 do d = max(d, tally("parameters", par[k], ref.par[k], 1e-3)) end
  ok(d <= tol, name .. " run " .. i .. ": the parameters", tostring(d))
  d = 0
  for ie = 1, 12 do
    big = 0
    for j = 1, #ref.a[ie] do big = max(big, abs(ref.a[ie][j])) end
    for j = 1, #ref.a[ie] do
      local x = j <= 12 and run.sys[1][ie][j] or run.sys[2][ie][j - 12]
      d = max(d, tally("system matrix", x, ref.a[ie][j], 1e-3 * big))
    end
  end
  ok(d <= (systol or tol), name .. " run " .. i .. ": the system matrix", tostring(d))
  ok(#rc.modes == ref.n, name .. " run " .. i .. ": the number of modes", #rc.modes .. ", AVL " .. ref.n)
  -- each of AVL's modes against the nearest of ours
  d, big = 0, 0
  local same, exact = true, true
  for j, t in ipairs(ref.modes) do
    local best, bd
    for k, m in ipairs(rc.modes) do
      local e = (m.re - t[1]) ^ 2 + (m.im - t[2]) ^ 2
      if not bd or e < bd then best, bd = k, e end
    end
    same = same and best == j
    local m = rc.modes[best]
    local size = math.sqrt(t[1] * t[1] + t[2] * t[2])
    d = max(d, tally("eigenvalues", m.re, t[1], size), tally("eigenvalues", m.im, t[2], size))
    local v = vectors(m, t)
    big = max(big, v)
    worst.eigenvectors = max(worst.eigenvectors or 0, v)
    for e = 1, 12 do exact = exact and m.vr[e] == t[2 * e + 1] and m.vi[e] == t[2 * e + 2] end
  end
  ok(d <= tol, name .. " run " .. i .. ": the eigenvalues", tostring(d))
  ok(big <= tol, name .. " run " .. i .. ": the eigenvectors", tostring(big))
  if VERBOSE then
    print(("%s run %d: eigenvalues to %.1e, eigenvectors to %.1e%s%s"):format(name, i, d, big,
      same and "" or ", in another order", exact and ", vectors the same to the last bit" or ""))
  end
end

local function split(line)
  local w = {}
  for x in line:gmatch("%S+") do w[#w + 1] = x end
  return w
end

local VARS = { a = 1, b = 2, r = 3, p = 4, y = 5 }
local function run_case(line, tol, systol)
  local w = split(line)
  local name, input = w[1], w[2]
  local c = commands(input)
  if w[3] ~= "-" then c.F.mass({ "mass", REF .. w[3] }) end
  if w[4] ~= "-" then c.F.runfile({ "case", REF .. w[4] }) end
  if w[3] ~= "-" then c.F.mset({ "mset", "0" }) end
  for k = 5, #w do
    local v, con, val = w[k]:match("^(%w+):(%w+)=(.+)$")
    if v == "m" or v == "c1" or v == "c2" then
      c.F[v]({ v, con, val })
    else
      local iv = VARS[v] or oper.IVTOT + tonumber(v:match("^d(%d+)$"))
      local ic = oper.ICTOT + (tonumber(con:match("^d(%d+)$") or "") or 0)
      for n, key in ipairs(oper.CONKEY) do if key == con:upper() then ic = n end end
      c.rc().icon[iv], c.rc().conval[ic] = ic, tonumber(val)
    end
  end
  systems = {}
  c.F.n({ "n", "0" })
  local ref = reference(name)
  ok(#c.runs == #ref, name .. ": run cases solved", #c.runs .. ", AVL " .. #ref)
  for i, run in ipairs(c.runs) do
    run.sys = systems[i]
    check_run(name, i, c.g, run, ref[i], tol, systol)
  end
  return c
end

local only = {}
for _, a in ipairs(arg) do only[a] = true end
local t0 = os.clock()
for line in io.lines(REF .. "modes.txt") do
  if not line:find("^#") and (next(only) == nil or only[line:match("^%S+")]) then run_case(line, 1e-10) end
end
for _, k in ipairs({ "parameters", "system matrix", "eigenvalues" }) do
  if count[k] then
    print(("%s: %d of %d the same to the last bit, the rest to %.1e"):format(k, count[k][2], count[k][1], worst[k]))
  end
end
if worst.eigenvectors then print(("eigenvectors: to %.1e, turned and scaled alike"):format(worst.eigenvectors)) end


-- the board's way (sos.la, here vlm/tests/fakela.lua): in doubles, and in single precision, there to
-- 1e-4 as the forces in vlm/tests/vlm.lua, and 1e-3 for the system matrix's small entries
if next(only) == nil then
  count, worst = {}, {}
  local small = { plane_m = true, pods_m = true, vanilla_m = true, fw_m = true }
  for _, single in ipairs({ false, true }) do
    solve.la = require("fakela")(single)
    for line in io.lines(REF .. "modes.txt") do
      if small[line:match("^%S+")] then run_case(line, single and 1e-4 or 1e-10, single and 1e-3) end
    end
    print((single and "sos.la, single: " or "sos.la, double: ") .. ("parameters to %.1e, system %.1e, eigenvalues %.1e, eigenvectors %.1e")
      :format(worst.parameters, worst["system matrix"], worst.eigenvalues, worst.eigenvectors))
    worst = {}
  end
  solve.la = nil
end

-- the readers ---------------------------------------------------------------------------------
if next(only) == nil then
  local u, notes = mass.read("Lunit = 0.5 ft\nMunit = x slug\n2 1 0 0\n! c\n2 3 0 0 1\nzz\n")
  ok(u and u.mass == 4 and u.cg[1] == 1 and u.lname == "ft" and u.mname == "Munit", "mass: the sums and the units")
  -- 2 of 2 a length of 1 from the CG, and Ixx 1: Iyy = 4, times 0.5^2
  ok(u and u.iner[1][1] == 0.25 and u.iner[2][2] == 1 and u.iner[3][3] == 1, "mass: the inertias about the CG")
  ok(#notes == 2 and notes[1]:find("line 2 ") and notes[2]:find("line 6 "), "mass: bad lines are named")
  ok(not mass.read("# nothing\n"), "mass: no mass is an error")

  local g = assert(avlfile.load(REF .. "plane.avl", files.read))
  local function new() return mass.defaults(oper.runcase(g), mass.new()) end
  local runs = { new() }
  local text = "velocity = 9\n Run case  1:  first\n alpha -> CL = 0.5\n elevator -> Cm pitchmom = 0.\n"
    .. " velocity = 20. m/s\n visc CL_u = 0.3\n visc CM_u = -0.1\n alpha = 4\n nonsense = 3\n warp -> CL = 1\n"
    .. " Run case  3:  third\n beta -> beta = 2\n Run case 40: no\n density = 5\n"
  local n = mass.readruns(text, runs, g, new)
  local a, c = runs[1], runs[3]
  ok(n and #runs == 3 and a.title == "first" and c.title == "third", "run cases: their numbers and titles")
  ok(a.icon[1] == 6 and a.conval[6] == 0.5 and a.vee == 20 and c.conval[2] == 2 and c.vee == 0 and c.rho == 1,
    "run cases: constraints and parameters")
  ok(a.clu == 0.3 and a.cla == 0 and a.cmu == -0.1 and a.cma == 0, "run cases: visc CL_u is not taken for visc CL_a")
  ok(#n == 3 and n[1]:find("nonsense") and n[2]:find("warp") and n[3]:find("40"), "run cases: what is unknown is named")
  local bad, why = mass.readruns(" Run case 1: x\n velocity = fast\n", { new() }, g, new)
  ok(not bad and why:find("line 2"), "run cases: a bad number is an error")
  a.icon[2] = 6
  ok(not mass.wellposed(a) and mass.wellposed(c), "a constraint used twice is ill-posed")

  -- the trim setups: V from CL, CL from V, a turn, a pull-up (vlm's own check of the balance)
  local rc, un = new(), mass.new()
  local q = function() return 0.5 * rc.rho * rc.vee ^ 2 * g.sref * rc.cl end
  rc.mass, rc.gee, rc.rho = 3.0, 9.8, 1.2
  ok(mass.trim(g, rc, un, 1, { "c", "0.5" }) and abs(q() / (3 * 9.8) - 1) < 1e-12, "c1: the speed from the CL")
  ok(mass.trim(g, rc, un, 1, { "b", "60", "v", "30" }) and abs(q() * 0.5 / (3 * 9.8) - 1) < 1e-12
    and abs(rc.fac - 2) < 1e-12, "c1: the CL from the speed in a 60 degree turn, 2 g")
  ok(abs(rc.conval[5] * 2 / g.bref * rc.rad - 0.5) < 1e-12 and rc.icon[1] == 6 and rc.conval[6] == rc.cl,
    "c1: the turn's yaw rate and the CL constraint")
  ok(mass.trim(g, rc, un, 2, { "c", "0.5", "l", "3" }) and abs(q() / (3 * 3 * 9.8) - 1) < 1e-12, "c2: 3 g")
  ok(not mass.trim(g, rc, un, 1, { "b", "95" }) and not mass.trim(g, rc, un, 1, { "l", "2" })
    and not mass.trim(g, rc, un, 2, { "c", "x" }), "c1, c2: bad parameters are refused")
end

-- the commands --------------------------------------------------------------------------------
if next(only) == nil then
  local cli = require("cli")
  local function session(lines)
    local out, i = {}, 0
    cli(function() i = i + 1 return lines[i] end, function(t) out[#out + 1] = t end, {})
    return table.concat(out, "\n")
  end
  local tmp = os.tmpname()
  local function written(name)
    local f = io.open(tmp .. name, "rb")
    local t = f and f:read("a") or ""
    if f then f:close() end
    os.remove(tmp .. name)
    return t
  end
  local t = session({ "n", "load " .. REF .. "plane.avl", "n", "mset", "w " .. tmp, "mass nonesuch", "m v 0", "m mn 1",
    "m zz 1", "m v", "mass " .. REF .. "plane.mass", "case " .. REF .. "plane.run", "mset 0", "7", "case nonesuch.run",
    "n 4", "n", "s", "s " .. tmp .. ".sys", "w " .. tmp .. ".eig", "a a 3", "x", "s " .. tmp .. ".s2", "m",
    "a c 0.5", "msho", "quit" })
  ok(t:find("no configuration", 1, true) == 1, "n before load is refused")
  ok(t:find("** Zero velocity", 1, true) and t:find("Eigenmodes not computed for run case 1", 1, true), "n without a speed says so")
  ok(t:find("no mass file read", 1, true) and t:find("no eigenmodes yet", 1, true) and t:find("cannot read nonesuch\n", 1, true)
    and t:find("cannot read nonesuch.run", 1, true), "mset, w, mass and case say what is missing")
  ok(t:find("must have velocity > 0", 1, true) and t:find("must have 0 < Mach < 0.999", 1, true)
    and t:find("no parameter ZZ", 1, true) and t:find("'m' lists the keys", 1, true), "m refuses bad parameters")
  ok(t:find("no run case 7: 1 to 1", 1, true) and t:find("no run case 4: 1 to 1", 1, true), "an unknown run case is refused")
  ok(t:find("Mass        =   0.1773      slug", 1, true) and t:find("Apparent mass, inertia", 1, true), "mass: AVL's layout")
  ok(t:find("\n  mode 1:  -44.6556       0.00000    \n", 1, true), "n: AVL's layout")
  ok(t:find("V   velocity  =  64.54      ft/s", 1, true), "m: the parameters, in the mass file's units")
  local eig, s1, s2 = written(".eig"), written(".sys"), written(".s2")
  local lines = {}
  for l in eig:gmatch("[^\n]+") do lines[#lines + 1] = l end
  local ref = reference("plane_m")[1]
  local same = #lines == 3 + ref.n and lines[3] == "#   Run case     Eigenvalue"
  for j, m in ipairs(ref.modes) do
    local i, re, im = (lines[3 + j] or ""):match("^ +(%d+) +(%S+) +(%S+) *$")
    same = same and i == "1" and abs(re - m[1]) <= 1e-7 * abs(m[1]) and abs(im - m[2]) <= 1e-7 * max(1, abs(m[2]))
  end
  ok(same, "w: AVL's eigenvalue file")
  ok(s1:find("%-32%.18") and s1 ~= s2 and s2:find("%-32%.18"), "s: the matrix, and a new one after a change")
  t = session({ "load " .. REF .. "bd.avl", "case " .. REF .. "bd.run", "3", "case", "m", "2", "quit" })
  ok(t:find(" >  3: 20 deg. bank", 1, true) and t:find("run case 3/7", 1, true) and t:find("bank      =  20.00", 1, true)
    and t:find(" >  2: 10 deg. bank", 1, true), "a number takes a run case")
  os.remove(tmp)
end

print(("%.1f s"):format(os.clock() - t0))
print(("%d passed, %d failed"):format(passed, failed))
os.exit(failed == 0 and 0 or 1)
