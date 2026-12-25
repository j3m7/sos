-- inviscid.lua: the linear-vorticity panel method, from XFOIL's xpanel.f (PSILIN, GGCALC, QISET,
-- STFIND), xoper.f (SPECAL, SPECCL) and xfoil.f (COMSET, CPCALC, CLCALC, TECALC).
-- Mark Drela, GPL-2.0-or-later.
--
-- A solution state holds the paneled airfoil (panel.pangen's result), the flow (Mach), the
-- factored influence matrix and the alpha = 0 and 90 degree vorticity distributions. Any angle of
-- attack is then a weighted sum of the two: setting up costs one LU factorization, each angle
-- after that only O(n).

local la = require("la")

local sqrt, log, atan, cos, sin, abs = math.sqrt, math.log, math.atan, math.cos, math.sin, math.abs
local PI = math.pi
local QOPI = 1.0 / (4.0 * PI)
local HOPI = 1.0 / (2.0 * PI)
local GAMMA, GAMM1 = 1.4, 0.4

local M = {}

-- A new solution state for the airfoil f. opts.mach: freestream Mach (0); opts.xref, opts.yref:
-- the moment reference point (0.25, 0).
function M.new(f, opts)
  opts = opts or {}
  local n = f.n
  local st = {
    foil = f, n = n, qinf = 1.0, minf = opts.mach or 0.0,
    xref = opts.xref or 0.25, yref = opts.yref or 0.0,
    alfa = 0.0,
    gam = la.vector(n), gam_a = la.vector(n), sig = la.vector(n),
    qinv = la.vector(n), qinv_a = la.vector(n), cpi = la.vector(n),
    dzdg = la.vector(n), dqdg = la.vector(n), dzdm = la.vector(n), dqdm = la.vector(n),
  }
  return st
end

local function sign1(v)                     -- Fortran SIGN(1.0, v)
  if v < 0.0 or (v == 0.0 and 1.0 / v < 0.0) then return -1.0 end
  return 1.0
end

-- XFOIL's ATANC: atan2(y, x), continued from the nearby angle thold across the branch cut.
local function atanc(y, x, thold)
  local tpi = 2.0 * PI
  local thnew = atan(y, x)
  local dthet = thnew - thold
  local q = (dthet + (dthet < 0 and -PI or PI)) / tpi
  q = q < 0 and math.ceil(q) or math.floor(q)   -- Fortran INT truncates toward zero
  return thold + (dthet - tpi * q)
end

-- Streamfunction at (xi, yi), the node io (0 for a point off the airfoil), due to the freestream
-- and the airfoil's vorticity gam (and, with siglin, its sources sig). Fills st.dzdg and st.dqdg
-- (dPsi/dGam and dQ/dGam), and with siglin st.dzdm and st.dqdm (the same for the sources).
-- Returns psi and dpsi/dn along (nxi, nyi). PSILIN without its inverse-design and ground-effect
-- parts.
function M.psilin(st, io, xi, yi, nxi, nyi, siglin)
  local f = st.foil
  local n, x, y, s, apanel = f.n, f.x, f.y, f.s, f.apanel
  local gam, sig = st.gam, st.sig
  local dzdg, dqdg, dzdm, dqdm = st.dzdg, st.dqdg, st.dzdm, st.dqdm
  local seps = (s[n] - s[1]) * 1.0e-5
  local cosa, sina = cos(st.alfa), sin(st.alfa)
  for j = 1, n do dzdg[j] = 0.0; dqdg[j] = 0.0; dzdm[j] = 0.0; dqdm[j] = 0.0 end
  local psi, psi_ni = 0.0, 0.0
  local scs, sds = f.scs, f.sds
  local onbody = io >= 1 and io <= n

  -- the last panel's values, which the TE panel uses
  local x1, x2, yy, g1, g2, t1, t2, apan, x1i, x2i, yyi
  local jo_te, jp_te
  local te = false

  for jo = 1, n do
    local jp, jm, jq = jo + 1, jo - 1, jo + 2
    local skip = false
    if jo == 1 then
      jm = jo
    elseif jo == n - 1 then
      jq = jp
    elseif jo == n then
      jp = 1
      if (x[jo] - x[jp]) ^ 2 + (y[jo] - y[jp]) ^ 2 < seps * seps then break end
    end
    local dso = sqrt((x[jo] - x[jp]) ^ 2 + (y[jo] - y[jp]) ^ 2)
    if dso == 0.0 then skip = true end
    if not skip then
      local dsio = 1.0 / dso
      apan = apanel[jo]
      local rx1, ry1 = xi - x[jo], yi - y[jo]
      local rx2, ry2 = xi - x[jp], yi - y[jp]
      local sx, sy = (x[jp] - x[jo]) * dsio, (y[jp] - y[jo]) * dsio
      x1 = sx * rx1 + sy * ry1
      x2 = sx * rx2 + sy * ry2
      yy = sx * ry1 - sy * rx1
      local rs1 = rx1 * rx1 + ry1 * ry1
      local rs2 = rx2 * rx2 + ry2 * ry2
      local sgn = onbody and 1.0 or sign1(yy)
      if io ~= jo and rs1 > 0.0 then
        g1 = log(rs1)
        t1 = atan(sgn * x1, sgn * yy) + (0.5 - 0.5 * sgn) * PI
      else
        g1, t1 = 0.0, 0.0
      end
      if io ~= jp and rs2 > 0.0 then
        g2 = log(rs2)
        t2 = atan(sgn * x2, sgn * yy) + (0.5 - 0.5 * sgn) * PI
      else
        g2, t2 = 0.0, 0.0
      end
      x1i = sx * nxi + sy * nyi
      x2i = x1i
      yyi = sx * nyi - sy * nxi

      if jo == n then
        jo_te, jp_te, te = jo, jp, true
        break
      end

      if siglin then
        -- source panel: two half-panels with linear source on each
        local x0 = 0.5 * (x1 + x2)
        local rs0 = x0 * x0 + yy * yy
        local g0 = log(rs0)
        local t0 = atan(sgn * x0, sgn * yy) + (0.5 - 0.5 * sgn) * PI

        -- 1-0 half-panel
        -- (sums and differences named once: the same arithmetic in shallower expressions, as
        -- SOS's parser allows 20 nested levels in all)
        local t1a, t0a, t2a = t1 - apan, t0 - apan, t2 - apan
        local x10, x02 = x1 + x0, x0 + x2
        local dxinv = 1.0 / (x1 - x0)
        local psum = x0 * t0a - x1 * t1a + 0.5 * yy * (g1 - g0)
        local pdif = x10 * psum + rs1 * t1a - rs0 * t0a + (x0 - x1) * yy
        pdif = pdif * dxinv
        local psx1 = -t1a
        local psx0 = t0a
        local psyy = 0.5 * (g1 - g0)
        local pdx1 = (x10 * psx1 + psum + 2.0 * x1 * t1a - pdif) * dxinv
        local pdx0 = (x10 * psx0 + psum - 2.0 * x0 * t0a + pdif) * dxinv
        local pdyy = x0 - x1 + yy * (t1 - t0)
        pdyy = (x10 * psyy + 2.0 * pdyy) * dxinv
        local dsm = sqrt((x[jp] - x[jm]) ^ 2 + (y[jp] - y[jm]) ^ 2)
        local dsim = 1.0 / dsm
        local ssum = (sig[jp] - sig[jo]) * dsio + (sig[jp] - sig[jm]) * dsim
        local sdif = (sig[jp] - sig[jo]) * dsio - (sig[jp] - sig[jm]) * dsim
        psi = psi + QOPI * (psum * ssum + pdif * sdif)
        dzdm[jm] = dzdm[jm] + QOPI * (-psum * dsim + pdif * dsim)
        dzdm[jo] = dzdm[jo] + QOPI * (-psum * dsio - pdif * dsio)
        local dsa, dsd = dsio + dsim, dsio - dsim
        dzdm[jp] = dzdm[jp] + QOPI * (psum * dsa + pdif * dsd)
        local psni = psx1 * x1i + psx0 * (x1i + x2i) * 0.5 + psyy * yyi
        local pdni = pdx1 * x1i + pdx0 * (x1i + x2i) * 0.5 + pdyy * yyi
        psi_ni = psi_ni + QOPI * (psni * ssum + pdni * sdif)
        dqdm[jm] = dqdm[jm] + QOPI * (-psni * dsim + pdni * dsim)
        dqdm[jo] = dqdm[jo] + QOPI * (-psni * dsio - pdni * dsio)
        dqdm[jp] = dqdm[jp] + QOPI * (psni * dsa + pdni * dsd)

        -- 0-2 half-panel
        dxinv = 1.0 / (x0 - x2)
        psum = x2 * t2a - x0 * t0a + 0.5 * yy * (g0 - g2)
        pdif = x02 * psum + rs0 * t0a - rs2 * t2a + (x2 - x0) * yy
        pdif = pdif * dxinv
        psx0 = -t0a
        local psx2 = t2a
        psyy = 0.5 * (g0 - g2)
        pdx0 = (x02 * psx0 + psum + 2.0 * x0 * t0a - pdif) * dxinv
        local pdx2 = (x02 * psx2 + psum - 2.0 * x2 * t2a + pdif) * dxinv
        pdyy = x2 - x0 + yy * (t0 - t2)
        pdyy = (x02 * psyy + 2.0 * pdyy) * dxinv
        local dsp = sqrt((x[jq] - x[jo]) ^ 2 + (y[jq] - y[jo]) ^ 2)
        local dsip = 1.0 / dsp
        ssum = (sig[jq] - sig[jo]) * dsip + (sig[jp] - sig[jo]) * dsio
        sdif = (sig[jq] - sig[jo]) * dsip - (sig[jp] - sig[jo]) * dsio
        psi = psi + QOPI * (psum * ssum + pdif * sdif)
        dsa, dsd = dsip + dsio, dsip - dsio
        dzdm[jo] = dzdm[jo] + QOPI * (-psum * dsa - pdif * dsd)
        dzdm[jp] = dzdm[jp] + QOPI * (psum * dsio - pdif * dsio)
        dzdm[jq] = dzdm[jq] + QOPI * (psum * dsip + pdif * dsip)
        psni = psx0 * (x1i + x2i) * 0.5 + psx2 * x2i + psyy * yyi
        pdni = pdx0 * (x1i + x2i) * 0.5 + pdx2 * x2i + pdyy * yyi
        psi_ni = psi_ni + QOPI * (psni * ssum + pdni * sdif)
        dqdm[jo] = dqdm[jo] + QOPI * (-psni * dsa - pdni * dsd)
        dqdm[jp] = dqdm[jp] + QOPI * (psni * dsio - pdni * dsio)
        dqdm[jq] = dqdm[jq] + QOPI * (psni * dsip + pdni * dsip)
      end

      -- vortex panel
      local dxinv = 1.0 / (x1 - x2)
      local psis = 0.5 * x1 * g1 - 0.5 * x2 * g2 + x2 - x1 + yy * (t1 - t2)
      local psid = ((x1 + x2) * psis + 0.5 * (rs2 * g2 - rs1 * g1 + x1 * x1 - x2 * x2)) * dxinv
      local psx1 = 0.5 * g1
      local psx2 = -0.5 * g2
      local psyy = t1 - t2
      local pdx1 = ((x1 + x2) * psx1 + psis - x1 * g1 - psid) * dxinv
      local pdx2 = ((x1 + x2) * psx2 + psis + x2 * g2 + psid) * dxinv
      local pdyy = ((x1 + x2) * psyy - yy * (g1 - g2)) * dxinv
      local gsum = gam[jp] + gam[jo]
      local gdif = gam[jp] - gam[jo]
      psi = psi + QOPI * (psis * gsum + psid * gdif)
      dzdg[jo] = dzdg[jo] + QOPI * (psis - psid)
      dzdg[jp] = dzdg[jp] + QOPI * (psis + psid)
      local psni = psx1 * x1i + psx2 * x2i + psyy * yyi
      local pdni = pdx1 * x1i + pdx2 * x2i + pdyy * yyi
      psi_ni = psi_ni + QOPI * (gsum * psni + gdif * pdni)
      dqdg[jo] = dqdg[jo] + QOPI * (psni - pdni)
      dqdg[jp] = dqdg[jp] + QOPI * (psni + pdni)
    end
  end

  if te then
    -- the TE panel: source and vortex strengths from the TE gamma jump
    local jo, jp = jo_te, jp_te
    local psig = 0.5 * yy * (g1 - g2) + x2 * (t2 - apan) - x1 * (t1 - apan)
    local pgam = 0.5 * x1 * g1 - 0.5 * x2 * g2 + x2 - x1 + yy * (t1 - t2)
    local psigx1 = -(t1 - apan)
    local psigx2 = t2 - apan
    local psigyy = 0.5 * (g1 - g2)
    local pgamx1 = 0.5 * g1
    local pgamx2 = -0.5 * g2
    local pgamyy = t1 - t2
    local psigni = psigx1 * x1i + psigx2 * x2i + psigyy * yyi
    local pgamni = pgamx1 * x1i + pgamx2 * x2i + pgamyy * yyi
    local sigte = 0.5 * scs * (gam[jp] - gam[jo])
    local gamte = -0.5 * sds * (gam[jp] - gam[jo])
    psi = psi + HOPI * (psig * sigte + pgam * gamte)
    dzdg[jo] = dzdg[jo] - HOPI * psig * scs * 0.5
    dzdg[jp] = dzdg[jp] + HOPI * psig * scs * 0.5
    dzdg[jo] = dzdg[jo] + HOPI * pgam * sds * 0.5
    dzdg[jp] = dzdg[jp] - HOPI * pgam * sds * 0.5
    psi_ni = psi_ni + HOPI * (psigni * sigte + pgamni * gamte)
    dqdg[jo] = dqdg[jo] - HOPI * (psigni * 0.5 * scs - pgamni * 0.5 * sds)
    dqdg[jp] = dqdg[jp] + HOPI * (psigni * 0.5 * scs - pgamni * 0.5 * sds)
  end

  -- freestream
  local qinf = st.qinf
  psi = psi + qinf * (cosa * yi - sina * xi)
  psi_ni = psi_ni + qinf * (cosa * nyi - sina * nxi)
  return psi, psi_ni
end

-- Sets up and factors the influence matrix and solves for the alpha = 0 and 90 degree vorticity
-- distributions (GGCALC). With bij, also fills the source influence matrix bij (n+1 by n), which
-- the viscous solution needs.
function M.ggcalc(st, bij)
  local f = st.foil
  local n, x, y, nx, ny = f.n, f.x, f.y, f.nx, f.ny
  local bwt = 0.1
  local gam = st.gam
  for i = 1, n do gam[i] = 0.0 end
  local aij = st.aij or la.big("aij", n + 1, n + 1)
  local gamu1, gamu2 = la.vector(n + 1), la.vector(n + 1)
  local siglin = bij ~= nil
  local qinf = st.qinf

  for i = 1, n do
    M.psilin(st, i, x[i], y[i], nx[i], ny[i], siglin)
    local row, dzdg = aij[i], st.dzdg
    for j = 1, n do row[j] = dzdg[j] end
    row[n + 1] = -1.0
    if bij then
      local brow, dzdm = bij[i], st.dzdm
      for j = 1, n do brow[j] = -dzdm[j] end
    end
    gamu1[i] = -qinf * y[i]
    gamu2[i] = qinf * x[i]
  end

  -- Kutta condition: gam(1) + gam(n) = 0
  local kr = aij[n + 1]
  for j = 1, n + 1 do kr[j] = 0.0 end
  kr[1], kr[n] = 1.0, 1.0
  gamu1[n + 1], gamu2[n + 1] = 0.0, 0.0
  if bij then
    local brow = bij[n + 1]
    for j = 1, n do brow[j] = 0.0 end
  end

  if f.sharp then
    -- zero internal velocity in the TE corner, along the bisector just ahead of the TE
    local ag1 = atan(-f.yp[1], -f.xp[1])
    local ag2 = atanc(f.yp[n], f.xp[n], ag1)
    local abis = 0.5 * (ag1 + ag2)
    local cbis, sbis = cos(abis), sin(abis)
    local ds1 = sqrt((x[1] - x[2]) ^ 2 + (y[1] - y[2]) ^ 2)
    local ds2 = sqrt((x[n] - x[n - 1]) ^ 2 + (y[n] - y[n - 1]) ^ 2)
    local dsmin = math.min(ds1, ds2)
    local xbis = f.xte - bwt * dsmin * cbis
    local ybis = f.yte - bwt * dsmin * sbis
    M.psilin(st, 0, xbis, ybis, -sbis, cbis, siglin)
    local row, dqdg = aij[n], st.dqdg
    for j = 1, n do row[j] = dqdg[j] end
    row[n + 1] = 0.0
    if bij then
      local brow, dqdm = bij[n], st.dqdm
      for j = 1, n do brow[j] = -dqdm[j] end
    end
    gamu1[n] = -cbis
    gamu2[n] = -sbis
  end

  local indx, why = la.ludcmp(aij, n + 1, st.aijpiv)
  if not indx then return nil, why end
  st.aij, st.aijpiv = aij, indx
  la.baksub(aij, n + 1, indx, gamu1)
  la.baksub(aij, n + 1, indx, gamu2)
  st.gamu1, st.gamu2 = gamu1, gamu2
  return true
end

-- Karman-Tsien parameter and sonic Cp and speed for the freestream Mach (COMSET).
function M.comset(st)
  local minf = st.minf
  local beta = sqrt(1.0 - minf * minf)
  st.tklam = minf * minf / (1.0 + beta) ^ 2
  st.tkl_msq = 1.0 / (1.0 + beta) ^ 2 - 2.0 * st.tklam / (1.0 + beta) * (-0.5 / beta)
  if minf == 0.0 then
    st.cpstar, st.qstar = -999.0, 999.0
  else
    st.cpstar = 2.0 / (GAMMA * minf * minf)
              * (((1.0 + 0.5 * GAMM1 * minf * minf) / (1.0 + 0.5 * GAMM1)) ^ (GAMMA / GAMM1) - 1.0)
    st.qstar = st.qinf / minf * sqrt((1.0 + 0.5 * GAMM1 * minf * minf) / (1.0 + 0.5 * GAMM1))
  end
end

-- Compressible Cp from the speeds q[1..n] into cp (CPCALC). Returns false when the
-- Karman-Tsien correction breaks down (local speed too large).
function M.cpcalc(n, q, qinf, minf, cp)
  local beta = sqrt(1.0 - minf * minf)
  local bfac = 0.5 * minf * minf / (1.0 + beta)
  local ok = true
  for i = 1, n do
    local cpinc = 1.0 - (q[i] / qinf) ^ 2
    local den = beta + bfac * cpinc
    cp[i] = cpinc / den
    if den <= 0.0 then ok = false end
  end
  return ok
end

-- CL, CM, CDp by integrating the surface pressures, and dCL/dalpha (CLCALC).
function M.clcalc(st)
  local f = st.foil
  local n, x, y = f.n, f.x, f.y
  local gam, gam_a = st.gam, st.gam_a
  local alfa, minf, qinf, xref, yref = st.alfa, st.minf, st.qinf, st.xref, st.yref
  local sa, ca = sin(alfa), cos(alfa)
  local beta = sqrt(1.0 - minf * minf)
  local beta_msq = -0.5 / beta
  local bfac = 0.5 * minf * minf / (1.0 + beta)
  local bfac_msq = 0.5 / (1.0 + beta) - bfac / (1.0 + beta) * beta_msq
  local cl, cm, cdp, cl_alf, cl_msq = 0.0, 0.0, 0.0, 0.0, 0.0

  local cginc = 1.0 - (gam[1] / qinf) ^ 2
  local cpg1 = cginc / (beta + bfac * cginc)
  local cpg1_msq = -cpg1 / (beta + bfac * cginc) * (beta_msq + bfac_msq * cginc)
  local cpi_gam = -2.0 * gam[1] / (qinf * qinf)
  local cpc_cpi = (1.0 - bfac * cpg1) / (beta + bfac * cginc)
  local cpg1_alf = cpc_cpi * cpi_gam * gam_a[1]

  for i = 1, n do
    local ip = i == n and 1 or i + 1
    cginc = 1.0 - (gam[ip] / qinf) ^ 2
    local cpg2 = cginc / (beta + bfac * cginc)
    local cpg2_msq = -cpg2 / (beta + bfac * cginc) * (beta_msq + bfac_msq * cginc)
    cpi_gam = -2.0 * gam[ip] / (qinf * qinf)
    cpc_cpi = (1.0 - bfac * cpg2) / (beta + bfac * cginc)
    local cpg2_alf = cpc_cpi * cpi_gam * gam_a[ip]

    local dxp, dyp = x[ip] - x[i], y[ip] - y[i]
    local dx = dxp * ca + dyp * sa
    local dy = dyp * ca - dxp * sa
    local dg = cpg2 - cpg1
    local mx, my = 0.5 * (x[ip] + x[i]) - xref, 0.5 * (y[ip] + y[i]) - yref
    local ax = mx * ca + my * sa
    local ay = my * ca - mx * sa
    local ag = 0.5 * (cpg2 + cpg1)
    local dx_alf = -dxp * sa + dyp * ca
    local ag_alf = 0.5 * (cpg2_alf + cpg1_alf)
    local ag_msq = 0.5 * (cpg2_msq + cpg1_msq)

    cl = cl + dx * ag
    cdp = cdp - dy * ag
    cm = cm - dx * (ag * ax + dg * dx / 12.0) - dy * (ag * ay + dg * dy / 12.0)
    cl_alf = cl_alf + dx * ag_alf + ag * dx_alf
    cl_msq = cl_msq + dx * ag_msq

    cpg1, cpg1_alf, cpg1_msq = cpg2, cpg2_alf, cpg2_msq
  end
  st.cl, st.cm, st.cdp, st.cl_alf, st.cl_msq = cl, cm, cdp, cl_alf, cl_msq
end

-- The surface vorticity at the current alpha, from the two base solutions.
local function superpose(st)
  local cosa, sina = cos(st.alfa), sin(st.alfa)
  local g1, g2, gam, gam_a = st.gamu1, st.gamu2, st.gam, st.gam_a
  for i = 1, st.n do
    gam[i] = cosa * g1[i] + sina * g2[i]
    gam_a[i] = -sina * g1[i] + cosa * g2[i]
  end
  st.psio = cosa * g1[st.n + 1] + sina * g2[st.n + 1]
end

-- TE panel strengths for the current gamma (TECALC's part that depends on the solution).
local function tecalc(st)
  local f, gam, gam_a, n = st.foil, st.gam, st.gam_a, st.n
  st.sigte = 0.5 * (gam[1] - gam[n]) * f.scs
  st.gamte = -0.5 * (gam[1] - gam[n]) * f.sds
  st.sigte_a = 0.5 * (gam_a[1] - gam_a[n]) * f.scs
  st.gamte_a = -0.5 * (gam_a[1] - gam_a[n]) * f.sds
end

-- Inviscid surface speeds for the current alpha (QISET).
local function qiset(st)
  local cosa, sina = cos(st.alfa), sin(st.alfa)
  local g1, g2, q, q_a = st.gamu1, st.gamu2, st.qinv, st.qinv_a
  for i = 1, st.n do
    q[i] = cosa * g1[i] + sina * g2[i]
    q_a[i] = -sina * g1[i] + cosa * g2[i]
  end
end

local function ensure(st)
  if not st.gamu1 then
    local ok, why = M.ggcalc(st)
    if not ok then return nil, why end
  end
  return true
end

-- The solution at angle of attack alfa (radians), fixed Mach (SPECAL). Sets st.cl, st.cm,
-- st.cdp and st.cpi; returns true, or nil and why.
function M.specal(st, alfa)
  local ok, why = ensure(st)
  if not ok then return nil, why end
  st.alfa = alfa
  superpose(st)
  tecalc(st)
  qiset(st)
  M.comset(st)
  M.clcalc(st)
  st.cp_ok = M.cpcalc(st.n, st.qinv, st.qinf, st.minf, st.cpi)
  return true
end

-- The solution at the inviscid lift coefficient clspec, fixed Mach (SPECCL): Newton on alpha
-- from the current one.
function M.speccl(st, clspec)
  local ok, why = ensure(st)
  if not ok then return nil, why end
  M.comset(st)
  superpose(st)
  M.clcalc(st)
  local converged = false
  for _ = 1, 20 do
    local dalfa = (clspec - st.cl) / st.cl_alf
    st.alfa = st.alfa + dalfa
    superpose(st)
    M.clcalc(st)
    if abs(dalfa) <= 1.0e-6 then converged = true break end
  end
  tecalc(st)
  qiset(st)
  st.cp_ok = M.cpcalc(st.n, st.qinv, st.qinf, st.minf, st.cpi)
  if not converged then return nil, "CL convergence failed" end
  return true
end

-- Stagnation point: the panel ist where gamma changes sign, and its arc length sst (STFIND).
function M.stfind(st)
  local gam, s, n = st.gam, st.foil.s, st.n
  local i
  for k = 1, n - 1 do
    if gam[k] >= 0.0 and gam[k + 1] < 0.0 then i = k break end
  end
  local warn
  if not i then i = n // 2; warn = "stagnation point not found" end
  local dgam = gam[i + 1] - gam[i]
  local ds = s[i + 1] - s[i]
  local sst
  if gam[i] < -gam[i + 1] then
    sst = s[i] - ds * (gam[i] / dgam)
  else
    sst = s[i + 1] - ds * (gam[i + 1] / dgam)
  end
  if sst <= s[i] then sst = s[i] + 1.0e-7 end
  if sst >= s[i + 1] then sst = s[i + 1] - 1.0e-7 end
  st.ist, st.sst = i, sst
  st.sst_go = (sst - s[i + 1]) / dgam
  st.sst_gp = (s[i] - sst) / dgam
  return i, sst, warn
end

return M
