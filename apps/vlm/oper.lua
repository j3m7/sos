-- oper.lua: run cases, the operating-point solution with its constraints (trim) and the
-- stability derivatives. From AVL 3.52 (Mark Drela and Harold Youngren, GPL-2.0-or-later):
-- aoper.f (EXEC), avl.f (VARINI, RUNINI, PARSET) and aoutput.f (DERMATS).
--
-- Variables: 1 alpha, 2 beta, 3..5 roll, pitch and yaw rates, 5+n control n. Constraints:
-- 1 alpha, 2 beta, 3 pb/2V, 4 qc/2V, 5 rb/2V, 6 CL, 7 CY, 8 Cl roll moment, 9 Cm, 10 Cn,
-- 10+n control n's deflection. Angles in a run case are in degrees, as in AVL.

local lattice = require("lattice")
local solve = require("solve")
local aero = require("aero")

local M = {}

local sin, cos, abs = math.sin, math.cos, math.abs
local PI = 4.0 * math.atan(1.0)
local DTR = PI / 180.0
local IVTOT, ICTOT = 5, 10
M.IVTOT, M.ICTOT = IVTOT, ICTOT

M.CONKEY = { "A", "B", "R", "P", "Y", "C", "S", "RM", "PM", "YM" }
M.CONNAM = { "alpha", "beta", "pb/2V", "qc/2V", "rb/2V", "CL", "CY", "Cl roll mom",
  "Cm pitchmom", "Cn yaw  mom" }
M.VARNAM = { "alpha", "beta", "pb/2V", "qc/2V", "rb/2V" }

-- A run case with AVL's defaults (RUNINI): each variable held by its own constraint at zero.
function M.runcase(g)
  local rc = { title = " -unnamed- ", icon = {}, conval = {} }
  for iv = 1, IVTOT do rc.icon[iv] = iv end
  for n = 1, g.ncontrol do rc.icon[IVTOT + n] = ICTOT + n end
  for ic = 1, ICTOT + g.ncontrol do rc.conval[ic] = 0.0 end
  rc.mach = g.mach0
  rc.xcg, rc.ycg, rc.zcg = g.xyzref0[1], g.xyzref0[2], g.xyzref0[3]
  rc.cd0 = g.cdref0
  return rc
end

-- The flow state at zero (VARINI).
function M.state(g)
  local s = { alfa = 0.0, beta = 0.0, wrot = { 0.0, 0.0, 0.0 }, delcon = {}, deldes = {} }
  for n = 1, g.ncontrol do s.delcon[n] = 0.0 end
  for n = 1, g.ndesign do s.deldes[n] = 0.0 end
  aero.vinfab(s)
  return s
end

-- After a configuration is read: normals (ENCALC), and the state and a run case.
function M.prepare(g)
  g.amach = nil
  local s = M.state(g)
  lattice.encalc(g, s.deldes)
  return s, M.runcase(g)
end

-- Fills row iv of the Newton system for constraint ic (EXEC's constraint loop body).
local function constraint_row(g, s, r, rc, iv, ic, vsys, vres, ca, sa, ca_a, sa_a, dir)
  local row = vsys[iv]
  local conval = rc.conval[ic]
  local wrot = s.wrot
  local va, vb = s.vinf_a, s.vinf_b
  local nc = g.ncontrol
  local function dalpha(f) return f[1] * va[1] + f[2] * va[2] + f[3] * va[3] end
  local function dbeta(f) return f[1] * vb[1] + f[2] * vb[2] + f[3] * vb[3] end
  if ic == 1 then
    vres[iv] = s.alfa - conval * DTR
    row[1] = 1.0
  elseif ic == 2 then
    vres[iv] = s.beta - conval * DTR
    row[2] = 1.0
  elseif ic == 3 then
    vres[iv] = (wrot[1] * ca + wrot[3] * sa) * dir - conval * 2.0 / g.bref
    row[3] = ca * dir
    row[5] = sa * dir
    row[1] = (wrot[1] * ca_a + wrot[3] * sa_a) * dir
  elseif ic == 4 then
    vres[iv] = wrot[2] - conval * 2.0 / g.cref
    row[4] = 1.0
  elseif ic == 5 then
    vres[iv] = (wrot[3] * ca - wrot[1] * sa) * dir - conval * 2.0 / g.bref
    row[3] = -sa * dir
    row[5] = ca * dir
    row[1] = (wrot[3] * ca_a - wrot[1] * sa_a) * dir
  elseif ic == 6 or ic == 7 or ic == 9 then
    local f, val
    if ic == 6 then
      f, val = r.cltot_q, r.cltot
    elseif ic == 7 then
      f, val = r.cytot_q, r.cytot
    else
      f, val = r.cmtot_q[2], r.cmtot[2]
    end
    vres[iv] = val - conval
    row[1] = dalpha(f)
    if ic == 6 then row[1] = row[1] + r.cltot_a end
    row[2] = dbeta(f)
    row[3], row[4], row[5] = f[4], f[5], f[6]
    for n = 1, nc do row[IVTOT + n] = f[6 + n] end
  elseif ic == 8 or ic == 10 then
    local m1, m3 = r.cmtot_q[1], r.cmtot_q[3]
    local c1, c3 = r.cmtot[1], r.cmtot[3]
    if ic == 8 then
      vres[iv] = (c1 * ca + c3 * sa) * dir - conval
      row[1] = dalpha(m1) * ca * dir + dalpha(m3) * sa * dir + (c1 * ca_a + c3 * sa_a) * dir
      row[2] = dbeta(m1) * ca * dir + dbeta(m3) * sa * dir
      for k = 3, 5 do row[k] = (m1[k + 1] * ca + m3[k + 1] * sa) * dir end
      for n = 1, nc do row[IVTOT + n] = (m1[6 + n] * ca + m3[6 + n] * sa) * dir end
    else
      vres[iv] = (c3 * ca - c1 * sa) * dir - conval
      row[1] = dalpha(m3) * ca * dir - dalpha(m1) * sa * dir + (c3 * ca_a - c1 * sa_a) * dir
      row[2] = dbeta(m3) * ca * dir - dbeta(m1) * sa * dir
      for k = 3, 5 do row[k] = (m3[k + 1] * ca - m1[k + 1] * sa) * dir end
      for n = 1, nc do row[IVTOT + n] = (m3[6 + n] * ca - m1[6 + n] * sa) * dir end
    end
  else
    local n = ic - ICTOT
    vres[iv] = s.delcon[n] - rc.conval[ic]
    row[IVTOT + n] = 1.0
  end
end

-- Circulations, velocities and forces at the current state.
local function evaluate(g, s)
  aero.vinfab(s)
  solve.gamsum(g, s)
  solve.velsum(g)
  return aero.aero(g, s)
end

-- Solves run case rc from state s by Newton iteration on its constraints (EXEC), at most niter
-- iterations. Returns the forces, and a message when the solution failed (then s.converged is
-- false). info(line) receives the iteration lines.
function M.exec(g, s, rc, niter, info)
  local dir = -1.0                  -- standard (NASA) stability axes, AVL's default
  s.converged = false
  s.xyzref = { rc.xcg, rc.ycg, rc.zcg }
  s.cdref = rc.cd0
  if g.amach ~= rc.mach then solve.setup(g, rc.mach) end
  if niter > 0 then
    if rc.icon[1] == 1 then s.alfa = rc.conval[1] * DTR end
    if rc.icon[2] == 2 then s.beta = rc.conval[2] * DTR end
    if rc.icon[3] == 3 then s.wrot[1] = rc.conval[3] * 2. / g.bref end
    if rc.icon[4] == 4 then s.wrot[2] = rc.conval[4] * 2. / g.cref end
    if rc.icon[5] == 5 then s.wrot[3] = rc.conval[5] * 2. / g.bref end
  end
  solve.gucalc(g, s.xyzref)
  local r = evaluate(g, s)
  local nvtot = IVTOT + g.ncontrol
  local eps, dmax = 0.00002, 1.5708
  for iter = 1, niter do
    local ca, sa = cos(s.alfa), sin(s.alfa)
    local ca_a, sa_a = -sa, ca
    local vsys, vres = {}, {}
    for k = 1, nvtot do
      vsys[k] = {}
      for l = 1, nvtot do vsys[k][l] = 0.0 end
    end
    for iv = 1, nvtot do
      constraint_row(g, s, r, rc, iv, rc.icon[iv], vsys, vres, ca, sa, ca_a, sa_a, dir)
    end
    local piv = solve.ludcmp(vsys, nvtot)
    solve.baksub(vsys, piv, nvtot, vres)
    local dal, dbe = -vres[1], -vres[2]
    local dwx, dwy, dwz = -vres[3], -vres[4], -vres[5]
    local ddc = {}
    for n = 1, g.ncontrol do ddc[n] = -vres[IVTOT + n] end
    if info then
      local t = { (" %3d"):format(iter) }
      for _, x in ipairs({ dal / DTR, dbe / DTR, dwx * g.bref / 2.0, dwy * g.cref / 2.0,
        dwz * g.bref / 2.0, table.unpack(ddc) }) do
        t[#t + 1] = ("%11.3E"):format(x)
      end
      info(table.concat(t))
    end
    local dmaxr = 5.0 * dmax / g.bref
    if abs(s.alfa + dal) > dmax then
      return r, ("Cannot trim.  Alpha too large.  a = %g"):format((s.alfa + dal) / DTR)
    end
    if abs(s.beta + dbe) > dmax then
      return r, ("Cannot trim.  Beta too large.  b = %g"):format((s.beta + dbe) / DTR)
    end
    if abs(s.wrot[1] + dwx) > dmaxr then
      return r, ("Cannot trim.  Roll rate too large.  pb/2V = %g"):format((s.wrot[1] + dwx) * g.bref * 0.5)
    end
    if abs(s.wrot[2] + dwy) > dmaxr then
      return r, ("Cannot trim.  Pitch rate too large.  qc/2V = %g"):format((s.wrot[2] + dwy) * g.cref * 0.5)
    end
    if abs(s.wrot[3] + dwz) > dmaxr then
      return r, ("Cannot trim.  Yaw rate too large.  rb/2V = %g"):format((s.wrot[3] + dwz) * g.bref * 0.5)
    end
    s.alfa = s.alfa + dal
    s.beta = s.beta + dbe
    s.wrot[1] = s.wrot[1] + dwx
    s.wrot[2] = s.wrot[2] + dwy
    s.wrot[3] = s.wrot[3] + dwz
    for n = 1, g.ncontrol do s.delcon[n] = s.delcon[n] + ddc[n] end
    r = nil                         -- the old forces, collectable while the new are computed
    r = evaluate(g, s)
    local delmax = math.max(abs(dal), abs(dbe), abs(dwx * g.bref / 2.0), abs(dwy * g.cref / 2.0),
      abs(dwz * g.bref / 2.0))
    for n = 1, g.ncontrol do delmax = math.max(delmax, abs(ddc[n])) end
    if delmax < eps then
      s.converged = true
      return r
    end
  end
  if niter > 0 then return r, "Trim convergence failed" end
  s.converged = true
  return r
end

-- Stability-axis derivatives (DERMATS): a table of AVL's names (CLa, Cmq, Cld01 ...) as
-- AVL prints them, the neutral point xnp and the spiral parameter bb.
function M.derivatives(g, s, r)
  local dir = -1.0
  aero.vinfab(s)
  local ca, sa = cos(s.alfa), sin(s.alfa)
  local va, vb = s.vinf_a, s.vinf_b
  local wrot = s.wrot
  local rx = (wrot[1] * ca + wrot[3] * sa) * dir
  local rz = (wrot[3] * ca - wrot[1] * sa) * dir
  local w_rx = { ca * dir, 0.0, sa * dir }
  local w_rz = { -sa * dir, 0.0, ca * dir }
  local w_a = { -rx * sa - rz * ca, 0.0, -rz * sa + rx * ca }
  local cm = r.cmtot
  local cmu = r.cmtot_q
  local nq = 6 + g.ncontrol + g.ndesign
  local crs_q, cms_q, cns_q = {}, {}, {}
  for k = 1, nq do
    crs_q[k] = cmu[1][k] * ca + cmu[3][k] * sa
    cms_q[k] = cmu[2][k]
    cns_q[k] = cmu[3][k] * ca - cmu[1][k] * sa
  end
  local crs_a = -cm[1] * sa + cm[3] * ca
  local cns_a = -cm[3] * sa - cm[1] * ca
  local function al(f, extra)
    local x = f[1] * va[1] + f[4] * w_a[1] + f[2] * va[2] + f[5] * w_a[2] + f[3] * va[3]
      + f[6] * w_a[3]
    if extra then x = x + extra end
    return x
  end
  local function be(f) return f[1] * vb[1] + f[2] * vb[2] + f[3] * vb[3] end
  local function prx(f) return f[4] * w_rx[1] + f[6] * w_rx[3] end
  local function prz(f) return f[6] * w_rz[3] + f[4] * w_rz[1] end
  local d = {}
  local sets = {
    { "CL", r.cltot_q, r.cltot_a, 1.0 }, { "CY", r.cytot_q, nil, 1.0 },
    { "CD", r.cdtot_q, r.cdtot_a, 1.0 }, { "Cl", crs_q, crs_a, dir }, { "Cm", cms_q, nil, 1.0 },
    { "Cn", cns_q, cns_a, dir },
  }
  local raw = {}
  for _, t in ipairs(sets) do
    local name, f, extra, sg = t[1], t[2], t[3], t[4]
    local a, b = al(f, extra), be(f)
    local p, q, rr = prx(f), f[5], prz(f)
    raw[name] = { a = a, b = b, p = p, r = rr }
    d[name .. "a"], d[name .. "b"] = sg * a, sg * b
    d[name .. "p"] = sg * p * 2.0 / g.bref
    d[name .. "q"] = sg * q * 2.0 / g.cref
    d[name .. "r"] = sg * rr * 2.0 / g.bref
    for n = 1, g.ncontrol do
      d[("%sd%02d"):format(name, n)] = sg * f[6 + n]
    end
    for n = 1, g.ndesign do
      d[("%sg%02d"):format(name, n)] = sg * f[6 + g.ncontrol + n]
    end
  end
  -- AVL prints the rate derivatives as dir*(C_RX*2/BREF): keep its operation order
  for _, t in ipairs(sets) do
    local name, sg = t[1], t[4]
    local rw = raw[name]
    if sg == 1.0 then
      d[name .. "p"] = rw.p * 2.0 / g.bref
      d[name .. "r"] = rw.r * 2.0 / g.bref
    else
      d[name .. "p"] = dir * rw.p * 2.0 / g.bref
      d[name .. "r"] = dir * rw.r * 2.0 / g.bref
    end
  end
  for _, t in ipairs(sets) do
    local name, f, sg = t[1], t[2], t[4]
    d[name .. "q"] = (sg == 1.0) and f[5] * 2.0 / g.cref or dir * f[5] * 2.0 / g.cref
  end
  for n = 1, g.ncontrol do
    d[("CDffd%02d"):format(n)] = r.cdff_q[6 + n]
    d[("ed%02d"):format(n)] = r.spanef_q[6 + n]
  end
  for n = 1, g.ndesign do
    d[("CDffg%02d"):format(n)] = r.cdff_q[6 + g.ncontrol + n]
    d[("eg%02d"):format(n)] = r.spanef_q[6 + g.ncontrol + n]
  end
  local cl_al, cm_al = raw.CL.a, raw.Cm.a
  if cl_al ~= 0.0 then d.Xnp = s.xyzref[1] - g.cref * cm_al / cl_al end
  local cr_rz, cn_be, cr_be, cn_rz = raw.Cl.r, raw.Cn.b, raw.Cl.b, raw.Cn.r
  if abs(cr_rz * cn_be) > 0.0001 then d.spiral = cr_be * cn_rz / (cr_rz * cn_be) end
  return d
end

return M
