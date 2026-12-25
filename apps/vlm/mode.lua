-- mode.lua: flight dynamics: the linear system of a solved run case, and its eigenmodes. Loaded
-- when one of their commands is used.
-- From AVL 3.52 (Mark Drela and Harold Youngren, GPL-2.0-or-later): amode.f (SYSMAT, SYSSHO,
-- EIGSOL, EIGLST, EIGOUT) and autil.f (M3INV, RATEKI3, ROTENS3).
--
-- The state, in AVL's order: u w q the, v p r phi, x y z psi, in AVL's axes (x aft, z up).
-- SYSMAT's residual (RSYS), which AVL computes and shows nowhere, is left out.

local eispack = require("eispack")
local fg = require("output").fg

local M = {}
local sin, cos, tan = math.sin, math.cos, math.tan
local DTR = 4.0 * math.atan(1.0) / 180.0
local NSYS = 12
local JEU, JEW, JEQ, JETH, JEV, JEP, JER, JEPH, JEX, JEY, JEZ, JEPS = 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12
M.NSYS = NSYS

-- M3INV: the inverse of a 3x3 matrix, a zero pivot taken as infinite.
local function m3inv(a)
  local t = {}
  for k = 1, 3 do
    t[k] = { a[k][1], a[k][2], a[k][3], 0.0, 0.0, 0.0 }
    t[k][3 + k] = 1.0
  end
  for n = 1, 3 do
    local pivot = t[n][n]
    for l = n + 1, 6 do t[n][l] = pivot == 0.0 and 0.0 or t[n][l] / pivot end
    for k = n + 1, 3 do
      local tel = t[k][n]
      for l = n + 1, 6 do t[k][l] = t[k][l] - tel * t[n][l] end
    end
  end
  for n = 3, 2, -1 do
    for k = n - 1, 1, -1 do
      local tel = t[k][n]
      for l = 4, 6 do t[k][l] = t[k][l] - tel * t[n][l] end
    end
  end
  return { { t[1][4], t[1][5], t[1][6] }, { t[2][4], t[2][5], t[2][6] }, { t[3][4], t[3][5], t[3][6] } }
end

-- RATEKI3: d{phi theta psi} = r d{p q r}, and r's derivatives ra[angle][k][l].
local function rateki3(a)
  local c1, c2, s1, t2 = cos(a[1]), cos(a[2]), sin(a[1]), tan(a[2])
  local r = { { -1.0, s1 * t2, -c1 * t2 }, { 0.0, c1, s1 }, { 0.0, s1 / c2, -c1 / c2 } }
  local ra = {
    { { 0.0, c1 * t2, s1 * t2 }, { 0.0, -s1, c1 }, { 0.0, c1 / c2, s1 / c2 } },
    { { 0.0, s1 / (c2 * c2), -c1 / (c2 * c2) }, { 0.0, 0.0, 0.0 },
      { 0.0, s1 * t2 / c2, -c1 * t2 / c2 } },
    { { 0.0, 0.0, 0.0 }, { 0.0, 0.0, 0.0 }, { 0.0, 0.0, 0.0 } },
  }
  return r, ra
end

-- ROTENS3: the rotation t by the three angles, and its derivatives ta[angle][k][l].
local function rotens3(a)
  local c1, c2, c3 = cos(a[1]), cos(a[2]), cos(a[3])
  local s1, s2, s3 = sin(a[1]), sin(a[2]), sin(a[3])
  local t = {
    { c2 * c3, -s1 * s2 * c3 + c1 * s3, c1 * s2 * c3 + s1 * s3 },
    { -c2 * s3, s1 * s2 * s3 + c1 * c3, -c1 * s2 * s3 + s1 * c3 },
    { -s2, -s1 * c2, c1 * c2 },
  }
  local ta = {
    { { 0.0, -c1 * s2 * c3 - s1 * s3, -s1 * s2 * c3 + c1 * s3 },
      { 0.0, c1 * s2 * s3 - s1 * c3, s1 * s2 * s3 + c1 * c3 },
      { 0.0, -c1 * c2, -s1 * c2 } },
    { { -s2 * c3, -s1 * c2 * c3, c1 * c2 * c3 }, { s2 * s3, s1 * c2 * s3, -c1 * c2 * s3 },
      { -c2, s1 * s2, -c1 * s2 } },
    { { -c2 * s3, s1 * s2 * s3 + c1 * c3, -c1 * s2 * s3 + s1 * c3 },
      { -c2 * c3, s1 * s2 * c3 - c1 * s3, -c1 * s2 * c3 - s1 * s3 }, { 0.0, 0.0, 0.0 } },
  }
  return t, ta
end

-- What the analysis needs and rc hasn't (SYSMAT's first tests); nil when nothing.
function M.missing(rc)
  local L = {}
  if rc.vee <= 0.0 then L[1] = "** Zero velocity: 'm v <speed>', or 'c1' to find it from the mass and CL" end
  if rc.mass <= 0.0 then L[#L + 1] = "** Zero mass: 'mass <file>' and 'mset', or 'm m <mass>'" end
  for _, k in ipairs({ "ixx", "iyy", "izz" }) do
    if rc[k] <= 0.0 then
      L[#L + 1] = ("** Zero %s: 'mass <file>' and 'mset', or 'm %s <inertia>'"):format(k:upper(), k)
    end
  end
  return #L > 0 and table.concat(L, "\n") or nil
end

-- A row of an inverse times column q of f, times qs, and each term times its length l[k] if given.
local function product(inv, f, q, qs, l)
  if not l then return inv[1] * f[1][q] * qs + inv[2] * f[2][q] * qs + inv[3] * f[3][q] * qs end
  return inv[1] * f[1][q] * qs * l[1] + inv[2] * f[2][q] * qs * l[2] + inv[3] * f[3][q] * qs * l[3]
end

-- The derivatives of W x P, d[k][1..6], from P and its own, p_u[k][first..last].
local function gyro(wrot, p, p_u, rot, first, last)
  local ICRS, JCRS = { 2, 3, 1 }, { 3, 1, 2 }
  local d = {}
  for k = 1, 3 do
    local i, j = ICRS[k], JCRS[k]
    local e = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 }
    for q = first, last do e[q] = (wrot[i] * p_u[j][q] - wrot[j] * p_u[i][q]) * rot end
    e[i + 3] = e[i + 3] + p[j] * rot
    e[j + 3] = e[j + 3] - p[i] * rot
    d[k] = e
  end
  return d
end

-- SYSMAT: the system matrices asys[i][j] and bsys[i][n] (for a degree of control n) of run case
-- rc, whose solution is s, r. u: the units and apparent masses (mass.lua).
function M.sysmat(g, s, r, rc, u)
  local gee, rho, vee = rc.gee, rc.rho, rc.vee
  local vinf, wrot = s.vinf, s.wrot
  local srefd, brefd, crefd = g.sref * (u.l * u.l), g.bref * u.l, g.cref * u.l
  local qs = 0.5 * rho * (vee * vee) * srefd
  local rot = vee / u.l
  local riner = { { rc.ixx, rc.ixy, rc.izx }, { rc.ixy, rc.iyy, rc.iyz }, { rc.izx, rc.iyz, rc.izz } }
  local mamat, rimat = {}, {}
  for k = 1, 3 do
    local a, i, ri = u.amass[k], u.ainer[k], riner[k]
    mamat[k] = { a[1] * rho, a[2] * rho, a[3] * rho }
    mamat[k][k] = mamat[k][k] + rc.mass
    rimat[k] = { ri[1] + i[1] * rho, ri[2] + i[2] * rho, ri[3] + i[3] * rho }
  end
  local mainv, riinv = m3inv(mamat), m3inv(rimat)
  -- linear and angular momentum, P = m V and H = I W, and their derivatives
  local p, p_u, h, h_u = {}, {}, {}, {}
  for k = 1, 3 do
    local m, i = mamat[k], rimat[k]
    p[k] = -(m[1] * vinf[1] + m[2] * vinf[2] + m[3] * vinf[3]) * vee
    p_u[k] = { -m[1] * vee, -m[2] * vee, -m[3] * vee }
    h[k] = (i[1] * wrot[1] + i[2] * wrot[2] + i[3] * wrot[3]) * rot
    h_u[k] = { nil, nil, nil, i[1] * rot, i[2] * rot, i[3] * rot }
  end
  local wxp_u, wxh_u = gyro(wrot, p, p_u, rot, 1, 3), gyro(wrot, h, h_u, rot, 4, 6)

  local asys, bsys = {}, {}
  for i = 1, NSYS do
    asys[i], bsys[i] = {}, {}
    for j = 1, NSYS do asys[i][j] = 0.0 end
    for n = 1, g.ncontrol do bsys[i][n] = 0.0 end
  end
  local ang = { rc.phi * DTR, rc.the * DTR, rc.psi * DTR }
  local tt, tt_ang = rotens3(ang)
  local rt, rt_ang = rateki3(ang)
  local l3 = { brefd, crefd, brefd }
  local ACC, ROTA = { JEU, JEV, JEW }, { JEP, JEQ, JER }
  local UVW, PQR, ANG, XYZ = ACC, ROTA, { JEPH, JETH, JEPS }, { JEX, JEY, JEZ }
  for k = 1, 3 do
    -- accelerations: m^-1 F - m^-1 (W x P), and I^-1 M - I^-1 (W x H)
    local mi, ri = mainv[k], riinv[k]
    local af, am = asys[ACC[k]], asys[ROTA[k]]
    local dm, dr = {}, {}
    for q = 1, 6 do
      dm[q], dr[q] = product(mi, r.cftot_q, q, qs), product(ri, r.cmtot_q, q, qs, l3)
    end
    dm[1] = dm[1] - mi[3] * rc.clu * qs
    dr[1] = dr[1] - ri[2] * rc.cmu * qs * crefd
    dm[3] = dm[3] + mi[3] * rc.cla * qs
    dr[3] = dr[3] + ri[2] * rc.cma * qs * crefd
    for q = 1, 6 do
      local f = dm[q] - (mi[1] * wxp_u[1][q] + mi[2] * wxp_u[2][q] + mi[3] * wxp_u[3][q])
      local m = dr[q] - (ri[1] * wxh_u[1][q] + ri[2] * wxh_u[2][q] + ri[3] * wxh_u[3][q])
      if q <= 3 then
        af[UVW[q]], am[UVW[q]] = -f / vee, -m / vee
      else
        af[PQR[q - 3]], am[PQR[q - 3]] = f / rot, m / rot
      end
    end
    for i = 1, 3 do af[ANG[i]] = -gee * tt_ang[i][3][k] end
    for n = 1, g.ncontrol do
      bsys[ACC[k]][n] = product(mi, r.cftot_q, 6 + n, qs)
      bsys[ROTA[k]][n] = product(ri, r.cmtot_q, 6 + n, qs, l3)
    end
    -- the angles' rates, and the velocities over the ground
    local ae, ax = asys[ANG[k]], asys[XYZ[k]]
    for i = 1, 3 do
      ae[PQR[i]], ax[UVW[i]] = rt[k][i], tt[k][i]
      local e, t = rt_ang[i][k], tt_ang[i][k]
      ae[ANG[i]] = rot * (e[1] * wrot[1] + e[2] * wrot[2] + e[3] * wrot[3])
      ax[ANG[i]] = -(t[1] * vinf[1] + t[2] * vinf[2] + t[3] * vinf[3]) * vee
    end
  end
  return asys, bsys
end

-- EIGSOL: the eigenmodes of asys: a list of {re, im, vr = [i], vi = [i]}, without those too near
-- zero to be real modes (the position's and heading's). Or nil and why. asys is kept.
function M.eigsol(g, rc, u, asys)
  local a = {}
  for i = 1, NSYS do a[i] = table.move(asys[i], 1, NSYS, 1, {}) end
  local wr, wi, z = eispack.rg(a, NSYS)
  if not wr then return nil, "eigenvalue " .. wi .. " did not converge" end
  local etol = 1.0e-5 * rc.vee / (g.bref * u.l)
  local modes = {}
  for j = 1, NSYS do
    if wr[j] * wr[j] + wi[j] * wi[j] >= etol * etol then
      local m = { re = wr[j], im = wi[j], vr = {}, vi = {} }
      for i = 1, NSYS do
        if wi[j] == 0.0 then
          m.vr[i], m.vi[i] = z[i][j], 0.0
        elseif wi[j] > 0.0 then
          m.vr[i], m.vi[i] = z[i][j], z[i][math.min(j + 1, NSYS)]
        else
          m.vr[i], m.vi[i] = z[i][math.max(j - 1, 1)], -z[i][j]
        end
      end
      modes[#modes + 1] = m
    end
  end
  return modes
end

-- Layouts ------------------------------------------------------------------------------------

-- SYSSHO: the matrices with u, w, p, r, x, z turned to the usual axes (x forward, z down).
function M.outsys(g, asys, bsys)
  local usgn = {}
  for i = 1, NSYS do usgn[i] = 1.0 end
  for _, i in ipairs({ JEU, JEW, JEP, JER, JEX, JEZ }) do usgn[i] = -1.0 end
  local head = "      u         w         q        the        v         p         r        phi   "
    .. "     x         y         z        psi    |  "
  for n = 1, g.ncontrol do head = head .. ("%-12s"):format(g.dname[n]:sub(1, 12)) end
  local L = { "", head }
  for i = 1, NSYS do
    local t = { " " }
    for j = 1, NSYS do t[#t + 1] = fg(asys[i][j] * usgn[i] * usgn[j], 12, 4) end
    t[#t + 1] = "   "
    for n = 1, g.ncontrol do t[#t + 1] = fg(bsys[i][n] * usgn[i], 12, 4) end
    L[#L + 1] = table.concat(t)
  end
  return table.concat(L, "\n") .. "\n"
end

local SHOWN = { { { "u  ", JEU }, { "v  ", JEV }, { "x  ", JEX } }, { { "w  ", JEW }, { "p  ", JEP }, { "y  ", JEY } },
  { { "q  ", JEQ }, { "r  ", JER }, { "z  ", JEZ } }, { { "the", JETH }, { "phi", JEPH }, { "psi", JEPS } } }

-- EIGLST: run case ir's modes, each with its eigenvector.
function M.outmodes(ir, title, modes)
  local L = { ("\n Run case%3d:  %s"):format(ir, title) }
  for j, m in ipairs(modes) do
    L[#L + 1] = ("\n  mode%2d:%s%s"):format(j, fg(m.re, 14, 6), fg(m.im, 14, 6))
    for _, row in ipairs(SHOWN) do
      local a, b, c = row[1], row[2], row[3]
      L[#L + 1] = (" %s:%11.4f%11.4f      %s:%11.4f%11.4f      %s:%s%s"):format(a[1], m.vr[a[2]],
        m.vi[a[2]], b[1], m.vr[b[2]], m.vi[b[2]], c[1], fg(m.vr[c[2]], 12, 4), fg(m.vi[c[2]], 12, 4))
    end
  end
  return table.concat(L, "\n") .. "\n"
end

-- EIGOUT: the eigenvalues of the run cases runs that have them (rc.modes).
function M.eigfile(title, runs)
  local L = { "# " .. title, "# ", "#   Run case     Eigenvalue" }
  for ir, rc in ipairs(runs) do
    for _, m in ipairs(rc.modes or {}) do
      L[#L + 1] = (" %7d%s%s"):format(ir, fg(m.re, 18, 8), fg(m.im, 18, 8))
    end
  end
  return table.concat(L, "\n") .. "\n"
end

return M
