-- foil's tests under plain Lua 5.5: lua tests/foil.lua (from the repository's top directory).
-- Results are compared with XFOIL's own (tests/xfoil/README.md says how they were made).
package.path = "foil/?.lua;airfoils/?.lua;files/?.lua;" .. package.path
local naca = require("naca")
local panel = require("panel")
local inviscid = require("inviscid")
local la = require("la")
local spline = require("spline")
local viscous = require("viscous")

local REF = "tests/xfoil/"
local DEG = math.pi / 180
local passed, failed = 0, 0
local function ok(cond, what)
  if cond then passed = passed + 1 else failed = failed + 1 print("FAIL  " .. what) end
end

local function read(path)
  local f = assert(io.open(path, "rb"))
  local s = f:read("a")
  f:close()
  return s
end

-- Rows of numbers from an XFOIL output file (lines that start with a number).
local function rows(path)
  local t = {}
  for line in io.lines(path) do
    if line:match("^%s*%-?%d") then
      local r, all = {}, true
      for w in line:gmatch("%S+") do
        local v = tonumber(w)
        if v then r[#r + 1] = v else all = false end
      end
      if all then t[#t + 1] = r end
    end
  end
  return t
end

local function nodes_match(f, path)
  local r, worst = rows(path), 0
  if #r ~= f.n then return false, ("%d nodes, XFOIL %d"):format(f.n, #r) end
  for i, p in ipairs(r) do
    worst = math.max(worst, math.abs(f.x[i] - p[1]), math.abs(f.y[i] - p[2]))
  end
  return worst <= 5.1e-8, ("nodes differ by %.2g"):format(worst)
end

local function polar_match(st, path)
  local worst = 0
  for _, p in ipairs(rows(path)) do
    assert(inviscid.specal(st, p[1] * DEG))
    worst = math.max(worst, math.abs(st.cl - p[2]) / 5e-5, math.abs(st.cm - p[5]) / 5e-5,
                     math.abs(st.cdp - p[4]) / 5e-6)
  end
  return worst <= 1.01, ("polar differs by %.2f units in the last place"):format(worst)
end

local function cp_match(st, path)
  local r, worst = rows(path), 0
  for i, p in ipairs(r) do worst = math.max(worst, math.abs(st.cpi[i] - p[2])) end
  return #r == st.n and worst <= 5.1e-6, ("Cp differs by %.2g"):format(worst)
end

-- splines and the LU solver ---------------------------------------------------------------------
do
  local x, s, xs = {}, {}, {}
  for i = 1, 11 do s[i] = (i - 1) / 10; x[i] = s[i] ^ 3 end
  spline.segspl(x, xs, s, 11)
  ok(math.abs(spline.seval(0.55, x, xs, s, 11) - 0.55 ^ 3) < 2e-3, "spline of x^3")
  ok(math.abs(spline.seval(0.3, x, xs, s, 11) - 0.027) < 1e-15, "spline passes through its points")
  local a = {{2, 1, 1}, {4, -6, 0}, {-2, 7, 2}}
  local b = {5, -2, 9}
  local indx = assert(la.ludcmp(a, 3))
  la.baksub(a, 3, indx, b)
  ok(math.abs(b[1] - 1) < 1e-12 and math.abs(b[2] - 1) < 1e-12 and math.abs(b[3] - 2) < 1e-12, "LU solve")
  ok(not la.ludcmp({{1, 2}, {2, 4}}, 2), "a singular matrix is refused")
end

-- NACA sections, paneled, against XFOIL ---------------------------------------------------------
for _, d in ipairs({"0012", "4412", "23012"}) do
  local x, y, n, name = naca.section(d)
  ok(n == 245 and name == "NACA " .. d, d .. ": 245 buffer points")
  local f, warn = panel.pangen({x = x, y = y, n = n, name = name})
  ok(not warn and not f.sharp, d .. ": paneling converges, blunt TE")
  ok(nodes_match(f, REF .. "n" .. d .. "_pane.dat"))
  local st = inviscid.new(f)
  ok(polar_match(st, REF .. "n" .. d .. "_inv.pol"))
  for _, a in ipairs({4, 10}) do
    assert(inviscid.specal(st, a * DEG))
    ok(cp_match(st, REF .. "n" .. d .. "_a" .. a .. ".cp"))
  end
end
ok(not naca.section("2412x") and not naca.section("26012") and not naca.section("123"),
   "bad NACA designations are refused")

-- compressibility (Karman-Tsien) --------------------------------------------------------------
do
  local x, y, n, name = naca.section("4412")
  local st = inviscid.new(panel.pangen({x = x, y = y, n = n, name = name}), {mach = 0.5})
  ok(polar_match(st, REF .. "n4412_m05.pol"))
  assert(inviscid.specal(st, 2 * DEG))
  ok(cp_match(st, REF .. "n4412_m05_a2.cp"))
end

-- a loaded file: as given (sharp TE, 61 points), and repaneled ----------------------------------
do
  local b = assert(panel.parse(read(REF .. "e387.dat")))
  ok(b.name == "E387" and b.n == 61, "e387.dat read: name and points")
  local f = panel.copy(b)
  ok(f.sharp and f.n == 61, "E387 as given: 61 nodes, sharp TE")
  ok(nodes_match(f, REF .. "e387_pane.dat"))
  local amax = panel.cang(f.x, f.y, f.n)
  ok(math.abs(amax - 52.5) < 0.05, "the coarse leading edge's corner angle, as XFOIL warns: " .. amax)
  local st = inviscid.new(f)
  ok(polar_match(st, REF .. "e387_inv.pol"))
  assert(inviscid.specal(st, 5 * DEG))
  ok(cp_match(st, REF .. "e387_a5.cp"))
  assert(inviscid.speccl(st, 0.8))
  ok(math.abs(st.alfa / DEG - 3.292) < 5e-4 and math.abs(st.cl - 0.8) < 1e-9, "cl 0.8: alpha as XFOIL")
  ok(cp_match(st, REF .. "e387_cl08.cp"))

  local fp = panel.pangen(b)
  ok(nodes_match(fp, REF .. "e387_pp.dat"))
  local sp = inviscid.new(fp)
  ok(polar_match(sp, REF .. "e387_pinv.pol"))
  assert(inviscid.specal(sp, 5 * DEG))
  ok(cp_match(sp, REF .. "e387_pa5.cp"))
end

-- viscous: whole sequences, as XFOIL ran them, point by point -------------------------------------
-- Runs the sequence (spec "alfa" or "cl") with 25 iterations a point, as XFOIL's ASEQ and CSEQ,
-- and compares the converged points with XFOIL's polar: the same points, the same numbers.
-- With the solver's matrices in single precision (sos.la, la.single), the transition's station
-- index (Top_Itr, Bot_Itr) may differ by up to 0.001 of a station (its 4th decimal resolves
-- about a millionth of the chord, finer than Top_Xtr's); the rest still agrees.
local function viscous_polar(st, path, spec, a1, a2, da, iters)
  local ref, got = rows(path), {}
  local worst = 0
  for k = 0, math.floor((a2 - a1) / da + 0.5) do
    local value = a1 + k * da
    local conv
    if spec == "alfa" then conv = viscous.alfa(st, value * DEG, iters or 25)
    else conv = viscous.cl(st, value, iters or 25) end
    if conv then
      local v = st.v
      got[#got + 1] = {st.alfa / DEG, st.cl, st.cd, st.cdp, st.cm, v.xoctr[1], v.xoctr[2],
                       v.tindex[1], v.tindex[2]}
    end
  end
  if #got ~= #ref then return false, ("%d points converged, XFOIL %d"):format(#got, #ref) end
  local unit = {5e-4, 5e-5, 5e-6, 5e-6, 5e-5, 5e-5, 5e-5, 5e-5, 5e-5}
  if la.single.vm then unit[8], unit[9] = 1e-3, 1e-3 end
  for i, r in ipairs(ref) do
    for j = 1, 9 do
      worst = math.max(worst, math.abs(got[i][j] - r[j]) / unit[j])
    end
  end
  return worst <= 1.01, ("%s: viscous polar differs by %.2f units in the last place"):format(path, worst)
end

local function quiet(st, opts)
  local v = viscous.setup(st, opts)
  local nwarn = 0
  v.warn = function() nwarn = nwarn + 1 end
  v.note = function() end
  return v
end

do
  local x, y, n, name = naca.section("4412")
  local f = panel.pangen({x = x, y = y, n = n, name = name})
  local st = inviscid.new(f)
  assert(inviscid.ggcalc(st))
  quiet(st, {re = 1e6, xtr_top = 0.05, xtr_bot = 0.05})
  local ref = rows(REF .. "n4412_vxtr.pol")
  local worst = 0
  for i, a in ipairs({0, 4}) do
    ok(viscous.alfa(st, a * DEG, 20), "forced transition: alfa " .. a .. " converges")
    worst = math.max(worst, math.abs(st.cl - ref[i][2]) / 5e-5, math.abs(st.cd - ref[i][3]) / 5e-6,
                     math.abs(st.cm - ref[i][5]) / 5e-5, math.abs(st.v.xoctr[1] - 0.05) / 5e-5)
    -- the boundary layer along the airfoil and wake, against XFOIL's DUMP
    local bl, v, bw = rows(REF .. "n4412_vxtr_a" .. a .. ".bl"), st.v, 0
    for k, r in ipairs(bl) do
      local is, ibl
      if k <= f.n then
        is = st.gam[k] < 0 and 2 or 1
        ibl = is == 1 and v.iblte[1] - k + 1 or v.iblte[2] + k - f.n
      else
        is, ibl = 2, v.iblte[2] + k - f.n
      end
      bw = math.max(bw, math.abs(v.dstr[is][ibl] - r[5]) / 5e-7, math.abs(v.thet[is][ibl] - r[6]) / 5e-7,
                    math.abs(f.s[k] - r[1]) / 5e-6, math.abs(f.y[k] - r[3]) / 5e-6)
      if k <= f.n then bw = math.max(bw, math.abs(v.tau[is][ibl] / 0.5 - r[7]) / 5e-7) end
    end
    ok(#bl == f.n + v.nw and bw <= 1.01,
       ("forced transition, alfa %d: delta*, theta, Cf and the wake as XFOIL (%.2f units)"):format(a, bw))
  end
  ok(worst <= 1.01, ("forced transition: CL, CD, CM as XFOIL (%.2f units)"):format(worst))
  ok(viscous_polar(st, REF .. "n4412_vxtr.pol", "alfa", 6, 10, 2) == false,
     "(a part of a polar is told apart from the whole)")

  local s2 = inviscid.new(f)
  assert(inviscid.ggcalc(s2))
  quiet(s2, {re = 1e6})
  ok(viscous_polar(s2, REF .. "n4412_v.pol", "alfa", 0, 12, 2))
  local s3 = inviscid.new(f)
  assert(inviscid.ggcalc(s3))
  quiet(s3, {re = 1e6})
  ok(viscous_polar(s3, REF .. "n4412_vcl.pol", "cl", 0.3, 1.2, 0.3))
end

do
  local x, y, n, name = naca.section("0012")
  local st = inviscid.new(panel.pangen({x = x, y = y, n = n, name = name}))
  assert(inviscid.ggcalc(st))
  quiet(st, {re = 3e6})
  ok(viscous_polar(st, REF .. "n0012_v3e6.pol", "alfa", -2, 14, 2))
end

do
  local st = inviscid.new(panel.pangen(assert(panel.parse(read(REF .. "e387.dat")))))
  assert(inviscid.ggcalc(st))
  quiet(st, {re = 2e5})
  ok(viscous_polar(st, REF .. "e387_pv2e5.pol", "alfa", -2, 10, 1))
end

-- reading coordinates --------------------------------------------------------------------------
do
  -- TE, bottom, LE, top: clockwise, so reversed to TE, top, LE, bottom
  local cw = "name\n1 0\n0.5 -0.05\n0 0\n0.5 0.06\n1 0.001\n"
  local b = assert(panel.parse(cw))
  ok(b.name == "name" and b.y[1] == 0.001 and b.y[2] == 0.06 and b.y[4] == -0.05,
     "clockwise points are reversed")
  local ccw = assert(panel.parse("1 0.001\n0.5 0.06\n0 0\n0.5 -0.05\n1 0\n", "fallback"))
  ok(ccw.name == "fallback" and ccw.y[2] == 0.06, "counterclockwise points are kept; the name given")
  local _, why = panel.parse("1 0\n0.5 x\n")
  ok(why and why:find("line 2"), "a bad line is reported: " .. tostring(why))
  ok(not panel.parse("1 0\n0 0\n"), "too few points are refused")
end

-- cadd: points added at the corners, as XFOIL's GDES CADD -----------------------------------------
do
  local refine = require("refine")
  local b = assert(panel.parse(read(REF .. "e387.dat")))
  local x, y, n = refine.cadd(b.x, b.y, b.n, 20, -0.1, 1.1)
  ok(n == 65, "cadd 20 adds 4 points to the E387, as XFOIL")
  ok(nodes_match({x = x, y = y, n = n}, REF .. "e387_cadd20.dat"))
end

-- the commands -------------------------------------------------------------------------------
do
  -- an airfoil database of its own, with the E387 and a biconvex section (a sharp leading edge)
  local airfoil = require("airfoil")
  local db = os.tmpname()
  os.remove(db)
  airfoil.setdir(db)
  assert(airfoil.import(read(REF .. "e387.dat"), "e387"))
  local bic = {"biconvex"}
  for i = 0, 40 do local xx = 1 - i / 40 bic[#bic + 1] = ("%.6f %.6f"):format(xx, 0.2 * xx * (1 - xx)) end
  for i = 1, 40 do local xx = i / 40 bic[#bic + 1] = ("%.6f %.6f"):format(xx, -0.2 * xx * (1 - xx)) end
  assert(airfoil.import(table.concat(bic, "\n"), "biconvex"))

  local cli = require("cli")
  local function session(lines)
    local out, i = {}, 0
    cli(function(prompt) i = i + 1; out[#out + 1] = prompt .. (lines[i] or "") return lines[i] end,
        function(s) out[#out + 1] = s end, {})
    return table.concat(out, "\n")
  end
  local pol = os.tmpname()
  local text = session({"alfa 2", "naca 4412", "alfa 4", "cl 0.8", "pacc " .. pol, "aseq 0 4 2",
                        "pacc", "aseq 0 1 -1", "mach 1.2", "mach 0.5", "alfa 2", "pane 5", "bogus", "quit"})
  ok(text:find("no airfoil: 'naca <digits>'"), "a solve without an airfoil is refused")
  ok(text:find("a =   4.000   CL =  0.9913   Cm =  %-0.1178"), "alfa 4 on the 4412")
  ok(text:find("a =   2.407   CL =  0.8000"), "cl 0.8")
  ok(text:find("a =   2.000   CL =  0.9098   Cm =  %-0.1344"), "Mach 0.5, as XFOIL")
  ok(text:find("the step must go") and text:find("from 0 to below 1") and text:find("from 20 to 360")
     and text:find("unknown command 'bogus'"), "bad input is refused")
  local p = rows(pol)
  ok(#p == 3 and p[3][1] == 4 and p[3][2] == 0.9913, "the polar file has the sequence's points")
  os.remove(pol)

  -- viscous
  local bl = os.tmpname()
  text = session({"naca 4412", "visc", "visc 1e6", "xtr 0.05 0.05", "pacc " .. pol, "re 2e6", "visc",
                  "alfa 0", "aseq 4 4 1", "pacc", "dump " .. bl, "iter 0", "visc", "alfa 4", "quit"})
  ok(text:find("visc <Re>: no Reynolds number yet") and text:find("close the polar first")
     and text:find("iter <n>"), "viscous settings: bad input is refused")
  ok(text:find("a =   0.000   CL =  0.4379   Cm =  %-0.0967   CD =   0.01154   CDf =   0.00914")
     and text:find("transition x/c: top 0.0500, bottom 0.0500"), "visc 1e6, xtr 0.05: as XFOIL")
  -- (the last iteration's rms is the arithmetic's noise: in single precision, other digits)
  ok(text:find(la.single.vm and "rms %d%.%d%d%de%-0%d" or "rms 9.109e%-08"), "the iterations are reported")
  ok(text:find("a =   4.000   CL =  0.9913   Cm =  %-0.1178   CDp ="), "visc again: inviscid")
  p = rows(pol)
  ok(#p == 2 and p[1][3] == 0.01154 and p[2][2] == 0.8712 and #p[2] == 9 and p[2][8] == 64.7134,
     "the viscous polar has CD and the transition points")
  local d = rows(bl)
  local ref = rows(REF .. "n4412_vxtr_a4.bl")
  ok(#d == #ref and d[1][5] == ref[1][5] and d[#d][6] == ref[#ref][6], "dump writes XFOIL's columns")
  os.remove(pol)
  os.remove(bl)

  -- load from the database, paneled; cadd
  text = session({"load E387", "load " .. REF .. "e387.dat", "load biconvex", "cadd", "load nosuch",
                  "load naca2412", "quit"})
  ok(select(2, text:gsub("E387: 160 nodes, paneled", "")) == 2, "load: a name from the database or a file, paneled")
  ok(text:find("biconvex: 240 nodes, paneled %(a corner over 40 degrees at 160%)")
     and text:find("warning: a panel corner of"), "load: 240 nodes when 160 leave a corner over 40")
  ok(text:find("points added at corners over") and text:find("refined and paneled"), "cadd")
  ok(text:find("nosuch: no such file, nor in the airfoil database"), "load: a missing name")
  ok(text:find("NACA 2412: 160 nodes"), "load: a NACA name is generated")
  os.execute("rm -rf '" .. db .. "'")
end

print(("%d passed, %d failed"):format(passed, failed))
os.exit(failed == 0 and 0 or 1)
