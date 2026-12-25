-- mass.lua: mass files, the run cases' dimensional parameters, run case files, and the trim
-- setups C1 and C2. Loaded when one of their commands is used.
-- From AVL 3.52 (Mark Drela and Harold Youngren, GPL-2.0-or-later): amass.f (MASGET, MASPUT,
-- MASSHO, APPGET, APPSHO, UNITSET), avl.f (RUNGET, RUNINI, PARNSET) and atrim.f (TRMSET).
--
-- A run case (oper.runcase) gets these fields: phi, the, psi (bank, elevation, heading, degrees),
-- vee, rho, gee, rad (turn radius), fac (load factor), mass, ixx, iyy, izz, ixy, iyz, izx (as
-- AVL's inertia matrix: ixy is minus the product of inertia), cla, clu, cma, cmu (derivatives
-- added by hand), cl (the last CL). They are in the units the mass file names; lengths of the
-- configuration, the CG's among them, stay in its own.

local avlfile = require("avlfile")
local oper = require("oper")
local fg = require("output").fg

local M = {}
local sqrt, sin, cos = math.sqrt, math.sin, math.cos
local PI = 4.0 * math.atan(1.0)
local DTR = PI / 180.0

-- Units, gravity, density, mass and inertia without a mass file (DEFINI, MASINI).
function M.new()
  local z = { 0.0, 0.0, 0.0 }
  local u = { l = 1.0, m = 1.0, t = 1.0, lname = "Lunit", mname = "Munit", tname = "Tunit",
    gee = 1.0, rho = 1.0, mass = 1.0, cg = z,
    iner = { { 1.0, 0.0, 0.0 }, { 0.0, 1.0, 0.0 }, { 0.0, 0.0, 1.0 } },
    amass = { z, z, z }, ainer = { z, z, z } }
  M.unitset(u)
  return u
end

-- UNITSET, the names: velocity, acceleration, inertia, density.
function M.unitset(u)
  u.vname = u.lname .. "/" .. u.tname
  u.aname = u.vname .. "^2"
  u.iname = u.mname .. "-" .. u.lname .. "^2"
  u.dname = u.mname .. "/" .. u.lname .. "^3"
end

local function strip(s) return s:match("^%s*(.-)%s*$") end

local KEYS = { { "Lunit", "l", "lname" }, { "Munit", "m", "mname" }, { "Tunit", "t", "tname" },
  { "g", "gee" }, { "rho", "rho" } }

-- A "<name> = <value> <unit>" line, into u. Returns true when it is one, or nil; a second true
-- for a bad value.
local function unit_line(u, line)
  local eq = line:find("=", 1, true)
  if not eq or eq == 1 then return end
  local name = line:sub(1, eq - 1)
  for _, k in ipairs(KEYS) do
    if name:find(k[1], 1, true) then
      local val, unit = strip(line:sub(eq + 1)):match("^(%S*)%s*(.*)$")
      val = avlfile.getflt(val, 1)
      if not val or not val[1] then return true, true end
      u[k[2]] = val[1]
      if k[3] then u[k[3]] = unit:sub(1, 32) end
      return true
    end
  end
end

-- MASGET: a mass file's text. Returns the units, mass, CG (cg) and inertia (iner), and the
-- messages about bad lines; or nil and why.
function M.read(text)
  local u, notes = M.new(), {}
  local fac, add = {}, {}
  for k = 1, 10 do fac[k], add[k] = 1.0, 0.0 end
  -- sums: m; mx my mz; mxx myy mzz mxy mxz myz; ixx iyy izz ixy ixz iyz
  local sm, sx, sy, sz = 0.0, 0.0, 0.0, 0.0
  local sxx, syy, szz, sxy, sxz, syz = 0.0, 0.0, 0.0, 0.0, 0.0, 0.0
  local si = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 }
  local iline = 0
  for line in (text:gsub("\r", "") .. "\n"):gmatch("([^\n]*)\n") do
    iline = iline + 1
    local c = line:sub(1, 1)
    local bad = false
    if c == "*" or c == "+" then
      local r = avlfile.getflt(line:sub(2, 80), 10)
      bad = not r
      for k, v in ipairs(r or {}) do (c == "*" and fac or add)[k] = v end
    elseif c ~= "#" and c ~= "!" then
      local isunit, err = unit_line(u, line)
      bad = err
      if not isunit then
        local r = avlfile.getflt(line:sub(1, 128), 10)
        bad = not r
        if r then
          for k = 1, 10 do r[k] = fac[k] * (r[k] or 0.0) + add[k] end
          local m, x, y, z = r[1], r[2], r[3], r[4]
          sm, sx, sy, sz = sm + m, sx + m * x, sy + m * y, sz + m * z
          sxx, syy, szz = sxx + m * x * x, syy + m * y * y, szz + m * z * z
          sxy, sxz, syz = sxy + m * x * y, sxz + m * x * z, syz + m * y * z
          for k = 1, 6 do si[k] = si[k] + r[4 + k] end
        end
      end
    end
    if bad then notes[#notes + 1] = ("bad data line %d ignored: %s"):format(iline, line:sub(1, 80)) end
  end
  if sm == 0.0 then return nil, "no mass in the file" end
  local xcg, ycg, zcg = sx / sm, sy / sm, sz / sm
  local ixx = si[1] + (syy + szz) - sm * (ycg * ycg + zcg * zcg)
  local iyy = si[2] + (szz + sxx) - sm * (zcg * zcg + xcg * xcg)
  local izz = si[3] + (sxx + syy) - sm * (xcg * xcg + ycg * ycg)
  local ixy = si[4] + sxy - sm * xcg * ycg
  local ixz = si[5] + sxz - sm * xcg * zcg
  local iyz = si[6] + syz - sm * ycg * zcg
  local um, ul2 = u.m, u.l * u.l
  ixx, iyy, izz = ixx * um * ul2, iyy * um * ul2, izz * um * ul2
  ixy, ixz, iyz = -ixy * um * ul2, -ixz * um * ul2, -iyz * um * ul2
  u.mass = sm * um
  u.iner = { { ixx, ixy, ixz }, { ixy, iyy, iyz }, { ixz, iyz, izz } }
  u.cg = { xcg * u.l, ycg * u.l, zcg * u.l }
  M.unitset(u)
  return u, notes
end

-- APPGET: the apparent mass and inertia of g's strips for unit air density, u.amass, u.ainer.
function M.apparent(g, u)
  local st = g.strip
  local am, ai = {}, {}
  for k = 1, 3 do am[k], ai[k] = { 0.0, 0.0, 0.0 }, { 0.0, 0.0, 0.0 } end
  local ul3 = u.l * u.l * u.l
  local ul2 = u.l * u.l
  local ul5 = ul2 * (ul2 * u.l)
  for j = 1, g.nstrip do
    local cr = st.chord[j]
    local sr = cr * st.wstrip[j]
    local uny, unz = st.ensy[j], st.ensz[j]
    local usx = st.rle2x[j] - st.rle1x[j] + 0.5 * (st.chord2[j] - st.chord1[j])
    local usy, usz = st.rle2y[j] - st.rle1y[j], st.rle2z[j] - st.rle1z[j]
    local umag = sqrt(usx * usx + usy * usy + usz * usz)
    if umag > 0.0 then usx, usy, usz = usx / umag, usy / umag, usz / umag end
    -- half chord x normal, about the configuration's origin, as AVL takes it
    local rx, ry, rz = st.rlex[j] + 0.5 * cr, st.rley[j], st.rlez[j]
    local un = { 0.0, uny, unz }
    local rn = { ry * unz - rz * uny, rz * 0.0 - rx * unz, rx * uny - ry * 0.0 }
    local us = { usx, usy, usz }
    local cperp = cr * (usy * unz - usz * uny)
    local appm = sr * 0.25 * PI * cperp
    local appi = sr * 0.25 * PI * (cperp * cperp * cperp) / 64.0
    for k = 1, 3 do
      for l = 1, 3 do
        am[k][l] = am[k][l] + appm * un[k] * un[l] * ul3
        ai[k][l] = ai[k][l] + appm * rn[k] * rn[l] * ul5 + appi * us[k] * us[l] * ul5
      end
    end
  end
  u.amass, u.ainer = am, ai
end

-- Run cases ----------------------------------------------------------------------------------

-- RUNINI's dimensional defaults, for the fields a run case doesn't have yet.
function M.defaults(rc, u)
  local i = u.iner
  local d = { phi = 0.0, the = 0.0, psi = 0.0, vee = 0.0, rho = u.rho, gee = u.gee, rad = 0.0,
    fac = 0.0, mass = u.mass, ixx = i[1][1], iyy = i[2][2], izz = i[3][3], ixy = i[1][2],
    iyz = i[2][3], izx = i[3][1], cla = 0.0, clu = 0.0, cma = 0.0, cmu = 0.0, cl = 0.0 }
  for k, v in pairs(d) do if rc[k] == nil then rc[k] = v end end
  return rc
end

-- MASPUT: the mass file's data into a run case.
function M.put(rc, u)
  local i = u.iner
  rc.mass, rc.ixx, rc.iyy, rc.izz = u.mass, i[1][1], i[2][2], i[3][3]
  rc.ixy, rc.iyz, rc.izx = i[1][2], i[2][3], i[3][1]
  rc.gee, rc.rho = u.gee, u.rho
  rc.xcg, rc.ycg, rc.zcg = u.cg[1] / u.l, u.cg[2] / u.l, u.cg[3] / u.l
end

-- AVL's parameters in its order: its name, the run case's field, the unit's field (or its text).
-- "-": a result, rewritten by each solution.
M.PARAMS = { { "alpha", "-", "deg" }, { "beta", "-", "deg" }, { "pb/2V", "-" }, { "qc/2V", "-" },
  { "rb/2V", "-" }, { "CL", "cl" }, { "CDo", "cd0" }, { "bank", "phi", "deg" },
  { "elevation", "the", "deg" }, { "heading", "psi", "deg" }, { "Mach", "mach" },
  { "velocity", "vee", "vname" }, { "density", "rho", "dname" }, { "grav.acc.", "gee", "aname" },
  { "turn_rad.", "rad", "lname" }, { "load_fac.", "fac" }, { "X_cg", "xcg", "Lunit" },
  { "Y_cg", "ycg", "Lunit" }, { "Z_cg", "zcg", "Lunit" }, { "mass", "mass", "mname" },
  { "Ixx", "ixx", "iname" }, { "Iyy", "iyy", "iname" }, { "Izz", "izz", "iname" },
  { "Ixy", "ixy", "iname" }, { "Iyz", "iyz", "iname" }, { "Izx", "izx", "iname" },
  { "visc CL_a", "cla" }, { "visc CL_u", "clu" }, { "visc CM_a", "cma" }, { "visc CM_u", "cmu" } }

-- The first of names (each padded as Fortran's) that holds the given text.
local function match(names, text)
  for i, n in ipairs(names) do
    if (n .. "      "):find(text, 1, true) then return i end
  end
end

-- RUNGET: a run case file's text over the run cases runs (1 to #runs), new ones made by
-- new(): the messages; or nil and why. A parameter's name is matched whole, where AVL cuts it to
-- 8 characters, and so takes a file's "visc CL_u" for "visc CL_a"; and "Run case 1:" will do,
-- where AVL wants the 3 characters before the colon to be the number.
function M.readruns(text, runs, g, new)
  local vars, cons, pars, notes = {}, {}, {}, {}
  for iv = 1, oper.IVTOT + g.ncontrol do
    vars[iv] = oper.VARNAM[iv] or g.dname[iv - oper.IVTOT]
  end
  for ic = 1, oper.ICTOT + g.ncontrol do
    cons[ic] = oper.CONNAM[ic] or g.dname[ic - oper.ICTOT]
  end
  for ip, p in ipairs(M.PARAMS) do pars[ip] = p[1] end
  local rc
  local iline = 0
  for full in (text:gsub("\r", "") .. "\n"):gmatch("([^\n]*)\n") do
    iline = iline + 1
    local line = full:sub(1, 80)
    local col, arr, eq = line:find(":", 1, true), line:find("->", 1, true), line:find("=", 1, true)
    local function value()
      local r = avlfile.getflt(line:sub(eq + 1):match("^%s*(%S*)"), 1)
      return r and r[1]
    end
    local ok = true
    if col then
      local ir = math.tointeger(tonumber(line:sub(math.max(1, col - 3), col - 1):match("%d+%s*$")))
      if not ir then
        ok = false
      elseif ir < 1 or ir > 25 then
        notes[#notes + 1] = "run case " .. ir .. " ignored: 1 to 25"
        rc = nil
      else
        for i = #runs + 1, ir do runs[i] = new() end
        rc = runs[ir]
        rc.title = strip(line:sub(col + 1))
      end
    elseif rc and arr and eq then
      local v, c = strip(line:sub(1, arr - 1):sub(1, 12)), strip(line:sub(arr + 2, eq - 1):sub(1, 12))
      local iv, ic = match(vars, v), match(cons, c)
      if not iv then
        notes[#notes + 1] = "ignoring unrecognized variable: " .. v
      elseif not ic then
        notes[#notes + 1] = "ignoring unrecognized constraint: " .. c
      else
        local x = value()
        ok = x ~= nil
        rc.icon[iv], rc.conval[ic] = ic, x
      end
    elseif rc and eq then
      local ip = match(pars, strip(line:sub(1, eq - 1)))
      if not ip then
        notes[#notes + 1] = "ignoring unrecognized parameter: " .. strip(line:sub(1, eq - 1))
      else
        local x = value()
        ok = x ~= nil
        if M.PARAMS[ip][2] ~= "-" then rc[M.PARAMS[ip][2]] = x end
      end
    end
    if not ok then return nil, ("read error on line %d: %s"):format(iline, strip(line)) end
  end
  return notes
end

-- RUNCHK: does no constraint of rc hold two variables?
function M.wellposed(rc)
  local seen = {}
  for _, ic in ipairs(rc.icon) do
    if seen[ic] then return false end
    seen[ic] = true
  end
  return true
end

-- Trim setups (TRMSET) -----------------------------------------------------------------------

-- C1: level or banked horizontal flight. Whichever of the speed and CL is missing from the other,
-- the turn's radius and load factor, and the CL and rate constraints.
local function level(g, rc, srefd, bref, cref)
  local sinp, cosp = sin(rc.phi * DTR), cos(rc.phi * DTR)
  if rc.vee <= 0.0 and rc.cl > 0.0 then
    rc.vee = sqrt(2.0 * rc.mass * rc.gee / (rc.rho * srefd * rc.cl * cosp))
  end
  if rc.cl <= 0.0 and rc.vee > 0.0 then
    rc.cl = 2.0 * rc.mass * rc.gee / (rc.rho * srefd * (rc.vee * rc.vee) * cosp)
  end
  rc.rad = sinp == 0.0 and 0.0 or rc.vee * rc.vee * cosp / (rc.gee * sinp)
  rc.fac = 1.0 / cosp
  if rc.rad > 0.0 then
    return sinp * cref / (2.0 * rc.rad), cosp * bref / (2.0 * rc.rad)
  end
  return 0.0, 0.0
end

-- C2: a steady pitch rate, looping flight.
local function looping(g, rc, srefd, bref, cref)
  if rc.rad == 0.0 and rc.cl > 0.0 then rc.rad = rc.mass / (0.5 * rc.rho * srefd * rc.cl) end
  if rc.rad > 0.0 and rc.cl == 0.0 then rc.cl = rc.mass / (0.5 * rc.rho * srefd * rc.rad) end
  if rc.fac == 0.0 and rc.cl > 0.0 and rc.vee > 0.0 and rc.gee > 0.0 then
    rc.fac = 0.5 * rc.rho * (rc.vee * rc.vee) * srefd * rc.cl / (rc.mass * rc.gee)
  end
  if rc.fac > 0.0 and rc.cl > 0.0 and rc.vee == 0.0 and rc.gee > 0.0 then
    rc.vee = sqrt(rc.fac * rc.mass * rc.gee / (0.5 * rc.rho * srefd * rc.cl))
  end
  return rc.rad > 0.0 and cref / (2.0 * rc.rad) or 0.0, 0.0
end

-- Setup k (1 or 2) of run case rc: its missing numbers, and its alpha and rate constraints.
local function setup(g, rc, u, k)
  local why, whz = (k == 1 and level or looping)(g, rc, g.sref * (u.l * u.l), g.bref * u.l, g.cref * u.l)
  rc.the = 0.0
  rc.conval[6], rc.conval[3], rc.conval[4], rc.conval[5] = rc.cl, 0.0, why, whz
  rc.icon[1], rc.icon[3], rc.icon[4], rc.icon[5] = 6, 3, 4, 5
end

-- The keys of C1 and C2: the field, its test's text, and what each setup then works out again.
local TRIM = {
  B = { "phi", "-90 < bank < +90", { "vee" } },
  C = { "cl", "CL > 0", { "vee", "rad" }, { "rad", "fac" } },
  V = { "vee", "V > 0", { "cl" }, { "fac" } },
  M = { "mass", "m > 0", { "vee" }, { "rad", "fac" } },
  D = { "rho", "rho > 0", { "vee" }, { "rad", "fac" } },
  G = { "gee", "g > 0", { "vee" }, { "fac" } },
  R = { "rad", "R > 0", nil, { "cl", "fac" } },
  L = { "fac", "N > 0", nil, { "vee" } },
  X = { "xcg", nil, {}, {} }, Y = { "ycg", nil, {}, {} }, Z = { "zcg", nil, {}, {} },
  P = { "cd0", nil, {}, {} },
}

-- TRMSET: setup k of rc with the parameters pairs, {key, value, key, value...}. Returns true, or
-- nil and why.
function M.trim(g, rc, u, k, pairs_)
  if rc.cl == 0.0 then
    for iv = 1, #rc.icon do if rc.icon[iv] == 6 then rc.cl = rc.conval[6] break end end
  end
  if rc.rho <= 0.0 then rc.rho = u.rho end
  if rc.gee <= 0.0 then rc.gee = u.gee end
  if rc.mass <= 0.0 then rc.mass = u.mass end
  setup(g, rc, u, k)
  for i = 1, #pairs_, 2 do
    local key = pairs_[i]:upper()
    local t, x = TRIM[key], tonumber(pairs_[i + 1])
    if not t or not t[2 + k] then return nil, "c" .. k .. " has no parameter " .. pairs_[i] end
    if not x then return nil, "a number after " .. pairs_[i] end
    if key == "B" and (x <= -90 or x >= 90) or key ~= "B" and t[2] and x <= 0 then
      return nil, "must have " .. t[2]
    end
    rc[t[1]] = x + 0.0
    for _, f in ipairs(t[2 + k]) do rc[f] = 0.0 end
    setup(g, rc, u, k)
  end
  return true
end

-- The M menu (PARMOD) ------------------------------------------------------------------------

M.KEYS = { { "B", "bank", "phi", "deg" }, { "E", "elevation", "the", "deg" },
  { "MN", "Mach no.", "mach" }, { "V", "velocity", "vee", "vname" },
  { "D", "air dens.", "rho", "dname" }, { "G", "grav.acc.", "gee", "aname" },
  { "M", "mass", "mass", "mname" }, { "IXX", "Ixx", "ixx", "iname" }, { "IYY", "Iyy", "iyy", "iname" },
  { "IZZ", "Izz", "izz", "iname" }, { "IXY", "Ixy", "ixy", "iname" }, { "IYZ", "Iyz", "iyz", "iname" },
  { "IZX", "Izx", "izx", "iname" }, { "X", "X_cg", "xcg", "Lunit" }, { "Y", "Y_cg", "ycg", "Lunit" },
  { "Z", "Z_cg", "zcg", "Lunit" }, { "CD", "CDo", "cd0" }, { "LA", "dCL_a", "cla" },
  { "LU", "dCL_u", "clu" }, { "MA", "dCM_a", "cma" }, { "MU", "dCM_u", "cmu" } }

local ABOVE0 = { V = true, D = true, G = true, M = true, IXX = true, IYY = true, IZZ = true }

-- Sets the parameter of an M menu key. Returns true, or nil and why.
function M.set(rc, key, x)
  key = key:upper()
  for _, k in ipairs(M.KEYS) do
    if k[1] == key then
      if ABOVE0[key] and x <= 0 then return nil, "must have " .. k[2] .. " > 0" end
      if (key == "B" or key == "E") and (x <= -90 or x >= 90) then
        return nil, "must have -90 < " .. k[2] .. " < +90"
      end
      if key == "MN" and (x < 0 or x > 0.999) then return nil, "must have 0 < Mach < 0.999" end
      rc[k[3]] = x + 0.0
      return true
    end
  end
  return nil, "no parameter " .. key .. ": 'm' lists them"
end

-- Layouts ------------------------------------------------------------------------------------

-- The parameters as AVL's M menu lists them.
function M.menu(rc, u)
  local L = {}
  for i, k in ipairs(M.KEYS) do
    L[i] = ("      %-3s %-9s = %s  %s"):format(k[1], k[2], fg(rc[k[3]], 10, 4), u[k[4]] or k[4] or "")
  end
  return table.concat(L, "\n") .. "\n"
end

-- What C1 or C2 set up, as its menu lists it.
function M.trimmenu(rc, u, k)
  local L = { "     " .. (k == 1 and "(level or banked horizontal flight)"
    or "(steady pitch rate - looping flight)") }
  local function add(key, name, x, unit)
    L[#L + 1] = ("      %-2s %-10s = %s  %s"):format(key, name, fg(x, 10, 4), unit)
  end
  if k == 1 then add("B", "bank angle", rc.phi, "deg") end
  add("C", "CL", rc.cl, "")
  add("V", "velocity", rc.vee, u.vname)
  add("M", "mass", rc.mass, u.mname)
  add("D", "air dens.", rc.rho, u.dname)
  add("G", "grav.acc.", rc.gee, u.aname)
  add(k == 1 and "" or "R", "turn rad.", rc.rad, u.lname)
  add(k == 1 and "" or "L", "load fac.", rc.fac, "")
  add("X", "X_cg", rc.xcg, "Lunit")
  add("Y", "Y_cg", rc.ycg, "Lunit")
  add("Z", "Z_cg", rc.zcg, "Lunit")
  return table.concat(L, "\n") .. "\n"
end

-- An inertia matrix's upper triangle (MASSHO, APPSHO): t its labels, f times its numbers.
local function tensor(L, a, f, t, unit)
  local function n(k, l) return fg(a[k][l] * f, 12, 4) end
  L[#L + 1] = " " .. t[1] .. n(1, 1) .. n(1, 2) .. n(1, 3) .. "  |"
  L[#L + 1] = " " .. t[2] .. (" "):rep(12) .. n(2, 2) .. n(2, 3) .. "  |  " .. unit
  L[#L + 1] = " " .. t[3] .. (" "):rep(24) .. n(3, 3) .. "  |"
end
local INER = { "Ixx -Ixy -Ixz   | ", "     Iyy -Iyz = | ", "          Izz   | " }

-- MASSHO and APPSHO: the mass data of u, and the apparent masses in its air density.
function M.show(g, u)
  local L = { "" }
  local function line(name, unit, ...)
    local t = {}
    for i, x in ipairs({ ... }) do t[i] = fg(x, 12, 4) end
    L[#L + 1] = " " .. name .. table.concat(t) .. "  " .. unit
  end
  local cg, x0 = u.cg, g.xyzref0
  if u.mname ~= "Munit" then line("Mass        = ", "Munit", u.mass / u.m) end
  line("Mass        = ", u.mname, u.mass)
  L[#L + 1] = ""
  line("Ref. x,y,z  = ", "Lunit", x0[1], x0[2], x0[3])
  if u.lname ~= "Lunit" then line("C.G. x,y,z  = ", "Lunit", cg[1] / u.l, cg[2] / u.l, cg[3] / u.l) end
  line("C.G. x,y,z  = ", u.lname, cg[1], cg[2], cg[3])
  L[#L + 1] = ""
  tensor(L, u.iner, 1.0, INER, u.iname)
  L[#L + 1] = " - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -"
  L[#L + 1] = " Apparent mass, inertia"
  L[#L + 1] = ""
  tensor(L, u.amass, u.rho, { "mxx  mxy  mxz   | ", "     myy  myz = | ", "          mzz   | " }, u.mname)
  L[#L + 1] = ""
  tensor(L, u.ainer, u.rho, INER, u.iname)
  return table.concat(L, "\n") .. "\n"
end

return M
