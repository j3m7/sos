-- viscous.lua: the viscous solution, from XFOIL's xoper.f (VISCAL), xbl.f (SETBL, IBLSYS, MRCHUE,
-- MRCHDU, XIFSET, UPDATE, DSLIM), xsolve.f (BLSOLV), xpanel.f (PSWLIN, QWCALC, QDCALC, XYWAKE,
-- IBLPAN, XICALC, UICALC, QVFUE, QISET, GAMQV, STMOVE, UESET), xfoil.f (CDCALC) and xutils.f
-- (SETEXP). Mark Drela, GPL-2.0-or-later.
--
-- The boundary layers on both sides and the wake are coupled to the inviscid flow through the
-- mass defect m = Ue * delta*: the edge speed is the inviscid one plus DIJ times m, where DIJ is
-- the source influence matrix of the airfoil and wake panels. A global Newton iteration solves
-- the BL equations and that coupling together.
--
-- The state lives in st.v (see M.setup). Only fixed Mach and fixed Reynolds number are handled.

local la = require("la")
local spline = require("spline")
local inviscid = require("inviscid")
local bl = require("blsys")

local sqrt, abs, max, min, atan, cos, sin = math.sqrt, math.abs, math.max, math.min, math.atan,
  math.cos, math.sin
local floor = math.floor
local PI = math.pi
local QOPI = 1.0 / (4.0 * PI)
local GAMM1 = 0.4

local M = {}

local function vec(n) return la.vector(n) end

-- Attaches viscous settings to the solution st: opts.re (Reynolds number), opts.acrit (Ncrit,
-- 9), opts.xtr_top, opts.xtr_bot (forced transition x/c, 1 = none), opts.idamp (0: envelope
-- e^n, 1: modified), opts.vaccel (0.01), opts.itmax (20).
function M.setup(st, opts)
  opts = opts or {}
  -- a new solution starts the boundary layer module afresh, as a new XFOIL session does
  if not st.v then bl.reset() end
  local v = st.v or {}
  st.v = v
  v.re = opts.re or v.re or 1.0e6
  local ac = opts.acrit or (v.acrit and v.acrit[1]) or 9.0
  v.acrit = { ac, ac }
  v.xstrip = { opts.xtr_top or (v.xstrip and v.xstrip[1]) or 1.0,
               opts.xtr_bot or (v.xstrip and v.xstrip[2]) or 1.0 }
  v.idamp = opts.idamp or v.idamp or 0
  v.vaccel = opts.vaccel or v.vaccel or 0.01
  v.itmax = opts.itmax or v.itmax or 20
  v.waklen = 1.0
  v.lvconv = false
  return v
end

-- Forgets the boundary layers, so the next point starts them from scratch (OPER's INIT).
function M.reset(st)
  local v = st.v
  if v then v.lblini, v.lipan, v.lvconv = false, false, false end
end

---------------------------------------------------------------------------------------------
-- wake geometry and the source influence matrix

-- Geometrically stretched spacing: out[off+1] = 0, first step ds1, out[off+nn] = smax (SETEXP).
local function setexp(out, off, ds1, smax, nn)
  local sigma = smax / ds1
  local nex = nn - 1
  local rnex = nex
  local rni = 1.0 / rnex
  local aaa = rnex * (rnex - 1.0) * (rnex - 2.0) / 6.0
  local bbb = rnex * (rnex - 1.0) / 2.0
  local ccc = rnex - sigma
  local disc = max(0.0, bbb * bbb - 4.0 * aaa * ccc)
  local ratio
  if nex <= 1 then error("SETEXP: cannot fill array, N too small")
  elseif nex == 2 then ratio = -ccc / bbb + 1.0
  else ratio = (-bbb + sqrt(disc)) / (2.0 * aaa) + 1.0 end
  if ratio ~= 1.0 then
    for _ = 1, 100 do
      local sigman = (ratio ^ nex - 1.0) / (ratio - 1.0)
      local res = sigman ^ rni - sigma ^ rni
      local dresdr = rni * sigman ^ rni * (rnex * ratio ^ (nex - 1) - sigman) / (ratio ^ nex - 1.0)
      local dratio = -res / dresdr
      ratio = ratio + dratio
      if abs(dratio) < 1.0e-5 then break end
    end
  end
  out[off + 1] = 0.0
  local ds = ds1
  for k = 2, nn do
    out[off + k] = out[off + k - 1] + ds
    ds = ds * ratio
  end
end

-- The wake trajectory, following the inviscid streamline from the TE (XYWAKE). The wake nodes
-- are n+1 .. n+nw of the airfoil's arrays, as in XFOIL.
local function xywake(st)
  local f, v, n = st.foil, st.v, st.n
  local x, y, s, nx, ny, apanel = f.x, f.y, f.s, f.nx, f.ny, f.apanel
  local nw = n // 12 + 10 * floor(v.waklen)
  v.nw = nw
  local snew = {}
  local ds1 = 0.5 * (s[2] - s[1] + s[n] - s[n - 1])
  setexp(snew, n, ds1, v.waklen * f.chord, nw)
  local xte, yte = 0.5 * (x[1] + x[n]), 0.5 * (y[1] + y[n])
  local i = n + 1
  local sx, sy = 0.5 * (f.yp[n] - f.yp[1]), 0.5 * (f.xp[1] - f.xp[n])
  local smod = sqrt(sx * sx + sy * sy)
  nx[i], ny[i] = sx / smod, sy / smod
  x[i] = xte - 0.0001 * ny[i]
  y[i] = yte + 0.0001 * nx[i]
  s[i] = s[n]
  local _, psi_x = inviscid.psilin(st, i, x[i], y[i], 1.0, 0.0, false)
  local _, psi_y = inviscid.psilin(st, i, x[i], y[i], 0.0, 1.0, false)
  local g = sqrt(psi_x * psi_x + psi_y * psi_y)
  nx[i + 1], ny[i + 1] = -psi_x / g, -psi_y / g
  apanel[i] = atan(psi_y, psi_x)
  for k = n + 2, n + nw do
    local ds = snew[k] - snew[k - 1]
    x[k] = x[k - 1] - ds * ny[k]
    y[k] = y[k - 1] + ds * nx[k]
    s[k] = s[k - 1] + ds
    if k ~= n + nw then
      _, psi_x = inviscid.psilin(st, k, x[k], y[k], 1.0, 0.0, false)
      _, psi_y = inviscid.psilin(st, k, x[k], y[k], 0.0, 1.0, false)
      g = sqrt(psi_x * psi_x + psi_y * psi_y)
      nx[k + 1], ny[k + 1] = -psi_x / g, -psi_y / g
      apanel[k] = atan(psi_y, psi_x)
    end
  end
  v.lwake, v.awake = true, st.alfa
  v.lwdij = false
end

-- The sensitivities of the streamfunction at (xi, yi), node io, and of its derivative along
-- (nxi, nyi), to the wake sources (PSWLIN's dPsi/dm and dQtan/dm): fills st.dzdm and st.dqdm at
-- n+1 .. n+nw. (XFOIL's psi itself is left out: the wake sources are zero but through these.)
local function pswlin(st, io, xi, yi, nxi, nyi)
  local f, n, nw = st.foil, st.n, st.v.nw
  local x, y, apanel = f.x, f.y, f.apanel
  local dzdm, dqdm = st.dzdm, st.dqdm
  for jo = n + 1, n + nw do dzdm[jo] = 0.0; dqdm[jo] = 0.0 end
  local onwake = io >= n + 1 and io <= n + nw
  for jo = n + 1, n + nw - 1 do
    local jp = jo + 1
    local jm, jq = jo - 1, jp + 1
    if jo == n + 1 then jm = jo elseif jo == n + nw - 1 then jq = jp end
    local dso = sqrt((x[jo] - x[jp]) ^ 2 + (y[jo] - y[jp]) ^ 2)
    local dsio = 1.0 / dso
    local apan = apanel[jo]
    local rx1, ry1 = xi - x[jo], yi - y[jo]
    local rx2, ry2 = xi - x[jp], yi - y[jp]
    local sx, sy = (x[jp] - x[jo]) * dsio, (y[jp] - y[jo]) * dsio
    local x1 = sx * rx1 + sy * ry1
    local x2 = sx * rx2 + sy * ry2
    local yy = sx * ry1 - sy * rx1
    local rs1 = rx1 * rx1 + ry1 * ry1
    local rs2 = rx2 * rx2 + ry2 * ry2
    local sgn
    if onwake then sgn = 1.0 elseif yy < 0.0 or (yy == 0.0 and 1.0 / yy < 0.0) then sgn = -1.0
    else sgn = 1.0 end
    local g1, t1, g2, t2
    if io ~= jo and rs1 > 0.0 then
      g1 = math.log(rs1)
      t1 = atan(sgn * x1, sgn * yy) - (0.5 - 0.5 * sgn) * PI
    else
      g1, t1 = 0.0, 0.0
    end
    if io ~= jp and rs2 > 0.0 then
      g2 = math.log(rs2)
      t2 = atan(sgn * x2, sgn * yy) - (0.5 - 0.5 * sgn) * PI
    else
      g2, t2 = 0.0, 0.0
    end
    local x1i = sx * nxi + sy * nyi
    local x2i = x1i
    local yyi = sx * nyi - sy * nxi

    local x0 = 0.5 * (x1 + x2)
    local rs0 = x0 * x0 + yy * yy
    local g0 = math.log(rs0)
    local t0 = atan(sgn * x0, sgn * yy) - (0.5 - 0.5 * sgn) * PI

    -- 1-0 half-panel
    local dxinv = 1.0 / (x1 - x0)
    local psum = x0 * (t0 - apan) - x1 * (t1 - apan) + 0.5 * yy * (g1 - g0)
    local pdif = ((x1 + x0) * psum + rs1 * (t1 - apan) - rs0 * (t0 - apan) + (x0 - x1) * yy) * dxinv
    local psx1 = -(t1 - apan)
    local psx0 = t0 - apan
    local psyy = 0.5 * (g1 - g0)
    local pdx1 = ((x1 + x0) * psx1 + psum + 2.0 * x1 * (t1 - apan) - pdif) * dxinv
    local pdx0 = ((x1 + x0) * psx0 + psum - 2.0 * x0 * (t0 - apan) + pdif) * dxinv
    local pdyy = ((x1 + x0) * psyy + 2.0 * (x0 - x1 + yy * (t1 - t0))) * dxinv
    local dsm = sqrt((x[jp] - x[jm]) ^ 2 + (y[jp] - y[jm]) ^ 2)
    local dsim = 1.0 / dsm
    dzdm[jm] = dzdm[jm] + QOPI * (-psum * dsim + pdif * dsim)
    dzdm[jo] = dzdm[jo] + QOPI * (-psum * dsio - pdif * dsio)
    dzdm[jp] = dzdm[jp] + QOPI * (psum * (dsio + dsim) + pdif * (dsio - dsim))
    local psni = psx1 * x1i + psx0 * (x1i + x2i) * 0.5 + psyy * yyi
    local pdni = pdx1 * x1i + pdx0 * (x1i + x2i) * 0.5 + pdyy * yyi
    dqdm[jm] = dqdm[jm] + QOPI * (-psni * dsim + pdni * dsim)
    dqdm[jo] = dqdm[jo] + QOPI * (-psni * dsio - pdni * dsio)
    dqdm[jp] = dqdm[jp] + QOPI * (psni * (dsio + dsim) + pdni * (dsio - dsim))

    -- 0-2 half-panel
    dxinv = 1.0 / (x0 - x2)
    psum = x2 * (t2 - apan) - x0 * (t0 - apan) + 0.5 * yy * (g0 - g2)
    pdif = ((x0 + x2) * psum + rs0 * (t0 - apan) - rs2 * (t2 - apan) + (x2 - x0) * yy) * dxinv
    psx0 = -(t0 - apan)
    local psx2 = t2 - apan
    psyy = 0.5 * (g0 - g2)
    pdx0 = ((x0 + x2) * psx0 + psum + 2.0 * x0 * (t0 - apan) - pdif) * dxinv
    local pdx2 = ((x0 + x2) * psx2 + psum - 2.0 * x2 * (t2 - apan) + pdif) * dxinv
    pdyy = ((x0 + x2) * psyy + 2.0 * (x2 - x0 + yy * (t0 - t2))) * dxinv
    local dsp = sqrt((x[jq] - x[jo]) ^ 2 + (y[jq] - y[jo]) ^ 2)
    local dsip = 1.0 / dsp
    dzdm[jo] = dzdm[jo] + QOPI * (-psum * (dsip + dsio) - pdif * (dsip - dsio))
    dzdm[jp] = dzdm[jp] + QOPI * (psum * dsio - pdif * dsio)
    dzdm[jq] = dzdm[jq] + QOPI * (psum * dsip + pdif * dsip)
    psni = psx0 * (x1i + x2i) * 0.5 + psx2 * x2i + psyy * yyi
    pdni = pdx0 * (x1i + x2i) * 0.5 + pdx2 * x2i + pdyy * yyi
    dqdm[jo] = dqdm[jo] + QOPI * (-psni * (dsip + dsio) - pdni * (dsip - dsio))
    dqdm[jp] = dqdm[jp] + QOPI * (psni * dsio - pdni * dsio)
    dqdm[jq] = dqdm[jq] + QOPI * (psni * dsip + pdni * dsip)
  end
end

-- Inviscid tangential speed on the wake for alpha = 0 and 90 degrees (QWCALC).
local function qwcalc(st)
  local f, v, n = st.foil, st.v, st.n
  local q1, q2 = v.qinvu1, v.qinvu2
  local g1, g2 = st.gamu1, st.gamu2
  for i = 1, n do q1[i], q2[i] = g1[i], g2[i] end
  q1[n + 1], q2[n + 1] = q1[n], q2[n]
  local dqdg, qinf = st.dqdg, st.qinf
  for i = n + 2, n + v.nw do
    inviscid.psilin(st, i, f.x[i], f.y[i], f.nx[i], f.ny[i], false)
    local a, b = 0.0, 0.0
    for j = 1, n do
      a = a + dqdg[j] * g1[j]
      b = b + dqdg[j] * g2[j]
    end
    q1[i] = a + qinf * f.ny[i]
    q2[i] = b - qinf * f.nx[i]
  end
end

-- Inviscid speeds on the airfoil and wake at the current alpha (QISET).
local function qiset(st)
  local v = st.v
  local cosa, sina = cos(st.alfa), sin(st.alfa)
  local q1, q2, q, q_a = v.qinvu1, v.qinvu2, st.qinv, st.qinv_a
  for i = 1, st.n + v.nw do
    q[i] = cosa * q1[i] + sina * q2[i]
    q_a[i] = -sina * q1[i] + cosa * q2[i]
  end
end

-- dPsi/dm on the airfoil: the source part of the influence matrix, n+1 rows by n (GGCALC's BIJ).
local function bijcalc(st)
  local f, n = st.foil, st.n
  local x, y, nx, ny = f.x, f.y, f.nx, f.ny
  local bij = la.matrix(n + 1, n)
  for i = 1, n do
    inviscid.psilin(st, i, x[i], y[i], nx[i], ny[i], true)
    local row, dzdm = bij[i], st.dzdm
    for j = 1, n do row[j] = -dzdm[j] end
  end
  if f.sharp then
    local ag1 = atan(-f.yp[1], -f.xp[1])
    local tpi = 2.0 * PI
    local thnew = atan(f.yp[n], f.xp[n])
    local dthet = thnew - ag1
    local q = (dthet + (dthet < 0 and -PI or PI)) / tpi
    q = q < 0 and math.ceil(q) or math.floor(q)
    local ag2 = ag1 + (dthet - tpi * q)
    local abis = 0.5 * (ag1 + ag2)
    local cbis, sbis = cos(abis), sin(abis)
    local ds1 = sqrt((x[1] - x[2]) ^ 2 + (y[1] - y[2]) ^ 2)
    local ds2 = sqrt((x[n] - x[n - 1]) ^ 2 + (y[n] - y[n - 1]) ^ 2)
    local dsmin = min(ds1, ds2)
    local xbis = f.xte - 0.1 * dsmin * cbis
    local ybis = f.yte - 0.1 * dsmin * sbis
    inviscid.psilin(st, 0, xbis, ybis, -sbis, cbis, true)
    local row, dqdm = bij[n], st.dqdm
    for j = 1, n do row[j] = -dqdm[j] end
  end
  return bij
end

-- The source influence matrix DIJ = dQtan/dm for the airfoil and wake (QDCALC).
local function qdcalc(st)
  local f, v, n = st.foil, st.v, st.n
  local nw = v.nw
  local nt = n + nw
  local x, y, nx, ny = f.x, f.y, f.nx, f.ny
  local aij, piv = st.aij, st.aijpiv
  local dij = v.dij
  if not dij or #dij ~= nt then
    dij = la.big("dij", nt, nt)
    v.dij = dij
    v.ladij = false
  end
  -- DIJ may be kept in single precision (la.big); it is computed in double all the same: solved
  -- in single precision it would be less accurate, and it enters the residuals, so the solution
  local col = vec(n + 1)
  local clock = v.clock
  local t0 = clock and clock()
  local function lap(what)
    if not t0 then return end
    local t = clock()
    v.note(("  %s: %.1f s"):format(what, t - t0))
    t0 = t
  end
  if not v.ladij then
    -- airfoil sources on the airfoil
    local bij = bijcalc(st)
    lap("airfoil sources' influence (BIJ)")
    for j = 1, n do
      for i = 1, n + 1 do col[i] = bij[i][j] end
      la.baksub(aij, n + 1, piv, col)
      la.setcol(dij, j, col, 1, n)
    end
    lap("solved for the airfoil sources")
    v.ladij = true
  end

  -- wake sources on the airfoil
  local bw = la.matrix(n + 1, nw)
  for i = 1, n do
    pswlin(st, i, x[i], y[i], nx[i], ny[i])
    local row, dzdm = bw[i], st.dzdm
    for jw = 1, nw do row[jw] = -dzdm[n + jw] end
  end
  if f.sharp then
    for jw = 1, nw do bw[n][jw] = 0.0 end
  end
  for jw = 1, nw do
    for i = 1, n + 1 do col[i] = bw[i][jw] end
    la.baksub(aij, n + 1, piv, col)
    la.setcol(dij, n + jw, col, 1, n)
  end
  bw = nil
  lap("wake sources on the airfoil")

  -- all sources on the wake points
  local cij = la.matrix(nw, n)
  for i = n + 1, nt do
    local iw = i - n
    inviscid.psilin(st, i, x[i], y[i], nx[i], ny[i], true)
    local crow, drow, dqdg, dqdm = cij[iw], dij[i], st.dqdg, st.dqdm
    for j = 1, n do crow[j] = dqdg[j] end
    la.comb(drow, 1, n, 1.0, dqdm)
    pswlin(st, i, x[i], y[i], nx[i], ny[i])
    la.comb(drow, n + 1, nt, 1.0, dqdm)
  end
  lap("all sources on the wake")
  -- add the effect of all sources on the airfoil vorticity, which affects the wake Qtan
  -- (row by row: sum - (-c * d) is sum + c * d to the bit, so the sums are XFOIL's)
  local sum = vec(nt)
  for i = n + 1, nt do
    local crow, drow = cij[i - n], dij[i]
    for j = 1, nt do sum[j] = 0.0 end
    for k = 1, n do la.sub(sum, 1, nt, -crow[k], dij[k]) end
    la.comb(drow, 1, nt, 1.0, drow, 1.0, sum)
  end
  lap("wake vorticity terms")
  -- the first wake point has the same speed as the TE
  la.comb(dij[n + 1], 1, nt, 1.0, dij[n])
  v.lwdij = true
end

---------------------------------------------------------------------------------------------
-- BL stations

-- BL station -> panel node pointers for the current stagnation point (IBLPAN).
local function iblpan(st)
  local v, n, nw, ist = st.v, st.n, st.v.nw, st.ist
  local ipan, vti = v.ipan, v.vti
  local ibl = 1
  for i = ist, 1, -1 do
    ibl = ibl + 1
    ipan[1][ibl], vti[1][ibl] = i, 1.0
  end
  v.iblte[1], v.nbl[1] = ibl, ibl
  ibl = 1
  for i = ist + 1, n do
    ibl = ibl + 1
    ipan[2][ibl], vti[2][ibl] = i, -1.0
  end
  v.iblte[2] = ibl
  for iw = 1, nw do
    ipan[2][ibl + iw], vti[2][ibl + iw] = n + iw, -1.0
  end
  v.nbl[2] = ibl + nw
  -- upper wake pointers (for output only)
  for iw = 1, nw do
    ipan[1][v.iblte[1] + iw] = ipan[2][v.iblte[2] + iw]
    vti[1][v.iblte[1] + iw] = 1.0
  end
  v.lipan = true
end

-- BL arc length on each side and the wake, and the wake gap (XICALC).
local function xicalc(st)
  local f, v, n = st.foil, st.v, st.n
  local s, x, y = f.s, f.x, f.y
  local xeps = 1.0e-7 * (s[n] - s[1])
  local ipan, xssi, iblte, nbl = v.ipan, v.xssi, v.iblte, v.nbl
  local sst = st.sst
  xssi[1][1] = 0.0
  for ibl = 2, iblte[1] do xssi[1][ibl] = max(sst - s[ipan[1][ibl]], xeps) end
  xssi[2][1] = 0.0
  for ibl = 2, iblte[2] do xssi[2][ibl] = max(s[ipan[2][ibl]] - sst, xeps) end
  xssi[1][iblte[1] + 1] = xssi[1][iblte[1]]
  xssi[2][iblte[2] + 1] = xssi[2][iblte[2]]
  for ibl = iblte[2] + 2, nbl[2] do
    local i = ipan[2][ibl]
    local dxssi = sqrt((x[i] - x[i - 1]) ^ 2 + (y[i] - y[i - 1]) ^ 2)
    local ibl1 = iblte[1] + ibl - iblte[2]
    xssi[1][ibl1] = xssi[1][ibl1 - 1] + dxssi
    xssi[2][ibl] = xssi[2][ibl - 1] + dxssi
  end
  -- TE flap (wake gap) cubic
  local telrat = 2.50
  local xp, yp = f.xp, f.yp
  local crosp = (xp[1] * yp[n] - yp[1] * xp[n])
              / sqrt((xp[1] * xp[1] + yp[1] * yp[1]) * (xp[n] * xp[n] + yp[n] * yp[n]))
  local dwdxte = crosp / sqrt(1.0 - crosp * crosp)
  dwdxte = max(dwdxte, -3.0 / telrat)
  dwdxte = min(dwdxte, 3.0 / telrat)
  local aa = 3.0 + telrat * dwdxte
  local bb = -2.0 - telrat * dwdxte
  local wgap = v.wgap
  for iw = 1, v.nw do
    wgap[iw] = 0.0
    if not f.sharp then
      local ibl = iblte[2] + iw
      local zn = 1.0 - (xssi[2][ibl] - xssi[2][iblte[2]]) / (telrat * f.ante)
      if zn >= 0.0 then wgap[iw] = f.ante * (aa + bb * zn) * zn * zn end
    end
  end
end

-- BL station -> Newton system line pointers (IBLSYS), and per line the panel node and sign.
local function iblsys(st)
  local v = st.v
  local iv = 0
  for is = 1, 2 do
    local isys, ipan, vti = v.isys[is], v.ipan[is], v.vti[is]
    for ibl = 2, v.nbl[is] do
      iv = iv + 1
      isys[ibl] = iv
      v.jpan[iv], v.jvti[iv] = ipan[ibl], vti[ibl]
    end
  end
  v.nsys = iv
end

-- Inviscid edge speed from the panel speeds (UICALC).
local function uicalc(st)
  local v = st.v
  for is = 1, 2 do
    local uinv, uinv_a, ipan, vti = v.uinv[is], v.uinv_a[is], v.ipan[is], v.vti[is]
    uinv[1], uinv_a[1] = 0.0, 0.0
    for ibl = 2, v.nbl[is] do
      local i = ipan[ibl]
      uinv[ibl] = vti[ibl] * st.qinv[i]
      uinv_a[ibl] = vti[ibl] * st.qinv_a[i]
    end
  end
end

-- Panel viscous speed from the edge speed (QVFUE).
local function qvfue(st)
  local v = st.v
  for is = 1, 2 do
    local uedg, ipan, vti = v.uedg[is], v.ipan[is], v.vti[is]
    for ibl = 2, v.nbl[is] do v.qvis[ipan[ibl]] = vti[ibl] * uedg[ibl] end
  end
end

local function gamqv(st)
  local v = st.v
  for i = 1, st.n do
    st.gam[i] = v.qvis[i]
    st.gam_a[i] = st.qinv_a[i]
  end
end

-- Ue from the inviscid Ue plus all the source influence (UESET).
local function ueset(st)
  local v = st.v
  local dij, jpan, jvti, nsys = v.dij, v.jpan, v.jvti, v.nsys
  local mass = v.massv
  for is = 1, 2 do
    local uedg, uinv, ipan, vti, isys = v.uedg[is], v.uinv[is], v.ipan[is], v.vti[is], v.isys[is]
    for ibl = 2, v.nbl[is] do
      local dui = la.gdot(-vti[ibl], jvti, dij[ipan[ibl]], jpan, nsys, mass)
      uedg[ibl] = uinv[ibl] + dui
    end
  end
end

-- The mass defect in system order, from the station arrays.
local function gather_mass(st)
  local v = st.v
  local m = v.massv
  for is = 1, 2 do
    local mass, isys = v.mass[is], v.isys[is]
    for ibl = 2, v.nbl[is] do m[isys[ibl]] = mass[ibl] end
  end
end

-- Moves the stagnation point to a new panel, shifting the BL variables (STMOVE).
local function stmove(st)
  local v = st.v
  local istold = st.ist
  inviscid.stfind(st)
  if istold == st.ist then
    xicalc(st)
  else
    iblpan(st)
    uicalc(st)
    xicalc(st)
    iblsys(st)
    local ctau, thet, dstr, uedg, xssi, nbl = v.ctau, v.thet, v.dstr, v.uedg, v.xssi, v.nbl
    local function shift(a, b, idif)
      -- side a gains idif stations at its start, side b loses them
      for ibl = nbl[a], idif + 2, -1 do
        ctau[a][ibl] = ctau[a][ibl - idif]
        thet[a][ibl] = thet[a][ibl - idif]
        dstr[a][ibl] = dstr[a][ibl - idif]
        uedg[a][ibl] = uedg[a][ibl - idif]
      end
      local dudx = uedg[a][idif + 2] / xssi[a][idif + 2]
      for ibl = idif + 1, 2, -1 do
        ctau[a][ibl] = ctau[a][idif + 2]
        thet[a][ibl] = thet[a][idif + 2]
        dstr[a][ibl] = dstr[a][idif + 2]
        uedg[a][ibl] = dudx * xssi[a][ibl]
      end
      for ibl = 2, nbl[b] do
        ctau[b][ibl] = ctau[b][ibl + idif]
        thet[b][ibl] = thet[b][ibl + idif]
        dstr[b][ibl] = dstr[b][ibl + idif]
        uedg[b][ibl] = uedg[b][ibl + idif]
      end
    end
    if st.ist > istold then
      local idif = st.ist - istold
      v.itran[1], v.itran[2] = v.itran[1] + idif, v.itran[2] - idif
      shift(1, 2, idif)
    else
      local idif = istold - st.ist
      v.itran[1], v.itran[2] = v.itran[1] - idif, v.itran[2] + idif
      shift(2, 1, idif)
    end
    -- keep Ue from being zero, in case the stagnation point is right on a node
    local ueps = 1.0e-7
    for is = 1, 2 do
      local ipan, vti = v.ipan[is], v.vti[is]
      for ibl = 2, nbl[is] do
        if uedg[is][ibl] <= ueps then
          local i = ipan[ibl]
          uedg[is][ibl] = ueps
          v.qvis[i] = vti[ibl] * ueps
          st.gam[i] = vti[ibl] * ueps
        end
      end
    end
  end
  for is = 1, 2 do
    local mass, dstr, uedg = v.mass[is], v.dstr[is], v.uedg[is]
    for ibl = 2, v.nbl[is] do mass[ibl] = dstr[ibl] * uedg[ibl] end
  end
end

-- The forced transition arc length on side is (XIFSET), into bl.xiforc.
local function xifset(st, is)
  local f, v, n = st.foil, st.v, st.n
  local xstrip = v.xstrip[is]
  if xstrip >= 1.0 then
    bl.xiforc = v.xssi[is][v.iblte[is]]
    return
  end
  local x, y, s = f.x, f.y, f.s
  local chx, chy = f.xte - f.xle, f.yte - f.yle
  local chsq = chx * chx + chy * chy
  local w1, w3 = v.w1, v.w3
  for i = 1, n do w1[i] = ((x[i] - f.xle) * chx + (y[i] - f.yle) * chy) / chsq end
  spline.splind(w1, w3, s, 1, n, -999.0, -999.0)
  local xiforc
  if is == 1 then
    local str = f.sle + (s[1] - f.sle) * xstrip
    str = spline.sinvrt(str, xstrip, w1, w3, s, n)
    xiforc = min(st.sst - str, v.xssi[is][v.iblte[is]])
  else
    local str = f.sle + (s[n] - f.sle) * xstrip
    str = spline.sinvrt(str, xstrip, w1, w3, s, n)
    xiforc = min(str - st.sst, v.xssi[is][v.iblte[is]])
  end
  if xiforc < 0.0 then
    v.warn("stagnation point is past the trip on side " .. is)
    xiforc = v.xssi[is][v.iblte[is]]
  end
  bl.xiforc = xiforc
end

-- Raises delta* so that Hk is at least hklim (DSLIM).
-- M^2 at edge speed u, from the stagnation enthalpy (as XFOIL writes it inline)
local function msq_of(u)
  return u * u * bl.hstinv / (bl.gm1bl * (1.0 - 0.5 * u * u * bl.hstinv))
end

-- MRCHUE's prescribed Hk for an inverse calculation at station ibl, from station 1 (bl.s1):
-- a slow rise in laminar or turbulent flow, a drop in the wake. itran is the side's transition
-- station, hmax the turbulent or laminar Hk limit.
local function inverse_target(itran, ibl, hmax)
  local a, b = bl.s1, bl.s2
  local htarg
  if ibl < itran then
    htarg = a.hk + 0.03 * (b.x - a.x) / a.t
  elseif ibl == itran then
    htarg = a.hk + (0.03 * (bl.xt - a.x) - 0.15 * (b.x - bl.xt)) / a.t
  elseif bl.wake then
    local const = 0.03 * (b.x - a.x) / a.t
    local hk2 = a.hk
    for _ = 1, 3 do
      local hm = hk2 - 1.0
      hk2 = hk2 - (hk2 + const * hm ^ 3 - a.hk) / (1.0 + 3.0 * const * hm ^ 2)
    end
    htarg = hk2
  else
    htarg = a.hk - 0.15 * (b.x - a.x) / a.t
  end
  if bl.wake then return max(htarg, 1.01) end
  return max(htarg, hmax)
end

local function dslim(dstr, thet, msq, hklim)
  local hk, hk_h = bl.hkin(dstr / thet, msq)
  local dh = max(0.0, hklim - hk) / hk_h
  return dstr + dh * thet
end

---------------------------------------------------------------------------------------------
-- marching the boundary layers

local VTMP = { { 0.0, 0.0, 0.0, 0.0, 0.0 }, { 0.0, 0.0, 0.0, 0.0, 0.0 }, { 0.0, 0.0, 0.0, 0.0, 0.0 },
  { 0.0, 0.0, 0.0, 0.0, 0.0 } }
local VZTMP = { 0.0, 0.0, 0.0, 0.0 }

-- Stores the converged station variables and makes them the "1" station of the next interval.
local function store(v, is, ibl, xsi, ami, cti, thi, dsi, dswaki, uei)
  local b = bl.s2
  if ibl < v.itran[is] then v.ctau[is][ibl] = ami else v.ctau[is][ibl] = cti end
  v.thet[is][ibl] = thi
  v.dstr[is][ibl] = dsi
  v.uedg[is][ibl] = uei
  v.mass[is][ibl] = dsi * uei
  v.tau[is][ibl] = 0.5 * b.r * b.u * b.u * b.cf
  v.dis[is][ibl] = b.r * b.u * b.u * b.u * b.di * b.hs * 0.5
  v.ctq[is][ibl] = b.cq
  v.delt[is][ibl] = b.de
  v.tstr[is][ibl] = b.hs * b.t
  bl.blprv(xsi, ami, cti, thi, dsi, dswaki, uei)
  bl.blkin()
  bl.copy(bl.s2, bl.s1)
end

-- the transition check of the marching routines
local function check_transition(v, is, ibl)
  local w = bl.trchek()
  if w then v.warn(w) end
  if bl.tran then v.itran[is] = ibl else v.itran[is] = ibl + 2 end
  return bl.s2.ampl
end

-- the TE values that start the wake
local function te_values(v)
  local thet, dstr, ctau, iblte = v.thet, v.dstr, v.ctau, v.iblte
  local tte = thet[1][iblte[1]] + thet[2][iblte[2]]
  local dte = dstr[1][iblte[1]] + dstr[2][iblte[2]] + v.ante
  local cte = (ctau[1][iblte[1]] * thet[1][iblte[1]] + ctau[2][iblte[2]] * thet[2][iblte[2]]) / tte
  return cte, tte, dte
end

-- an unconverged station that is garbage: values extrapolated from upstream
local function extrapolate(v, is, ibl, cti, thi, dsi, uei, cte, tte, dte, du)
  local ibm = ibl - 1
  local xssi = v.xssi[is]
  if ibl <= v.iblte[is] then
    thi = v.thet[is][ibm] * sqrt(xssi[ibl] / xssi[ibm])
    dsi = v.dstr[is][ibm] * sqrt(xssi[ibl] / xssi[ibm])
  elseif ibl == v.iblte[is] + 1 then
    cti, thi, dsi = cte, tte, dte
  else
    thi = v.thet[is][ibm]
    local ratlen = (xssi[ibl] - xssi[ibm]) / (10.0 * v.dstr[is][ibm])
    dsi = (v.dstr[is][ibm] + thi * ratlen) / (1.0 + ratlen)
  end
  if ibl == v.itran[is] then cti = 0.05 end
  if ibl > v.itran[is] then cti = v.ctau[is][ibm] end
  if du then
    uei = v.uedg[is][ibm]
  else
    uei = v.uedg[is][ibl]
    if ibl > 2 and ibl < v.nbl[is] then uei = 0.5 * (v.uedg[is][ibl - 1] + v.uedg[is][ibl + 1]) end
  end
  return cti, thi, dsi, uei
end

-- the "2" secondary variables for an unconverged station
local function finish_station(v, is, ibl, xsi, ami, cti, thi, dsi, dswaki, uei)
  bl.blprv(xsi, ami, cti, thi, dsi, dswaki, uei)
  bl.blkin()
  if not bl.simi and not bl.turb then ami = check_transition(v, is, ibl) end
  if ibl < v.itran[is] then bl.blvar(1) else bl.blvar(2) end
  if bl.wake then bl.blvar(3) end
  if ibl < v.itran[is] then bl.blmid(1) else bl.blmid(2) end
  if bl.wake then bl.blmid(3) end
  return ami
end

-- Marches the BLs and wake in direct mode with the current Ue, switching to an inverse mode
-- with a plausible Hk where they separate (MRCHUE). Starts the BLs from scratch.
local function mrchue(st)
  local v = st.v
  local HLMAX, HTMAX = 3.8, 2.5
  local vs2, vsrez = bl.vs2, bl.vsrez
  for is = 1, 2 do
    bl.amcrit = v.acrit[is]
    xifset(st, is)
    local xssi, uedg = v.xssi[is], v.uedg[is]
    -- similarity station from Thwaites' formula
    local xsi, uei = xssi[2], uedg[2]
    bl.bule = 1.0
    local ucon = uei / xsi
    local tsq = 0.45 / (ucon * 6.0 * bl.reybl)
    local thi = sqrt(tsq)
    local dsi = 2.2 * thi
    local ami = 0.0
    local cti = 0.03
    bl.tran, bl.turb = false, false
    v.itran[is] = v.iblte[is]

    for ibl = 2, v.nbl[is] do
      bl.simi = ibl == 2
      bl.wake = ibl > v.iblte[is]
      xsi, uei = xssi[ibl], uedg[ibl]
      local dswaki = bl.wake and v.wgap[ibl - v.iblte[is]] or 0.0
      local direct = true
      local htarg, dmax = 0.0, 0.0
      local cte, tte, dte
      local converged = false
      for _ = 1, 25 do
        bl.blprv(xsi, ami, cti, thi, dsi, dswaki, uei)
        bl.blkin()
        if not bl.simi and not bl.turb then
          ami = check_transition(v, is, ibl)
          if bl.tran and cti <= 0.0 then
            cti = 0.03
            bl.s2.s = cti
          end
        end
        if ibl == v.iblte[is] + 1 then
          cte, tte, dte = te_values(v)
          bl.tesys(cte, tte, dte)
        else
          bl.blsys()
        end

        if direct then
          -- try direct mode (dUe = 0 in the empty 4th line)
          local r = vs2[4]
          r[1], r[2], r[3], r[4] = 0.0, 0.0, 0.0, 1.0
          vsrez[4] = 0.0
          bl.gauss(4, vs2, vsrez)
          dmax = max(abs(vsrez[2] / thi), abs(vsrez[3] / dsi))
          if ibl < v.itran[is] then dmax = max(dmax, abs(vsrez[1] / 10.0)) end
          if ibl >= v.itran[is] then dmax = max(dmax, abs(vsrez[1] / cti)) end
          local rlx = 1.0
          if dmax > 0.3 then rlx = 0.3 / dmax end
          local hmax = HTMAX
          if ibl ~= v.iblte[is] + 1 then
            -- is direct mode still applicable? (from the resulting Hk)
            local msq = msq_of(uei)
            local dtest, ttest = dsi + rlx * vsrez[3], thi + rlx * vsrez[2]
            local htest = dtest / ttest
            local hktest = bl.hkin(htest, msq)
            if ibl < v.itran[is] then hmax = HLMAX end
            direct = hktest < hmax
          end
          if direct then
            if ibl >= v.itran[is] then cti = cti + rlx * vsrez[1] end
            thi = thi + rlx * vsrez[2]
            dsi = dsi + rlx * vsrez[3]
          else
            -- prescribed Hk for the inverse calculation at this station
            htarg = inverse_target(v.itran[is], ibl, hmax)
            if v.trace then v.trace(("MRCHUE: inverse mode at %d, Hk = %.3f"):format(ibl, htarg)) end
            goto continue
          end
        else
          -- inverse mode (Hk prescribed)
          local r = vs2[4]
          local b = bl.s2
          r[1], r[2], r[3], r[4] = 0.0, b.hk_t, b.hk_d, b.hk_u
          vsrez[4] = htarg - b.hk
          bl.gauss(4, vs2, vsrez)
          dmax = max(abs(vsrez[2] / thi), abs(vsrez[3] / dsi), abs(vsrez[4] / uei))
          if ibl >= v.itran[is] then dmax = max(dmax, abs(vsrez[1] / cti)) end
          local rlx = 1.0
          if dmax > 0.3 then rlx = 0.3 / dmax end
          if ibl >= v.itran[is] then cti = cti + rlx * vsrez[1] end
          thi = thi + rlx * vsrez[2]
          dsi = dsi + rlx * vsrez[3]
          uei = uei + rlx * vsrez[4]
        end

        -- eliminate absurd transients
        if ibl >= v.itran[is] then
          cti = min(cti, 0.30)
          cti = max(cti, 0.0000001)
        end
        do
          local hklim = ibl <= v.iblte[is] and 1.02 or 1.00005
          local msq = msq_of(uei)
          dsi = dslim(dsi - dswaki, thi, msq, hklim) + dswaki
        end
        if dmax <= 1.0e-5 then converged = true break end
        ::continue::
      end

      if not converged then
        v.warn(("MRCHUE: convergence failed at %d, side %d, res = %.4e"):format(ibl, is, dmax))
        if dmax > 0.1 and ibl > 3 then
          cti, thi, dsi, uei = extrapolate(v, is, ibl, cti, thi, dsi, uei, cte, tte, dte, false)
        end
        ami = finish_station(v, is, ibl, xsi, ami, cti, thi, dsi, dswaki, uei)
      end

      store(v, is, ibl, xsi, ami, cti, thi, dsi, dswaki, uei)
      if bl.tran or ibl == v.iblte[is] then
        bl.turb = true
        v.tforce[is] = bl.trforc
        v.xssitr[is] = bl.xt
      end
      bl.tran = false
      if ibl == v.iblte[is] then
        thi = v.thet[1][v.iblte[1]] + v.thet[2][v.iblte[2]]
        dsi = v.dstr[1][v.iblte[1]] + v.dstr[2][v.iblte[2]] + v.ante
      end
    end
  end
end

-- Marches the BLs and wake in mixed mode with the current Ue and Hk, along a line
-- quasi-normal to the Ue-Hk characteristic so the separation singularity is never met (MRCHDU).
local function mrchdu(st)
  local v = st.v
  local DEPS, SENSWT = 5.0e-6, 1000.0
  local vs2, vsrez = bl.vs2, bl.vsrez
  local sens, sennew = 0.0, 0.0
  local ami, cti = 0.0, 0.0      -- AMI carries over from station to station, as in XFOIL
  for is = 1, 2 do
    bl.amcrit = v.acrit[is]
    xifset(st, is)
    bl.bule = 1.0
    local itrold = v.itran[is]
    bl.tran, bl.turb = false, false
    v.itran[is] = v.iblte[is]
    local xssi, uedg, thet, dstr, ctau = v.xssi[is], v.uedg[is], v.thet[is], v.dstr[is], v.ctau[is]

    for ibl = 2, v.nbl[is] do
      bl.simi = ibl == 2
      bl.wake = ibl > v.iblte[is]
      local xsi, uei, thi, dsi = xssi[ibl], uedg[ibl], thet[ibl], dstr[ibl]
      if ibl < itrold then
        ami, cti = ctau[ibl], 0.03
      else
        cti = ctau[ibl]
        if cti <= 0.0 then cti = 0.03 end
      end
      local dswaki = bl.wake and v.wgap[ibl - v.iblte[is]] or 0.0
      if ibl <= v.iblte[is] then
        dsi = max(dsi - dswaki, 1.02000 * thi) + dswaki
      else
        dsi = max(dsi - dswaki, 1.00005 * thi) + dswaki
      end

      local ueref, hkref = 0.0, 0.0
      local dmax = 0.0
      local cte, tte, dte
      local converged = false
      for itbl = 1, 25 do
        bl.blprv(xsi, ami, cti, thi, dsi, dswaki, uei)
        bl.blkin()
        if not bl.simi and not bl.turb then ami = check_transition(v, is, ibl) end
        if ibl == v.iblte[is] + 1 then
          cte, tte, dte = te_values(v)
          bl.tesys(cte, tte, dte)
        else
          bl.blsys()
        end
        local b = bl.s2

        if itbl == 1 then
          -- the "baseline" Ue and Hk for the Ue(Hk) relation
          ueref, hkref = b.u, b.hk
          if ibl < v.itran[is] and ibl >= itrold then
            -- was turbulent, now laminar: extrapolate the baseline Hk
            local uem, dsm, thm = uedg[ibl - 1], dstr[ibl - 1], thet[ibl - 1]
            local msq = msq_of(uem)
            hkref = bl.hkin(dsm / thm, msq)
          end
          if ibl < itrold then
            -- was laminar: reinitialize or extrapolate Ctau if it is now turbulent
            if bl.tran then ctau[ibl] = 0.03 end
            if bl.turb then ctau[ibl] = ctau[ibl - 1] end
            if bl.tran or bl.turb then
              cti = ctau[ibl]
              b.s = cti
            end
          end
        end

        if bl.simi or ibl == v.iblte[is] + 1 then
          -- similarity station or first wake point: Ue prescribed
          local r = vs2[4]
          r[1], r[2], r[3], r[4] = 0.0, 0.0, 0.0, b.u_uei
          vsrez[4] = ueref - b.u
        else
          -- the Ue-Hk characteristic slope
          for k = 1, 4 do
            VZTMP[k] = vsrez[k]
            local src, dst = vs2[k], VTMP[k]
            for l = 1, 5 do dst[l] = src[l] end
          end
          local r = VTMP[4]
          r[1], r[2], r[3], r[4] = 0.0, b.hk_t, b.hk_d, b.hk_u * b.u_uei
          VZTMP[4] = 1.0
          bl.gauss(4, VTMP, VZTMP)
          sennew = SENSWT * VZTMP[4] * hkref / ueref
          if itbl <= 5 then
            sens = sennew
          elseif itbl <= 15 then
            sens = 0.5 * (sens + sennew)
          end
          -- the prescribed Ue-Hk combination
          r = vs2[4]
          r[1] = 0.0
          r[2] = b.hk_t * hkref
          r[3] = b.hk_d * hkref
          r[4] = (b.hk_u * hkref + sens / ueref) * b.u_uei
          vsrez[4] = -(hkref * hkref) * (b.hk / hkref - 1.0) - sens * (b.u / ueref - 1.0)
        end

        bl.gauss(4, vs2, vsrez)
        dmax = max(abs(vsrez[2] / thi), abs(vsrez[3] / dsi), abs(vsrez[4] / uei))
        if ibl >= v.itran[is] then dmax = max(dmax, abs(vsrez[1] / (10.0 * cti))) end
        local rlx = 1.0
        if dmax > 0.3 then rlx = 0.3 / dmax end
        if ibl < v.itran[is] then ami = ami + rlx * vsrez[1] end
        if ibl >= v.itran[is] then cti = cti + rlx * vsrez[1] end
        thi = thi + rlx * vsrez[2]
        dsi = dsi + rlx * vsrez[3]
        uei = uei + rlx * vsrez[4]
        if ibl >= v.itran[is] then
          cti = min(cti, 0.30)
          cti = max(cti, 0.0000001)
        end
        local hklim = ibl <= v.iblte[is] and 1.02 or 1.00005
        local msq = msq_of(uei)
        dsi = dslim(dsi - dswaki, thi, msq, hklim) + dswaki
        if dmax <= DEPS then converged = true break end
      end

      if not converged then
        v.warn(("MRCHDU: convergence failed at %d, side %d, res = %.4e"):format(ibl, is, dmax))
        if dmax > 0.1 and ibl > 3 then
          cti, thi, dsi, uei = extrapolate(v, is, ibl, cti, thi, dsi, uei, cte, tte, dte, true)
        end
        ami = finish_station(v, is, ibl, xsi, ami, cti, thi, dsi, dswaki, uei)
      end

      sens = sennew
      store(v, is, ibl, xsi, ami, cti, thi, dsi, dswaki, uei)
      if bl.tran or ibl == v.iblte[is] then
        bl.turb = true
        v.tforce[is] = bl.trforc
        v.xssitr[is] = bl.xt
      end
      bl.tran = false
    end
  end
end

---------------------------------------------------------------------------------------------
-- the global Newton system

-- Sets up the BL Newton system coefficients for the current BL variables and edge speeds
-- (SETBL).
local function setbl(st)
  local f, v, n = st.foil, st.v, st.n
  -- fixed Mach and Re: no CL dependence
  local re_clmr, msq_clmr = 0.0, 0.0
  inviscid.comset(st)
  bl.setflow(st.minf, st.qinf, st.tklam, st.tkl_msq, v.re)
  bl.idampv = v.idamp
  v.ante = f.ante

  if not v.lblini then
    local t0 = v.clock and v.clock()
    mrchue(st)
    v.lblini = true
    if t0 then v.note(("boundary layers started by marching: %.1f s"):format(v.clock() - t0)) end
  end
  mrchdu(st)

  -- usav = the Ue that UESET gives from the current mass
  gather_mass(st)
  for is = 1, 2 do
    local u, s = v.uedg[is], v.usav[is]
    for ibl = 2, v.nbl[is] do s[ibl] = u[ibl] end
  end
  ueset(st)
  for is = 1, 2 do
    local u, s = v.uedg[is], v.usav[is]
    for ibl = 2, v.nbl[is] do u[ibl], s[ibl] = s[ibl], u[ibl] end
  end

  local nsys = v.nsys
  local dij, jpan, jvti = v.dij, v.jpan, v.jvti
  local ipan, vti, iblte, isys = v.ipan, v.vti, v.iblte, v.isys
  local ile1, ile2 = ipan[1][2], ipan[2][2]
  local ite1, ite2 = ipan[1][iblte[1]], ipan[2][iblte[2]]
  local jvte1, jvte2 = isys[1][iblte[1]], isys[2][iblte[2]]
  local dule1 = v.uedg[1][2] - v.usav[1][2]
  local dule2 = v.uedg[2][2] - v.usav[2][2]

  -- LE and TE Ue sensitivities wrt all m values
  local ule1_m, ule2_m, ute1_m, ute2_m = v.ule1_m, v.ule2_m, v.ute1_m, v.ute2_m
  do
    la.gather(ule1_m, -vti[1][2], jvti, dij[ile1], jpan, nsys)
    la.gather(ule2_m, -vti[2][2], jvti, dij[ile2], jpan, nsys)
    la.gather(ute1_m, -vti[1][iblte[1]], jvti, dij[ite1], jpan, nsys)
    la.gather(ute2_m, -vti[2][iblte[2]], jvti, dij[ite2], jpan, nsys)
  end
  local ule1_a, ule2_a = v.uinv_a[1][2], v.uinv_a[2][2]
  v.tindex[1], v.tindex[2] = 0.0, 0.0

  local vs1, vs2, vsrez, vsx = bl.vs1, bl.vs2, bl.vsrez, bl.vsx
  local va, vb, vm, vdel, vz = v.va, v.vb, v.vm, v.vdel, v.vz
  local u1_m, u2_m, d1_m, d2_m = v.u1_m, v.u2_m, v.d1_m, v.d2_m
  local ami, cti = 0.0, 0.0
  local lalfa = v.lalfa

  for is = 1, 2 do
    -- no station "1" at similarity
    for jv = 1, nsys do u1_m[jv] = 0.0; d1_m[jv] = 0.0 end
    local u1_a, d1_a = 0.0, 0.0
    local due1, dds1 = 0.0, 0.0
    bl.bule = 1.0
    bl.amcrit = v.acrit[is]
    xifset(st, is)
    bl.tran, bl.turb = false, false
    local itran = v.itran[is]
    local cte_cte1, cte_cte2, cte_tte1, cte_tte2, tte_tte1, tte_tte2

    for ibl = 2, v.nbl[is] do
      local iv = isys[is][ibl]
      bl.simi = ibl == 2
      bl.wake = ibl > iblte[is]
      bl.tran = ibl == itran
      bl.turb = ibl > itran
      local i = ipan[is][ibl]
      local xsi = v.xssi[is][ibl]
      if ibl < itran then ami = v.ctau[is][ibl] end
      if ibl >= itran then cti = v.ctau[is][ibl] end
      local uei = v.uedg[is][ibl]
      local thi = v.thet[is][ibl]
      local mdi = v.mass[is][ibl]
      local dsi = mdi / uei
      local dswaki = bl.wake and v.wgap[ibl - iblte[is]] or 0.0

      -- derivatives of DSI (= D2)
      local d2_m2 = 1.0 / uei
      local d2_u2 = -dsi / uei
      do
        la.gather(u2_m, -vti[is][ibl], jvti, dij[i], jpan, nsys)
        la.comb(d2_m, 1, nsys, d2_u2, u2_m)
      end
      d2_m[iv] = d2_m[iv] + d2_m2
      local u2_a = v.uinv_a[is][ibl]
      local d2_a = d2_u2 * u2_a
      -- "forced" changes due to the mismatch between UEDG and USAV = UINV + dij*MASS
      local due2 = v.uedg[is][ibl] - v.usav[is][ibl]
      local dds2 = d2_u2 * due2

      bl.blprv(xsi, ami, cti, thi, dsi, dswaki, uei)
      bl.blkin()
      if bl.tran then
        local w = bl.trchek()
        if w then v.warn(w) end
        ami = bl.s2.ampl
      end
      if ibl == itran and not bl.tran then
        v.warn(("SETBL: Xtr??? n1 n2: %g %g"):format(bl.s1.ampl, bl.s2.ampl))
      end

      if ibl == iblte[is] + 1 then
        -- start of the wake: TE base thickness added to delta*
        local thet, dstr, ctau, uedg = v.thet, v.dstr, v.ctau, v.uedg
        local t1, t2 = thet[1][iblte[1]], thet[2][iblte[2]]
        local tte = t1 + t2
        local dte = dstr[1][iblte[1]] + dstr[2][iblte[2]] + v.ante
        local cte = (ctau[1][iblte[1]] * t1 + ctau[2][iblte[2]] * t2) / tte
        bl.tesys(cte, tte, dte)
        tte_tte1, tte_tte2 = 1.0, 1.0
        local dte_mte1 = 1.0 / uedg[1][iblte[1]]
        local dte_ute1 = -dstr[1][iblte[1]] / uedg[1][iblte[1]]
        local dte_mte2 = 1.0 / uedg[2][iblte[2]]
        local dte_ute2 = -dstr[2][iblte[2]] / uedg[2][iblte[2]]
        cte_cte1, cte_cte2 = t1 / tte, t2 / tte
        cte_tte1 = (ctau[1][iblte[1]] - cte) / tte
        cte_tte2 = (ctau[2][iblte[2]] - cte) / tte
        -- D1 depends on both TE delta* values
        la.comb(d1_m, 1, nsys, dte_ute1, ute1_m, dte_ute2, ute2_m)
        d1_m[jvte1] = d1_m[jvte1] + dte_mte1
        d1_m[jvte2] = d1_m[jvte2] + dte_mte2
        due1 = 0.0
        dds1 = dte_ute1 * (uedg[1][iblte[1]] - v.usav[1][iblte[1]])
             + dte_ute2 * (uedg[2][iblte[2]] - v.usav[2][iblte[2]])
      else
        bl.blsys()
      end

      -- wall shear etc. for output
      do
        local b = bl.s2
        v.tau[is][ibl] = 0.5 * b.r * b.u * b.u * b.cf
        v.dis[is][ibl] = b.r * b.u * b.u * b.u * b.di * b.hs * 0.5
        v.ctq[is][ibl] = b.cq
        v.delt[is][ibl] = b.de
      end

      -- XI sensitivities wrt LE Ue changes
      local xi_ule1, xi_ule2
      if is == 1 then
        xi_ule1, xi_ule2 = st.sst_go, -st.sst_gp
      else
        xi_ule1, xi_ule2 = -st.sst_go, st.sst_gp
      end
      local ule = v.ule_m
      la.comb(ule, 1, nsys, xi_ule1, ule1_m, xi_ule2, ule2_m)

      -- the BL coefficients into the main Jacobian
      local a, b, d, rows = va[iv], vb[iv], vdel[iv], vm[iv]
      for k = 1, 3 do
        local s1, s2 = vs1[k], vs2[k]
        local s13, s14, s23, s24 = s1[3], s1[4], s2[3], s2[4]
        local sx = s1[5] + s2[5] + vsx[k]
        la.comb(rows[k], 1, nsys, s13, d1_m, s14, u1_m, s23, d2_m, s24, u2_m, sx, ule)
        b[2 * k - 1], b[2 * k] = s1[1], s1[2]
        a[2 * k - 1], a[2 * k] = s2[1], s2[2]
        if lalfa then
          d[2 * k] = bl.vsr[k] * re_clmr + bl.vsm[k] * msq_clmr
        else
          d[2 * k] = (s14 * u1_a + s13 * d1_a) + (s24 * u2_a + s23 * d2_a)
                   + sx * (xi_ule1 * ule1_a + xi_ule2 * ule2_a)
        end
        d[2 * k - 1] = vsrez[k] + (s14 * due1 + s13 * dds1) + (s24 * due2 + s23 * dds2)
                     + sx * (xi_ule1 * dule1 + xi_ule2 * dule2)
      end

      if ibl == iblte[is] + 1 then
        -- coefficients for TTE, DTE, etc
        for k = 1, 3 do
          local s1 = vs1[k]
          vz[2 * k - 1] = s1[1] * cte_cte1
          vz[2 * k] = s1[1] * cte_tte1 + s1[2] * tte_tte1
          b[2 * k - 1] = s1[1] * cte_cte2
          b[2 * k] = s1[1] * cte_tte2 + s1[2] * tte_tte2
        end
      end

      -- turbulent intervals follow the transition interval
      if bl.tran then
        bl.turb = true
        itran = ibl
        v.itran[is] = ibl
        v.tforce[is] = bl.trforc
        v.xssitr[is] = bl.xt
        -- transition x/c, for output
        local str = is == 1 and st.sst - bl.xt or st.sst + bl.xt
        local chx, chy = f.xte - f.xle, f.yte - f.yle
        local chsq = chx * chx + chy * chy
        local xtr = spline.seval(str, f.x, f.xp, f.s, n)
        local ytr = spline.seval(str, f.y, f.yp, f.s, n)
        v.xoctr[is] = ((xtr - f.xle) * chx + (ytr - f.yle) * chy) / chsq
        v.yoctr[is] = ((ytr - f.yle) * chx - (xtr - f.xle) * chy) / chsq
      end
      bl.tran = false

      if ibl == iblte[is] then
        -- "2" variables at the TE to the wake correlations for the next station
        bl.turb, bl.wake = true, true
        bl.blvar(3)
        bl.blmid(3)
      end

      u1_m, u2_m = u2_m, u1_m
      d1_m, d2_m = d2_m, d1_m
      u1_a, d1_a = u2_a, d2_a
      due1, dds1 = due2, dds2

      local x1, x2 = bl.s1.x, bl.s2.x
      if ibl == itran and x2 > x1 then
        if is == 1 then
          v.tindex[is] = (st.ist - itran + 3) - (bl.xt - x1) / (x2 - x1)
        else
          v.tindex[is] = (st.ist + itran - 2) + (bl.xt - x1) / (x2 - x1)
        end
      end
      bl.copy(bl.s2, bl.s1)
    end
    v.itran[is] = itran
    if v.tforce[is] then
      v.note(("side %d forced transition at x/c = %7.4f %5d"):format(is, v.xoctr[is], itran))
    else
      v.note(("side %d  free  transition at x/c = %7.4f %5d"):format(is, v.xoctr[is], itran))
    end
  end
  v.u1_m, v.u2_m, v.d1_m, v.d2_m = u1_m, u2_m, d1_m, d2_m
end

-- Solves the coupled viscous-inviscid Newton system: block tridiagonal in the BL variables,
-- dense in the mass (BLSOLV). The solution replaces vdel.
local function blsolv(st)
  local f, v, n = st.foil, st.v, st.n
  local nsys = v.nsys
  local va, vb, vm, vdel, vz = v.va, v.vb, v.vm, v.vdel, v.vz
  -- columns of VM are read a whole column at a time (la.getcol over all its rows, vrows[3 *
  -- (kv - 1) + k] = vm[kv][k]): an element of a single-precision row costs a metamethod
  local vrows, col = v.vrows, v.vcol
  local ivte1 = v.isys[1][v.iblte[1]]
  local ivz = v.isys[2][v.iblte[2] + 1]
  local vacc1 = v.vaccel
  local vacc2 = v.vaccel * 2.0 / (f.s[n] - f.s[1])
  local vacc3 = vacc2
  local sub = la.sub

  for iv = 1, nsys do
    local ivp = iv + 1
    local a, d = va[iv], vdel[iv]
    local rows = vm[iv]
    local m1, m2, m3 = rows[1], rows[2], rows[3]

    -- invert the VA block: normalize the first row
    local pivot = 1.0 / a[1]
    a[2] = a[2] * pivot
    la.comb(m1, iv, nsys, pivot, m1)
    d[1] = d[1] * pivot
    d[2] = d[2] * pivot
    -- eliminate the lower first column
    for k = 2, 3 do
      local vtmp = a[2 * k - 1]
      a[2 * k] = a[2 * k] - vtmp * a[2]
      local mk = rows[k]
      la.sub(mk, iv, nsys, vtmp, m1)
      d[2 * k - 1] = d[2 * k - 1] - vtmp * d[1]
      d[2 * k] = d[2 * k] - vtmp * d[2]
    end
    -- normalize the second row
    pivot = 1.0 / a[4]
    la.comb(m2, iv, nsys, pivot, m2)
    d[3] = d[3] * pivot
    d[4] = d[4] * pivot
    -- eliminate the lower second column
    local vtmp = a[6]
    la.sub(m3, iv, nsys, vtmp, m2)
    d[5] = d[5] - vtmp * d[3]
    d[6] = d[6] - vtmp * d[4]
    -- normalize the third row
    pivot = 1.0 / m3[iv]
    la.comb(m3, ivp, nsys, pivot, m3)
    d[5] = d[5] * pivot
    d[6] = d[6] * pivot
    -- eliminate the upper third column
    local vtmp1, vtmp2 = m1[iv], m2[iv]
    la.sub(m1, ivp, nsys, vtmp1, m3)
    la.sub(m2, ivp, nsys, vtmp2, m3)
    d[1] = d[1] - vtmp1 * d[5]
    d[3] = d[3] - vtmp2 * d[5]
    d[2] = d[2] - vtmp1 * d[6]
    d[4] = d[4] - vtmp2 * d[6]
    -- eliminate the upper second column
    vtmp = a[2]
    la.sub(m1, ivp, nsys, vtmp, m2)
    d[1] = d[1] - vtmp * d[3]
    d[2] = d[2] - vtmp * d[4]

    if iv == nsys then break end

    -- eliminate the VB(iv+1) block
    local b, dp, prow = vb[ivp], vdel[ivp], vm[ivp]
    for k = 1, 3 do
      local t1, t2 = b[2 * k - 1], b[2 * k]
      local mk = prow[k]
      local t3 = mk[iv]
      la.sub(mk, ivp, nsys, t1, m1, t2, m2, t3, m3)
      dp[2 * k - 1] = dp[2 * k - 1] - (t1 * d[1] + t2 * d[3] + t3 * d[5])
      dp[2 * k] = dp[2 * k] - (t1 * d[2] + t2 * d[4] + t3 * d[6])
    end

    if iv == ivte1 then
      -- eliminate the VZ block
      local dz, zrow = vdel[ivz], vm[ivz]
      for k = 1, 3 do
        local t1, t2 = vz[2 * k - 1], vz[2 * k]
        local mk = zrow[k]
        la.sub(mk, ivp, nsys, t1, m1, t2, m2)
        dz[2 * k - 1] = dz[2 * k - 1] - (t1 * d[1] + t2 * d[3])
        dz[2 * k] = dz[2 * k] - (t1 * d[2] + t2 * d[4])
      end
    end

    if ivp ~= nsys then
      -- eliminate the lower VM column
      local d5, d6 = d[5], d[6]
      la.getcol(col, vrows, iv, 3 * iv + 4, 3 * nsys)
      for kv = iv + 2, nsys do
        local krows, dk = vm[kv], vdel[kv]
        local r1, r2, r3 = krows[1], krows[2], krows[3]
        local b3 = 3 * kv - 3
        local t1, t2, t3 = col[b3 + 1], col[b3 + 2], col[b3 + 3]
        local p1, p2, p3 = abs(t1) > vacc1, abs(t2) > vacc2, abs(t3) > vacc3
        if p1 then sub(r1, ivp, nsys, t1, m3) end
        if p2 then sub(r2, ivp, nsys, t2, m3) end
        if p3 then sub(r3, ivp, nsys, t3, m3) end
        if p1 then
          dk[1] = dk[1] - t1 * d5
          dk[2] = dk[2] - t1 * d6
        end
        if p2 then
          dk[3] = dk[3] - t2 * d5
          dk[4] = dk[4] - t2 * d6
        end
        if p3 then
          dk[5] = dk[5] - t3 * d5
          dk[6] = dk[6] - t3 * d6
        end
      end
    end
  end

  -- back substitution
  for iv = nsys, 2, -1 do
    local t5, t6 = vdel[iv][5], vdel[iv][6]
    la.getcol(col, vrows, iv, 1, 3 * iv - 3)
    for kv = iv - 1, 1, -1 do
      local dk, b3 = vdel[kv], 3 * kv - 3
      local c1, c2, c3 = col[b3 + 1], col[b3 + 2], col[b3 + 3]
      dk[1] = dk[1] - c1 * t5
      dk[3] = dk[3] - c2 * t5
      dk[5] = dk[5] - c3 * t5
      dk[2] = dk[2] - c1 * t6
      dk[4] = dk[4] - c2 * t6
      dk[6] = dk[6] - c3 * t6
    end
  end
end

-- Adds the Newton deltas to the BL variables, under-relaxing excessive changes (UPDATE).
-- Returns the rms change, the largest one, its variable, station and side, and the
-- relaxation factor.
local function update(st)
  local f, v, n = st.foil, st.v, st.n
  local nsys, dij, jpan, jvti, vdel = v.nsys, v.dij, v.jpan, v.jvti, v.vdel
  local lalfa = v.lalfa
  local DALMAX, DALMIN = 0.5 * PI / 180, -0.5 * PI / 180
  local DCLMAX, DCLMIN = 0.5, -0.5
  local minf, qinf = st.minf, st.qinf
  local hstinv = GAMM1 * (minf / qinf) ^ 2 / (1.0 + 0.5 * GAMM1 * minf * minf)
  local unew, u_ac, qnew, q_ac = v.unew, v.u_ac, v.qnew, v.q_ac

  -- new Ue assuming no under-relaxation, and its sensitivity to alpha or CL
  local mass = v.massv
  local d31, d32 = v.d31, v.d32
  for jv = 1, nsys do
    local dj = vdel[jv]
    d31[jv] = mass[jv] + dj[5]
    d32[jv] = -dj[6]
  end
  for is = 1, 2 do
    local ipan, vti = v.ipan[is], v.vti[is]
    for ibl = 2, v.nbl[is] do
      local dui, dui_ac = la.gdot(-vti[ibl], jvti, dij[ipan[ibl]], jpan, nsys, d31, d32)
      local uinv_ac = lalfa and 0.0 or v.uinv_a[is][ibl]
      unew[is][ibl] = v.uinv[is][ibl] + dui
      u_ac[is][ibl] = uinv_ac + dui_ac
    end
  end
  -- new Qtan from the new Ue
  for is = 1, 2 do
    local ipan, vti = v.ipan[is], v.vti[is]
    for ibl = 2, v.iblte[is] do
      local i = ipan[ibl]
      qnew[i] = vti[ibl] * unew[is][ibl]
      q_ac[i] = vti[ibl] * u_ac[is][ibl]
    end
  end

  -- the new CL from this Qtan
  local sa, ca = sin(st.alfa), cos(st.alfa)
  local beta = sqrt(1.0 - minf * minf)
  local beta_msq = -0.5 / beta
  local bfac = 0.5 * minf * minf / (1.0 + beta)
  local bfac_msq = 0.5 / (1.0 + beta) - bfac / (1.0 + beta) * beta_msq
  local clnew, cl_a, cl_ms, cl_ac = 0.0, 0.0, 0.0, 0.0
  local x, y = f.x, f.y
  local cginc = 1.0 - (qnew[1] / qinf) ^ 2
  local cpg1 = cginc / (beta + bfac * cginc)
  local cpg1_ms = -cpg1 / (beta + bfac * cginc) * (beta_msq + bfac_msq * cginc)
  local cpi_q = -2.0 * qnew[1] / (qinf * qinf)
  local cpc_cpi = (1.0 - bfac * cpg1) / (beta + bfac * cginc)
  local cpg1_ac = cpc_cpi * cpi_q * q_ac[1]
  for i = 1, n do
    local ip = i == n and 1 or i + 1
    cginc = 1.0 - (qnew[ip] / qinf) ^ 2
    local cpg2 = cginc / (beta + bfac * cginc)
    local cpg2_ms = -cpg2 / (beta + bfac * cginc) * (beta_msq + bfac_msq * cginc)
    cpi_q = -2.0 * qnew[ip] / (qinf * qinf)
    cpc_cpi = (1.0 - bfac * cpg2) / (beta + bfac * cginc)
    local cpg2_ac = cpc_cpi * cpi_q * q_ac[ip]
    local dx = (x[ip] - x[i]) * ca + (y[ip] - y[i]) * sa
    local dx_a = -(x[ip] - x[i]) * sa + (y[ip] - y[i]) * ca
    local ag = 0.5 * (cpg2 + cpg1)
    local ag_ms = 0.5 * (cpg2_ms + cpg1_ms)
    local ag_ac = 0.5 * (cpg2_ac + cpg1_ac)
    clnew = clnew + dx * ag
    cl_a = cl_a + dx_a * ag
    cl_ms = cl_ms + dx * ag_ms
    cl_ac = cl_ac + dx * ag_ac
    cpg1, cpg1_ms, cpg1_ac = cpg2, cpg2_ms, cpg2_ac
  end

  local rlx = 1.0
  local dac
  if lalfa then
    -- alpha prescribed: AC is CL (Re(CL) is fixed here, so MINF_CL = 0)
    dac = (clnew - st.cl) / (1.0 - cl_ac)
    if rlx * dac > DCLMAX then rlx = DCLMAX / dac end
    if rlx * dac < DCLMIN then rlx = DCLMIN / dac end
  else
    -- CL prescribed: AC is alpha
    dac = (clnew - v.clspec) / (0.0 - cl_ac - cl_a)
    if rlx * dac > DALMAX then rlx = DALMAX / dac end
    if rlx * dac < DALMIN then rlx = DALMIN / dac end
  end

  local rmsbl, rmxbl = 0.0, 0.0
  local vmxbl, imxbl, ismxbl = " ", 0, 0
  local DHI, DLO = 1.5, -0.5
  for is = 1, 2 do
    local isys, ctau, thet, dstr, uedg = v.isys[is], v.ctau[is], v.thet[is], v.dstr[is], v.uedg[is]
    local itran = v.itran[is]
    for ibl = 2, v.nbl[is] do
      local dl = vdel[isys[ibl]]
      local dctau = dl[1] - dac * dl[2]
      local dthet = dl[3] - dac * dl[4]
      local dmass = dl[5] - dac * dl[6]
      local duedg = unew[is][ibl] + dac * u_ac[is][ibl] - uedg[ibl]
      local ddstr = (dmass - dstr[ibl] * duedg) / uedg[ibl]
      local dn1
      if ibl < itran then dn1 = dctau / 10.0 else dn1 = dctau / ctau[ibl] end
      local dn2 = dthet / thet[ibl]
      local dn3 = ddstr / dstr[ibl]
      local dn4 = abs(duedg) / 0.25
      rmsbl = rmsbl + dn1 * dn1 + dn2 * dn2 + dn3 * dn3 + dn4 * dn4
      local rdn1 = rlx * dn1
      if abs(dn1) > abs(rmxbl) then
        rmxbl = dn1
        vmxbl = ibl < itran and "n" or "C"
        imxbl, ismxbl = ibl, is
      end
      if rdn1 > DHI then rlx = DHI / dn1 end
      if rdn1 < DLO then rlx = DLO / dn1 end
      local rdn2 = rlx * dn2
      if abs(dn2) > abs(rmxbl) then rmxbl, vmxbl, imxbl, ismxbl = dn2, "T", ibl, is end
      if rdn2 > DHI then rlx = DHI / dn2 end
      if rdn2 < DLO then rlx = DLO / dn2 end
      local rdn3 = rlx * dn3
      if abs(dn3) > abs(rmxbl) then rmxbl, vmxbl, imxbl, ismxbl = dn3, "D", ibl, is end
      if rdn3 > DHI then rlx = DHI / dn3 end
      if rdn3 < DLO then rlx = DLO / dn3 end
      local rdn4 = rlx * dn4
      if abs(dn4) > abs(rmxbl) then rmxbl, vmxbl, imxbl, ismxbl = duedg, "U", ibl, is end
      if rdn4 > DHI then rlx = DHI / dn4 end
      if rdn4 < DLO then rlx = DLO / dn4 end
    end
  end
  rmsbl = sqrt(rmsbl / (4.0 * (v.nbl[1] + v.nbl[2])))

  if lalfa then
    st.cl = st.cl + rlx * dac
  else
    st.alfa = st.alfa + rlx * dac
  end

  -- update the BL variables with the under-relaxed changes
  for is = 1, 2 do
    local isys, ctau, thet, dstr, uedg, mass = v.isys[is], v.ctau[is], v.thet[is], v.dstr[is],
      v.uedg[is], v.mass[is]
    local itran, iblte = v.itran[is], v.iblte[is]
    for ibl = 2, v.nbl[is] do
      local dl = vdel[isys[ibl]]
      local dctau = dl[1] - dac * dl[2]
      local dthet = dl[3] - dac * dl[4]
      local dmass = dl[5] - dac * dl[6]
      local duedg = unew[is][ibl] + dac * u_ac[is][ibl] - uedg[ibl]
      local ddstr = (dmass - dstr[ibl] * duedg) / uedg[ibl]
      ctau[ibl] = ctau[ibl] + rlx * dctau
      thet[ibl] = thet[ibl] + rlx * dthet
      dstr[ibl] = dstr[ibl] + rlx * ddstr
      uedg[ibl] = uedg[ibl] + rlx * duedg
      local dswaki = ibl > iblte and v.wgap[ibl - iblte] or 0.0
      if ibl >= itran then ctau[ibl] = min(ctau[ibl], 0.25) end
      local hklim = ibl <= iblte and 1.02 or 1.00005
      local u = uedg[ibl]
      local msq = u * u * hstinv / (GAMM1 * (1.0 - 0.5 * u * u * hstinv))
      dstr[ibl] = dslim(dstr[ibl] - dswaki, thet[ibl], msq, hklim) + dswaki
      mass[ibl] = dstr[ibl] * uedg[ibl]
    end
    -- no "islands" of negative Ue
    for ibl = 3, iblte do
      if uedg[ibl - 1] > 0.0 and uedg[ibl] <= 0.0 then
        uedg[ibl] = uedg[ibl - 1]
        mass[ibl] = dstr[ibl] * uedg[ibl]
      end
    end
  end

  -- the upper wake arrays are the lower wake arrays
  local t1, t2 = v.iblte[1], v.iblte[2]
  for kbl = 1, v.nbl[2] - t2 do
    for _, a in ipairs(v.blarrays) do a[1][t1 + kbl] = a[2][t2 + kbl] end
  end
  return rmsbl, rmxbl, vmxbl, imxbl, ismxbl, rlx
end

-- CD from the wake momentum thickness far downstream (Squire-Young), and the friction drag
-- (CDCALC).
local function cdcalc(st)
  local f, v = st.foil, st.v
  local sa, ca = sin(st.alfa), cos(st.alfa)
  local qinf = st.qinf
  if v.lblini then
    local nb = v.nbl[2]
    local thwake = v.thet[2][nb]
    local urat = v.uedg[2][nb] / qinf
    local uewake = v.uedg[2][nb] * (1.0 - st.tklam) / (1.0 - st.tklam * urat * urat)
    local shwake = v.dstr[2][nb] / v.thet[2][nb]
    st.cd = 2.0 * thwake * (uewake / qinf) ^ (0.5 * (5.0 + shwake))
  else
    st.cd = 0.0
  end
  local cdf = 0.0
  local x, y = f.x, f.y
  for is = 1, 2 do
    local ipan, tau = v.ipan[is], v.tau[is]
    for ibl = 3, v.iblte[is] do
      local i, im = ipan[ibl], ipan[ibl - 1]
      local dx = (x[i] - x[im]) * ca + (y[i] - y[im]) * sa
      cdf = cdf + 0.5 * (tau[ibl] + tau[ibl - 1]) * dx * 2.0 / (qinf * qinf)
    end
  end
  st.cdf = cdf
end

---------------------------------------------------------------------------------------------

-- the arrays sized by the number of nodes, made once per paneling
local function allocate(st)
  local v, n = st.v, st.n
  local nw = v.nw
  local nt = n + nw
  if v.alloc_n == nt then return end
  local nb = nt + 4
  local function sides() return { vec(nb), vec(nb) } end
  v.ipan, v.vti, v.isys = sides(), sides(), sides()
  v.xssi, v.uedg, v.uinv, v.uinv_a = sides(), sides(), sides(), sides()
  v.ctau, v.thet, v.dstr, v.mass, v.usav = sides(), sides(), sides(), sides(), sides()
  v.tau, v.dis, v.ctq, v.delt, v.tstr = sides(), sides(), sides(), sides(), sides()
  v.unew, v.u_ac = sides(), sides()
  v.blarrays = { v.ctau, v.thet, v.dstr, v.uedg, v.tau, v.dis, v.ctq, v.delt, v.tstr }
  v.iblte, v.nbl, v.itran = { 0, 0 }, { 0, 0 }, { 0, 0 }
  v.tforce, v.xssitr, v.xoctr, v.yoctr, v.tindex = { false, false }, { 0.0, 0.0 }, { 0.0, 0.0 },
    { 0.0, 0.0 }, { 0.0, 0.0 }
  v.wgap = vec(nw)
  v.qinvu1, v.qinvu2, v.qvis, v.cpv = vec(nt), vec(nt), vec(nt), vec(nt)
  v.qnew, v.q_ac = vec(nt), vec(nt)
  v.w1, v.w3 = vec(n), vec(n)
  v.jpan, v.jvti, v.massv, v.d31, v.d32 = vec(nt), vec(nt), vec(nt), vec(nt), vec(nt)
  -- the vectors the VM rows are made of are single precision with them (la.bigrow)
  local function mrow() return la.bigrow("vm", nt) end
  v.ule1_m, v.ule2_m, v.ute1_m, v.ute2_m = mrow(), mrow(), mrow(), mrow()
  v.ule_m = mrow()
  v.u1_m, v.u2_m, v.d1_m, v.d2_m = mrow(), mrow(), mrow(), mrow()
  v.va, v.vb, v.vdel, v.vm, v.vrows = {}, {}, {}, {}, {}
  v.vcol = vec(3 * nt)
  for iv = 1, nt do
    v.va[iv] = vec(6)
    v.vb[iv] = vec(6)
    v.vdel[iv] = vec(6)
    local rows = { mrow(), mrow(), mrow() }
    v.vm[iv] = rows
    for k = 1, 3 do v.vrows[3 * iv - 3 + k] = rows[k] end
  end
  v.vz = vec(6)
  for i = n + 1, nt do
    st.qinv[i], st.qinv_a[i], st.dzdm[i], st.dqdm[i] = 0.0, 0.0, 0.0, 0.0
  end
  v.alloc_n = nt
  v.lblini, v.lipan, v.lvconv = false, false, false
end

-- Converges the viscous solution at the current operating point (VISCAL): st.alfa and the
-- inviscid solution are set (inviscid.specal or speccl), v.lalfa says which one is held fixed
-- (alpha, or v.clspec). Returns true when converged, false after niter iterations.
-- progress(iter, rms, max, var, ibl, is, rlx) is called after each iteration.
function M.viscal(st, niter, progress)
  local v, f, n = st.v, st.foil, st.n
  v.warn = v.warn or function() end
  v.note = v.note or function() end

  local clock = v.clock
  if not v.lwake then
    local t0 = clock and clock()
    xywake(st)
    allocate(st)
    if t0 then v.note(("wake: %d nodes, %.1f s"):format(v.nw, clock() - t0)) end
  end
  qwcalc(st)
  qiset(st)
  if not v.lipan then
    if v.lblini then gamqv(st) end
    inviscid.stfind(st)
    iblpan(st)
    xicalc(st)
    iblsys(st)
  end
  uicalc(st)
  if not v.lblini then
    for is = 1, 2 do
      for ibl = 1, v.nbl[is] do v.uedg[is][ibl] = v.uinv[is][ibl] end
    end
  end
  if v.lvconv then
    -- the right CL if a converged point exists
    qvfue(st)
    gamqv(st)
    inviscid.clcalc(st)
    cdcalc(st)
  end
  if not v.lwdij or not v.ladij then
    v.note(("source influence matrix (%d by %d) ..."):format(n + v.nw, n + v.nw))
    local t0 = clock and clock()
    qdcalc(st)
    if t0 then v.note(("source influence matrix: %.1f s"):format(clock() - t0)) end
  end

  -- each iteration's times go to the progress callback: building the Newton system (SETBL,
  -- including the boundary layer march), its solve (BLSOLV), and the update with CL and CD
  local converged = false
  local t0, t1, t2 = 0.0, 0.0, 0.0
  for iter = 1, niter do
    if clock then t0 = clock() end
    setbl(st)
    if clock then t1 = clock() end
    blsolv(st)
    if clock then t2 = clock() end
    local rms, rmx, var, ibl, is, rlx = update(st)
    if v.lalfa then
      inviscid.comset(st)
    else
      qiset(st)
      uicalc(st)
    end
    qvfue(st)
    gamqv(st)
    stmove(st)
    inviscid.clcalc(st)
    cdcalc(st)
    if progress then
      local t3 = clock and clock() or 0.0
      progress(iter, rms, rmx, var, ibl, is, rlx, t1 - t0, t2 - t1, t3 - t2)
    end
    if rms < 1.0e-4 then
      converged = true
      v.lvconv = true
      v.avisc, v.mvisc = st.alfa, st.minf
      break
    end
  end
  st.cp_ok = inviscid.cpcalc(n + v.nw, st.qinv, st.qinf, st.minf, st.cpi)
  inviscid.cpcalc(n + v.nw, v.qvis, st.qinf, st.minf, v.cpv)
  return converged
end

-- The viscous solution at angle of attack alfa (radians), as OPER's ALFA.
function M.alfa(st, alfa, niter, progress)
  local v = st.v
  local ok, why = inviscid.specal(st, alfa)
  if not ok then return nil, why end
  if abs(st.alfa - (v.awake or 1e9)) > 1.0e-5 then v.lwake = false end
  if abs(st.alfa - (v.avisc or 1e9)) > 1.0e-5 then v.lvconv = false end
  if abs(st.minf - (v.mvisc or 1e9)) > 1.0e-5 then v.lvconv = false end
  v.lalfa = true
  return M.viscal(st, niter or v.itmax, progress)
end

-- The viscous solution at lift coefficient clspec, as OPER's CL.
function M.cl(st, clspec, niter, progress)
  local v = st.v
  st.alfa = 0.0
  local ok, why = inviscid.speccl(st, clspec)
  if not ok then return nil, why end
  if abs(st.alfa - (v.awake or 1e9)) > 1.0e-5 then v.lwake = false end
  if abs(st.alfa - (v.avisc or 1e9)) > 1.0e-5 then v.lvconv = false end
  if abs(st.minf - (v.mvisc or 1e9)) > 1.0e-5 then v.lvconv = false end
  v.lalfa = false
  v.clspec = clspec
  return M.viscal(st, niter or v.itmax, progress)
end

M.cdcalc = cdcalc

return M
