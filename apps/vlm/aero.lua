-- aero.lua: forces and moments from the vortex lattice, near field and in the Trefftz plane,
-- with their derivatives. From AVL 3.52 (Mark Drela and Harold Youngren,
-- GPL-2.0-or-later): aero.f (AERO, SFFORC, VINFAB), atpforc.f (TPFORC, PGMAT) and cdcl.f.
--
-- Derivatives are kept for q = 1..nq: the six freestream and rotation components (AVL's _U),
-- then the control deflections (_D), then the design variables (_G). The hinge moments have no
-- derivatives (AVL sums them, and prints them nowhere). The loads of trailing legs (LTRFORCE, off
-- by default in AVL) are not computed.

local M = {}

local sqrt, sin, cos = math.sqrt, math.sin, math.cos
local PI = 4.0 * math.atan(1.0)

-- Freestream direction and its alpha and beta derivatives (VINFAB).
function M.vinfab(s)
  local sina, cosa = sin(s.alfa), cos(s.alfa)
  local sinb, cosb = sin(s.beta), cos(s.beta)
  s.vinf = { cosa * cosb, -sinb, sina * cosb }
  s.vinf_a = { -sina * cosb, 0.0, cosa * cosb }
  s.vinf_b = { -cosa * sinb, -cosb, -sina * sinb }
end

-- Profile drag of a strip from its CD(CL) polar points (CDCL): cd and dcd/dcl.
local function cdcl(p, cl)
  local clinc, cdinc = 0.2, 0.0500
  local clmin, cdmin, cl0, cd0, clmax, cdmax = p[1], p[2], p[3], p[4], p[5], p[6]
  if clmax <= cl0 or cl0 <= clmin then
    return 0.0, 0.0, "* CDCL: input CL data out of order"
  end
  local dmin, dmax = clmin - cl0, clmax - cl0
  local cdx1 = 2.0 * (cdmin - cd0) * (clmin - cl0) / (dmin * dmin)
  local cdx2 = 2.0 * (cdmax - cd0) * (clmax - cl0) / (dmax * dmax)
  local clfac = 1.0 / clinc
  local k = cdinc * (clfac * clfac)
  local cd, cd_cl
  if cl < clmin then
    local d = cl - clmin
    cd = cdmin + k * (d * d) + cdx1 * (1.0 - (cl - cl0) / (clmin - cl0))
    cd_cl = k * (cl - clmin) * 2.0 - cdx1 / (clmin - cl0)
  elseif cl < cl0 then
    local d = cl - cl0
    cd = cd0 + (cdmin - cd0) * (d * d) / (dmin * dmin)
    cd_cl = (cdmin - cd0) * (cl - cl0) * 2.0 / (dmin * dmin)
  elseif cl < clmax then
    local d = cl - cl0
    cd = cd0 + (cdmax - cd0) * (d * d) / (dmax * dmax)
    cd_cl = (cdmax - cd0) * (cl - cl0) * 2.0 / (dmax * dmax)
  else
    local d = cl - clmax
    cd = cdmax + k * (d * d) - cdx2 * (1.0 - (cl - cl0) / (clmax - cl0))
    cd_cl = k * (cl - clmax) * 2.0 + cdx2 / (clmax - cl0)
  end
  return cd, cd_cl
end
M.cdcl = cdcl

local function zeros(n)
  local t = {}
  for i = 1, n do t[i] = 0.0 end
  return t
end

-- The strip's lift direction and its freestream derivatives (SFFORC's first part).
local function lift_axes(vinf, spy, spz)
  local ux = vinf[2] * spz - vinf[3] * spy
  local uy = vinf[3] * 0.0 - vinf[1] * spz
  local uz = vinf[1] * spy - vinf[2] * 0.0
  local ulmag = sqrt(ux * ux + uy * uy + uz * uz)
  local ul = { 0.0, 0.0, 1.0 }
  local ul_u = { zeros(6), zeros(6), zeros(6) }
  if ulmag == 0.0 then return ul, ul_u end
  local spn = { 0.0, spy, spz }
  local ic, jc = { 2, 3, 1 }, { 3, 1, 2 }
  for k = 1, 3 do
    local a, b = ic[k], jc[k]
    ul[k] = vinf[a] * spn[b] - vinf[b] * spn[a]
    for n = 1, 6 do
      local da = (a == n) and 1.0 or 0.0
      local db = (b == n) and 1.0 or 0.0
      ul_u[k][n] = da * spn[b] - db * spn[a]
    end
  end
  ulmag = sqrt(ul[1] * ul[1] + ul[2] * ul[2] + ul[3] * ul[3])
  local ulmag_u = {}
  for n = 1, 6 do
    ulmag_u[n] = (ul[1] * ul_u[1][n] + ul[2] * ul_u[2][n] + ul[3] * ul_u[3][n]) / ulmag
  end
  for k = 1, 3 do
    ul[k] = ul[k] / ulmag
    for n = 1, 6 do ul_u[k][n] = (ul_u[k][n] - ul[k] * ulmag_u[n]) / ulmag end
  end
  return ul, ul_u
end

-- Velocity derivative q at vortex i: the freestream and rotation part (q <= 6) plus the induced
-- part.
local function veff_q(g, q, i, rx, ry, rz)
  local nc = g.ncontrol
  local vv
  if q <= 6 then
    vv = g.vv_u[q]
  elseif q <= 6 + nc then
    vv = g.vv_d[q - 6]
  else
    vv = g.vv_g[q - 6 - nc]
  end
  local x, y, z = vv[1][i], vv[2][i], vv[3][i]
  if q <= 3 then
    if q == 1 then x = 1.0 + x elseif q == 2 then y = 1.0 + y else z = 1.0 + z end
  elseif q <= 6 then
    local wx, wy, wz = 0.0, 0.0, 0.0
    if q == 4 then wx = 1.0 elseif q == 5 then wy = 1.0 else wz = 1.0 end
    x = (ry * wz - rz * wy) + x
    y = (rz * wx - rx * wz) + y
    z = (rx * wy - ry * wx) + z
  end
  return x, y, z
end

local function gam_q(g, q)
  local nc = g.ncontrol
  if q <= 6 then return g.gam_u[q] end
  if q <= 6 + nc then return g.gam_d[q - 6] end
  return g.gam_g[q - 6 - nc]
end

-- Vortex i's moment about each control's hinge line, added to r.chinge (SFFORC's hinge moments):
-- (fgx, fgy, fgz) the vortex's force, j its strip. A vortex a control doesn't move adds nothing.
local function hinge_moments(g, r, i, j, fgx, fgy, fgz)
  local st, dcontrol, ch = g.strip, g.vor.dcontrol, r.chinge
  local x, y, z = g.vor.rvx[i], g.vor.rvy[i], g.vor.rvz[i]
  for l = 1, g.ncontrol do
    local dc = dcontrol[l][i]
    if dc and dc ~= 0.0 then       -- nil: the control was declared on a later surface
      local rx, ry, rz = x - st.phx[l][j], y - st.phy[l][j], z - st.phz[l][j]
      local dfac = dc / (g.sref * g.cref)
      local mx, my, mz = ry * fgz - rz * fgy, rz * fgx - rx * fgz, rx * fgy - ry * fgx
      ch[l] = ch[l] + (mx * st.vhx[l][j] + my * st.vhy[l][j] + mz * st.vhz[l][j]) * dfac
    end
  end
end

-- Forces of the vortices of strip j about its quarter chord: cf (3), cm (3), cnc and the same
-- for each q in d (SFFORC's vortex loop).
local function strip_vortices(g, s, r, j, rc4, d)
  local st, v = g.strip, g.vor
  local i1, nvc = st.ijfrst[j], st.nvstrp[j]
  local cr = st.chord[j]
  local sr = st.chord[j] * st.wstrip[j]
  local vinf, wrot, ref = s.vinf, s.wrot, s.xyzref
  local nq = d.nq
  local ensy, ensz = st.ensy[j], st.ensz[j]
  local cfx, cfy, cfz, cmx, cmy, cmz, cnc = 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0
  local gq = {}
  for q = 1, nq do gq[q] = gam_q(g, q) end
  for i = i1, i1 + nvc - 1 do
    local rx, ry, rz = v.rvx[i] - rc4[1], v.rvy[i] - rc4[2], v.rvz[i] - rc4[3]
    local ox, oy, oz = v.rvx[i] - ref[1], v.rvy[i] - ref[2], v.rvz[i] - ref[3]
    local vrx = oy * wrot[3] - oz * wrot[2]
    local vry = oz * wrot[1] - ox * wrot[3]
    local vrz = ox * wrot[2] - oy * wrot[1]
    local vex = vinf[1] + vrx + g.vv[1][i]
    local vey = vinf[2] + vry + g.vv[2][i]
    local vez = vinf[3] + vrz + g.vv[3][i]
    local gx, gy, gz = v.rv2x[i] - v.rv1x[i], v.rv2y[i] - v.rv1y[i], v.rv2z[i] - v.rv1z[i]
    local fx = vey * gz - vez * gy
    local fy = vez * gx - vex * gz
    local fz = vex * gy - vey * gx
    local gam = g.gam[i]
    local fgx, fgy, fgz = 2.0 * gam * fx, 2.0 * gam * fy, 2.0 * gam * fz
    r.dcp[i] = (v.envx[i] * fgx + v.envy[i] * fgy + v.envz[i] * fgz) / (v.dxv[i] * st.wstrip[j])
    hinge_moments(g, r, i, j, fgx, fgy, fgz)
    local dcfx, dcfy, dcfz = fgx / sr, fgy / sr, fgz / sr
    cfx, cfy, cfz = cfx + dcfx, cfy + dcfy, cfz + dcfz
    cmx = cmx + (dcfz * ry - dcfy * rz) / cr
    cmy = cmy + (dcfx * rz - dcfz * rx) / cr
    cmz = cmz + (dcfy * rx - dcfx * ry) / cr
    cnc = cnc + cr * (ensy * dcfy + ensz * dcfz)
    for q = 1, nq do
      local ux, uy, uz = veff_q(g, q, i, ox, oy, oz)
      local fux = uy * gz - uz * gy
      local fuy = uz * gx - ux * gz
      local fuz = ux * gy - uy * gx
      local gu = gq[q][i]
      local dx = (2.0 * gu * fx + 2.0 * gam * fux) / sr
      local dy = (2.0 * gu * fy + 2.0 * gam * fuy) / sr
      local dz = (2.0 * gu * fz + 2.0 * gam * fuz) / sr
      d.cfx[q] = d.cfx[q] + dx
      d.cfy[q] = d.cfy[q] + dy
      d.cfz[q] = d.cfz[q] + dz
      d.cmx[q] = d.cmx[q] + (dz * ry - dy * rz) / cr
      d.cmy[q] = d.cmy[q] + (dx * rz - dz * rx) / cr
      d.cmz[q] = d.cmz[q] + (dy * rx - dx * ry) / cr
      d.cnc[q] = d.cnc[q] + cr * (ensy * dy + ensz * dz)
    end
  end
  return cfx, cfy, cfz, cmx, cmy, cmz, cnc
end

-- The strip's profile drag force from its CD(CL) polar (SFFORC's viscous part): the force
-- added, and its q derivatives added into d.
local function strip_viscous(g, s, j, rc4, cfx, cfy, cfz, ul, ul_u, d)
  local st = g.strip
  local ref, wrot, vinf = s.xyzref, s.wrot, s.vinf
  local ox, oy, oz = rc4[1] - ref[1], rc4[2] - ref[2], rc4[3] - ref[3]
  local vex = vinf[1] + (oy * wrot[3] - oz * wrot[2])
  local vey = vinf[2] + (oz * wrot[1] - ox * wrot[3])
  local vez = vinf[3] + (ox * wrot[2] - oy * wrot[1])
  local vmag = sqrt(vex * vex + vey * vey + vez * vez)
  local clv = ul[1] * cfx + ul[2] * cfy + ul[3] * cfz
  local cdv, cdv_clv, msg
  local sp = g.spolar and g.spolar[j]
  if sp then                          -- foil's polars (polars.lua), off their ends recorded
    local past
    cdv, cdv_clv, past = g.spolar_cd(sp, clv)
    g.stallby[j] = past
  else
    cdv, cdv_clv, msg = cdcl(st.clcd[j], clv)
  end
  if msg then g.warnings[#g.warnings + 1] = msg end
  local fx, fy, fz = vex * vmag * cdv, vey * vmag * cdv, vez * vmag * cdv
  local cr = st.chord[j]
  local ensy, ensz = st.ensy[j], st.ensz[j]
  for q = 1, d.nq do
    local u1, u2, u3 = 0.0, 0.0, 0.0
    if q <= 6 then u1, u2, u3 = ul_u[1][q], ul_u[2][q], ul_u[3][q] end
    local clv_q = ul[1] * d.cfx[q] + u1 * cfx + ul[2] * d.cfy[q] + u2 * cfy
      + ul[3] * d.cfz[q] + u3 * cfz
    local dx, dy, dz
    if q <= 6 then
      local wx, wy, wz = 0.0, 0.0, 0.0
      local ex, ey, ez
      if q <= 3 then
        ex, ey, ez = q == 1 and 1.0 or 0.0, q == 2 and 1.0 or 0.0, q == 3 and 1.0 or 0.0
      else
        if q == 4 then wx = 1.0 elseif q == 5 then wy = 1.0 else wz = 1.0 end
        ex, ey, ez = oy * wz - oz * wy, oz * wx - ox * wz, ox * wy - oy * wx
      end
      local vmag_q = (vex * ex + vey * ey + vez * ez) / vmag
      dx = (ex * vmag + vex * vmag_q) * cdv + vex * vmag * cdv_clv * clv_q
      dy = (ey * vmag + vey * vmag_q) * cdv + vey * vmag * cdv_clv * clv_q
      dz = (ez * vmag + vez * vmag_q) * cdv + vez * vmag * cdv_clv * clv_q
    else
      dx = vex * vmag * cdv_clv * clv_q
      dy = vey * vmag * cdv_clv * clv_q
      dz = vez * vmag * cdv_clv * clv_q
    end
    d.cfx[q] = d.cfx[q] + dx
    d.cfy[q] = d.cfy[q] + dy
    d.cfz[q] = d.cfz[q] + dz
    d.cnc[q] = d.cnc[q] + cr * (ensy * dy + ensz * dz)
  end
  return fx, fy, fz, vinf[1] * fx + vinf[2] * fy + vinf[3] * fz
end

-- Surface accumulators, zeroed.
local function surface_sums(nq)
  return {
    cd = 0.0, cy = 0.0, cl = 0.0, cf = { 0.0, 0.0, 0.0 }, cm = { 0.0, 0.0, 0.0 }, cdv = 0.0,
    cd_a = 0.0, cy_a = 0.0, cl_a = 0.0,
    cd_q = zeros(nq), cy_q = zeros(nq), cl_q = zeros(nq),
    cf_q = { zeros(nq), zeros(nq), zeros(nq) }, cm_q = { zeros(nq), zeros(nq), zeros(nq) },
    cf_l = { 0.0, 0.0, 0.0 }, cm_l = { 0.0, 0.0, 0.0 }, enave = { 0.0, 0.0, 0.0 },
  }
end

-- Strip j's outputs (SFFORC after the force sums): its coefficients in r, and its share of
-- surface sums su.
local function strip_outputs(g, s, r, j, rc4, f, ul, d, su, surf)
  local st = g.strip
  local cfx, cfy, cfz, cmx, cmy, cmz = f[1], f[2], f[3], f[4], f[5], f[6]
  local cr = st.chord[j]
  local sr = st.chord[j] * st.wstrip[j]
  local sina, cosa = sin(s.alfa), cos(s.alfa)
  local sref, cref, bref = g.sref, g.cref, g.bref
  local cdstrp = cfx * cosa + cfz * sina
  local clstrp = -cfx * sina + cfz * cosa
  local ox, oy, oz = rc4[1] - s.xyzref[1], rc4[2] - s.xyzref[2], rc4[3] - s.xyzref[3]
  local cmst1 = cmx + (cfz * oy - cfy * oz) / cr
  local cmst2 = cmy + (cfx * oz - cfz * ox) / cr
  local cmst3 = cmz + (cfy * ox - cfx * oy) / cr
  r.cdstrp[j], r.cystrp[j], r.clstrp[j] = cdstrp, cfy, clstrp
  r.cl_lstrp[j] = ul[1] * cfx + ul[2] * cfy + ul[3] * cfz
  r.cd_lstrp[j] = s.vinf[1] * cfx + s.vinf[2] * cfy + s.vinf[3] * cfz
  r.cmc4_lstrp[j] = st.ensz[j] * cmy - st.ensy[j] * cmz
  local caxl0 = cfx
  local cnrm0 = st.ensy[j] * cfy + st.ensz[j] * cfz
  local sinai, cosai = sin(st.ainc[j]), cos(st.ainc[j])
  r.ca_lstrp[j] = caxl0 * cosai - cnrm0 * sinai
  r.cn_lstrp[j] = cnrm0 * cosai + caxl0 * sinai
  -- velocity at the spanwise reference axis, for cl normal to the axis
  local qx, qy, qz = st.xsref[j] - s.xyzref[1], st.ysref[j] - s.xyzref[2], st.zsref[j] - s.xyzref[3]
  local w = s.wrot
  local vex = s.vinf[1] + (qy * w[3] - qz * w[2])
  local vey = s.vinf[2] + (qz * w[1] - qx * w[3])
  local vez = s.vinf[3] + (qx * w[2] - qy * w[1])
  local vsq = vex * vex + vey * vey + vez * vez
  local vsqi = vsq == 0.0 and 1.0 or 1.0 / vsq
  local vspan = vex * st.essx[j] + vey * st.essy[j] + vez * st.essz[j]
  local px, py, pz = vex - st.essx[j] * vspan, vey - st.essy[j] * vspan, vez - st.essz[j] * vspan
  local vpsq = px * px + py * py + pz * pz
  local vpsqi = vpsq == 0.0 and 1.0 or 1.0 / vpsq
  r.clt_lstrp[j] = r.cl_lstrp[j] * vpsqi
  r.cla_lstrp[j] = r.cl_lstrp[j] * vsqi
  local lx, ly, lz = rc4[1] - st.rlex[j], rc4[2] - st.rley[j], rc4[3] - st.rlez[j]
  local delx, dely, delz = st.rle2x[j] - st.rle1x[j], st.rle2y[j] - st.rle1y[j], st.rle2z[j] - st.rle1z[j]
  if g.surf[st.lssurf[j]].imags < 0 then delx, dely, delz = -delx, -dely, -delz end
  local dmag = sqrt(delx * delx + dely * dely + delz * delz)
  r.cmle_lstrp[j] = 0.0
  if dmag ~= 0.0 then
    r.cmle_lstrp[j] = delx / dmag * (cmx + (cfz * ly - cfy * lz) / cr)
      + dely / dmag * (cmy + (cfx * lz - cfz * lx) / cr)
      + delz / dmag * (cmz + (cfy * lx - cfx * ly) / cr)
  end
  -- the surface's sums (SFFORC's second loop, in the same order)
  su.enave[2] = su.enave[2] + sr * st.ensy[j]
  su.enave[3] = su.enave[3] + sr * st.ensz[j]
  su.cd = su.cd + cdstrp * sr / sref
  su.cy = su.cy + cfy * sr / sref
  su.cl = su.cl + clstrp * sr / sref
  su.cf[1] = su.cf[1] + cfx * sr / sref
  su.cf[2] = su.cf[2] + cfy * sr / sref
  su.cf[3] = su.cf[3] + cfz * sr / sref
  su.cm[1] = su.cm[1] + cmst1 * (sr / sref) * (cr / bref)
  su.cm[2] = su.cm[2] + cmst2 * (sr / sref) * (cr / cref)
  su.cm[3] = su.cm[3] + cmst3 * (sr / sref) * (cr / bref)
  su.cdv = su.cdv + r.cdv_lstrp[j] * (sr / sref)
  su.cd_a = su.cd_a + (-cfx * sina + cfz * cosa) * sr / sref
  su.cy_a = su.cy_a + 0.0 * sr / sref
  su.cl_a = su.cl_a + (-cfx * cosa - cfz * sina) * sr / sref
  for q = 1, d.nq do
    local qx_, qy_, qz_ = d.cfx[q], d.cfy[q], d.cfz[q]
    su.cd_q[q] = su.cd_q[q] + (qx_ * cosa + qz_ * sina) * sr / sref
    su.cy_q[q] = su.cy_q[q] + qy_ * sr / sref
    su.cl_q[q] = su.cl_q[q] + (-qx_ * sina + qz_ * cosa) * sr / sref
    su.cf_q[1][q] = su.cf_q[1][q] + qx_ * sr / sref
    su.cf_q[2][q] = su.cf_q[2][q] + qy_ * sr / sref
    su.cf_q[3][q] = su.cf_q[3][q] + qz_ * sr / sref
    local m1 = d.cmx[q] + (qz_ * oy - qy_ * oz) / cr
    local m2 = d.cmy[q] + (qx_ * oz - qz_ * ox) / cr
    local m3 = d.cmz[q] + (qy_ * ox - qx_ * oy) / cr
    su.cm_q[1][q] = su.cm_q[1][q] + m1 * (sr / sref) * (cr / bref)
    su.cm_q[2][q] = su.cm_q[2][q] + m2 * (sr / sref) * (cr / cref)
    su.cm_q[3][q] = su.cm_q[3][q] + m3 * (sr / sref) * (cr / bref)
  end
  -- forces about the surface's root leading edge, referred to its area and mean chord
  local j1 = surf.jfrst
  local ax, ay, az
  if surf.imags >= 0 then
    ax, ay, az = rc4[1] - st.rle1x[j1], rc4[2] - st.rle1y[j1], rc4[3] - st.rle1z[j1]
  else
    ax, ay, az = rc4[1] - st.rle2x[j1], rc4[2] - st.rle2y[j1], rc4[3] - st.rle2z[j1]
  end
  local cfl = { cfx, cfy, cfz }
  local cml = { cmx, cmy, cmz }
  local rr = { ax, ay, az }
  local ic, jc = { 2, 3, 1 }, { 3, 1, 2 }
  for k = 1, 3 do
    local a, b = ic[k], jc[k]
    su.cf_l[k] = su.cf_l[k] + cfl[k] * sr / surf.ssurf
    local dcm = sr / surf.ssurf * cr / surf.cavesurf * (cml[k] + cfl[b] * rr[a] - cfl[a] * rr[b]) / cr
    su.cm_l[k] = su.cm_l[k] + dcm
  end
end

-- Surface forces and moments, and their sums into the totals (SFFORC).
local function sfforc(g, s, r)
  local st = g.strip
  local nq = 6 + g.ncontrol + g.ndesign
  r.dcp, r.chinge = {}, zeros(g.ncontrol)
  for _, k in ipairs({ "cdstrp", "cystrp", "clstrp", "cl_lstrp", "cd_lstrp", "cdv_lstrp",
    "cmc4_lstrp", "ca_lstrp", "cn_lstrp", "clt_lstrp", "cla_lstrp", "cmle_lstrp", "cnc" }) do
    r[k] = {}
  end
  r.surf = {}
  for is, surf in ipairs(g.surf) do
    local su = surface_sums(nq)
    for j = surf.jfrst, surf.jfrst + surf.nj - 1 do
      local cr = st.chord[j]
      local rc4 = { st.rlex[j] + 0.25 * cr, st.rley[j], st.rlez[j] }
      local ul, ul_u = lift_axes(s.vinf, st.ensz[j], -st.ensy[j])
      local d = { nq = nq, cfx = zeros(nq), cfy = zeros(nq), cfz = zeros(nq), cmx = zeros(nq),
        cmy = zeros(nq), cmz = zeros(nq), cnc = zeros(nq) }
      local cfx, cfy, cfz, cmx, cmy, cmz, cnc = strip_vortices(g, s, r, j, rc4, d)
      r.cdv_lstrp[j] = 0.0
      if g.lvisc and st.lviscstrp[j] then
        local fx, fy, fz, cdvs = strip_viscous(g, s, j, rc4, cfx, cfy, cfz, ul, ul_u, d)
        cfx, cfy, cfz = cfx + fx, cfy + fy, cfz + fz
        r.cdv_lstrp[j] = cdvs
      end
      r.cnc[j] = cnc
      strip_outputs(g, s, r, j, rc4, { cfx, cfy, cfz, cmx, cmy, cmz }, ul, d, su, surf)
    end
    local en = su.enave
    en[1] = en[1] / surf.ssurf
    en[2] = en[2] / surf.ssurf
    en[3] = en[3] / surf.ssurf
    local enmag = sqrt(en[1] * en[1] + en[2] * en[2] + en[3] * en[3])
    if enmag == 0.0 then
      en[3] = 1.0
    else
      en[1], en[2], en[3] = en[1] / enmag, en[2] / enmag, en[3] / enmag
    end
    local vinf = s.vinf
    local spy, spz = en[3], -en[2]
    local ux = vinf[2] * spz - vinf[3] * spy
    local uy = vinf[3] * 0.0 - vinf[1] * spz
    local uz = vinf[1] * spy - vinf[2] * 0.0
    local ulmag = sqrt(ux * ux + uy * uy + uz * uz)
    if ulmag == 0.0 then
      uz = 1.0
    else
      ux, uy, uz = ux / ulmag, uy / ulmag, uz / ulmag
    end
    su.cl_l = ux * su.cf_l[1] + uy * su.cf_l[2] + uz * su.cf_l[3]
    su.cd_l = vinf[1] * su.cf_l[1] + vinf[2] * su.cf_l[2] + vinf[3] * su.cf_l[3]
    r.surf[is] = su
  end
end

-- Velocities induced in the Trefftz plane, and the far-field forces (TPFORC).
local function tpforc(g, s, r)
  local st, v = g.strip, g.vor
  local nq = 6 + g.ncontrol + g.ndesign
  local hpi = 1.0 / (2.0 * PI)
  local binv = 1.0 / sqrt(1.0 - g.amach * g.amach)
  local p = { { 1.0 * 1.0 * binv, -0.0 * binv, 0.0 * 1.0 * binv }, { 1.0 * 0.0, 1.0, 0.0 * 0.0 },
    { -0.0, 0.0, 1.0 } }
  local yoff, zoff = 2.0 * g.ysym, 2.0 * g.zsym
  local iysym, izsym = g.iysym, g.izsym
  local ns = g.nstrip
  local gams, gams_q = {}, {}
  local cols = {}
  for q = 1, nq do
    cols[q] = gam_q(g, q)
    gams_q[q] = {}
  end
  for jc = 1, ns do
    local t = 0.0
    local tq = zeros(nq)
    local i1 = st.ijfrst[jc]
    for i = i1, i1 + st.nvstrp[jc] - 1 do
      t = t + g.gam[i]
      for q = 1, nq do tq[q] = tq[q] + cols[q][i] end
    end
    gams[jc] = t
    for q = 1, nq do gams_q[q][jc] = tq[q] end
  end
  local rt1y, rt1z, rt2y, rt2z, rtcy, rtcz, rt1x, rt2x = {}, {}, {}, {}, {}, {}, {}, {}
  for jc = 1, ns do
    local ic = st.ijfrst[jc] + st.nvstrp[jc] - 1
    local function tr(k, x, y, z) return p[k][1] * x + p[k][2] * y + p[k][3] * z end
    rt1x[jc] = tr(1, v.rv1x[ic], v.rv1y[ic], v.rv1z[ic])
    rt1y[jc] = tr(2, v.rv1x[ic], v.rv1y[ic], v.rv1z[ic])
    rt1z[jc] = tr(3, v.rv1x[ic], v.rv1y[ic], v.rv1z[ic])
    rt2x[jc] = tr(1, v.rv2x[ic], v.rv2y[ic], v.rv2z[ic])
    rt2y[jc] = tr(2, v.rv2x[ic], v.rv2y[ic], v.rv2z[ic])
    rt2z[jc] = tr(3, v.rv2x[ic], v.rv2y[ic], v.rv2z[ic])
    rtcy[jc] = tr(2, v.rcx[ic], v.rcy[ic], v.rcz[ic])
    rtcz[jc] = tr(3, v.rcx[ic], v.rcy[ic], v.rcz[ic])
  end
  local clff, cyff, cdff = 0.0, 0.0, 0.0
  local clff_q, cyff_q, cdff_q = zeros(nq), zeros(nq), zeros(nq)
  local lssurf, lncomp = st.lssurf, {}
  for is, sf in ipairs(g.surf) do lncomp[is] = sf.lncomp end
  r.dwwake = {}
  local vrcorec, vrcorew = g.vrcorec, g.vrcorew
  for jc = 1, ns do
    local dxt, dyt, dzt = rt2x[jc] - rt1x[jc], rt2y[jc] - rt1y[jc], rt2z[jc] - rt1z[jc]
    local dst = sqrt(dyt * dyt + dzt * dzt)
    local ny, nz = -dzt / dst, dyt / dst
    local yc, zc = rtcy[jc], rtcz[jc]
    local vy, vz = 0.0, 0.0
    local vy_q, vz_q = zeros(nq), zeros(nq)
    for jv = 1, ns do
      local ddy, ddz = rt2y[jv] - rt1y[jv], rt2z[jv] - rt1z[jv]
      local dsyz = sqrt(ddy * ddy + ddz * ddz)
      local rcore = 0.0
      if lncomp[lssurf[jc]] ~= lncomp[lssurf[jv]] then
        rcore = math.max(vrcorec * st.chord[jv], vrcorew * dsyz)
      end
      local rc2 = rcore * rcore
      local rc4 = rc2 * rc2
      local dy1, dy2 = yc - rt1y[jv], yc - rt2y[jv]
      local dz1, dz2 = zc - rt1z[jv], zc - rt2z[jv]
      local t1 = dy1 * dy1 + dz1 * dz1
      local t2 = dy2 * dy2 + dz2 * dz2
      local rsq1 = sqrt(t1 * t1 + rc4)
      local rsq2 = sqrt(t2 * t2 + rc4)
      local ay, az = dz1 / rsq1 - dz2 / rsq2, -dy1 / rsq1 + dy2 / rsq2
      local gm = gams[jv]
      vy = vy + hpi * gm * ay
      vz = vz + hpi * gm * az
      for q = 1, nq do
        local gq = gams_q[q][jv]
        vy_q[q] = vy_q[q] + hpi * gq * ay
        vz_q[q] = vz_q[q] + hpi * gq * az
      end
      if izsym ~= 0 then
        dy1, dy2 = yc - rt1y[jv], yc - rt2y[jv]
        dz1, dz2 = zc - (zoff - rt1z[jv]), zc - (zoff - rt2z[jv])
        rsq1, rsq2 = dy1 * dy1 + dz1 * dz1, dy2 * dy2 + dz2 * dz2
        ay, az = dz1 / rsq1 - dz2 / rsq2, -dy1 / rsq1 + dy2 / rsq2
        vy = vy - hpi * gm * ay * izsym
        vz = vz - hpi * gm * az * izsym
        for q = 1, nq do
          local gq = gams_q[q][jv]
          vy_q[q] = vy_q[q] - hpi * gq * ay * izsym
          vz_q[q] = vz_q[q] - hpi * gq * az * izsym
        end
      end
      if iysym ~= 0 then
        dy1, dy2 = yc - (yoff - rt1y[jv]), yc - (yoff - rt2y[jv])
        dz1, dz2 = zc - rt1z[jv], zc - rt2z[jv]
        rsq1, rsq2 = dy1 * dy1 + dz1 * dz1, dy2 * dy2 + dz2 * dz2
        ay, az = dz1 / rsq1 - dz2 / rsq2, -dy1 / rsq1 + dy2 / rsq2
        vy = vy - hpi * gm * ay * iysym
        vz = vz - hpi * gm * az * iysym
        for q = 1, nq do
          local gq = gams_q[q][jv]
          vy_q[q] = vy_q[q] - hpi * gq * ay * iysym
          vz_q[q] = vz_q[q] - hpi * gq * az * iysym
        end
        if izsym ~= 0 then
          dy1, dy2 = yc - (yoff - rt1y[jv]), yc - (yoff - rt2y[jv])
          dz1, dz2 = zc - (zoff - rt1z[jv]), zc - (zoff - rt2z[jv])
          rsq1, rsq2 = dy1 * dy1 + dz1 * dz1, dy2 * dy2 + dz2 * dz2
          ay, az = dz1 / rsq1 - dz2 / rsq2, -dy1 / rsq1 + dy2 / rsq2
          vy = vy + hpi * gm * ay * iysym * izsym
          vz = vz + hpi * gm * az * iysym * izsym
          -- AVL subtracts here in the derivatives (atpforc.f), and so do we
          for q = 1, nq do
            local gq = gams_q[q][jv]
            vy_q[q] = vy_q[q] - hpi * gq * ay * iysym * izsym
            vz_q[q] = vz_q[q] - hpi * gq * az * iysym * izsym
          end
        end
      end
    end
    r.dwwake[jc] = -(ny * vy + nz * vz)
    if g.surf[lssurf[jc]].lfload then
      local gm = gams[jc]
      clff = clff + 2.0 * gm * dyt / g.sref
      cyff = cyff - 2.0 * gm * dzt / g.sref
      local dw = dzt * vy - dyt * vz
      cdff = cdff + gm * dw / g.sref
      for q = 1, nq do
        local gq = gams_q[q][jc]
        clff_q[q] = clff_q[q] + 2.0 * gq * dyt / g.sref
        cyff_q[q] = cyff_q[q] - 2.0 * gq * dzt / g.sref
        local dw_q = dzt * vy_q[q] - dyt * vz_q[q]
        cdff_q[q] = cdff_q[q] + (gq * dw + gm * dw_q) / g.sref
      end
    end
  end
  if iysym == 1 then
    clff, cyff, cdff = 2.0 * clff, 0.0, 2.0 * cdff
    for q = 1, nq do
      clff_q[q], cyff_q[q], cdff_q[q] = 2.0 * clff_q[q], 0.0, 2.0 * cdff_q[q]
    end
  end
  local ar = g.bref * g.bref / g.sref
  local spanef, spanef_q = 0.0, zeros(nq)
  if cdff ~= 0.0 then
    spanef = (clff * clff + cyff * cyff) / (PI * ar * cdff)
    local e_cl = 2.0 * clff / (PI * ar * cdff)
    local e_cy = 2.0 * cyff / (PI * ar * cdff)
    local e_cd = -spanef / cdff
    for q = 1, nq do
      spanef_q[q] = e_cl * clff_q[q] + e_cy * cyff_q[q] + e_cd * cdff_q[q]
    end
  end
  r.clff, r.cyff, r.cdff, r.spanef = clff, cyff, cdff, spanef
  r.clff_q, r.cyff_q, r.cdff_q, r.spanef_q = clff_q, cyff_q, cdff_q, spanef_q
end

-- All forces at the current solution (AERO): r.cltot, r.cdtot, r.cytot, r.cftot, r.cmtot,
-- r.cdvtot, their q derivatives (r.cltot_q ...), the alpha derivatives at fixed velocity
-- components (r.cltot_a, r.cdtot_a), the hinge moments r.chinge[n], and the strip,
-- surface, body (r.body, body.lua) and Trefftz-plane results.
function M.aero(g, s)
  local r = {}
  local nq = 6 + g.ncontrol + g.ndesign
  sfforc(g, s, r)
  local t = surface_sums(nq)
  for is, su in ipairs(r.surf) do
    if g.surf[is].lfload then
      for k = 1, 3 do t.cf[k] = t.cf[k] + su.cf[k] end
      t.cd, t.cy, t.cl, t.cdv = t.cd + su.cd, t.cy + su.cy, t.cl + su.cl, t.cdv + su.cdv
      for k = 1, 3 do t.cm[k] = t.cm[k] + su.cm[k] end
      t.cd_a, t.cy_a, t.cl_a = t.cd_a + su.cd_a, t.cy_a + su.cy_a, t.cl_a + su.cl_a
      for q = 1, nq do
        t.cd_q[q] = t.cd_q[q] + su.cd_q[q]
        t.cy_q[q] = t.cy_q[q] + su.cy_q[q]
        t.cl_q[q] = t.cl_q[q] + su.cl_q[q]
        for k = 1, 3 do
          t.cf_q[k][q] = t.cf_q[k][q] + su.cf_q[k][q]
          t.cm_q[k][q] = t.cm_q[k][q] + su.cm_q[k][q]
        end
      end
    end
  end
  if g.nbody > 0 then require("body").forces(g, s, r, t) end
  tpforc(g, s, r)
  if g.iysym == 1 then
    t.cd, t.cy, t.cl = 2.0 * t.cd, 0.0, 2.0 * t.cl
    t.cf[1], t.cf[2], t.cf[3] = 2.0 * t.cf[1], 0.0, 2.0 * t.cf[3]
    t.cm[1], t.cm[2], t.cm[3] = 0.0, 2.0 * t.cm[2], 0.0
    t.cdv, t.cd_a, t.cl_a = 2.0 * t.cdv, 2.0 * t.cd_a, 2.0 * t.cl_a
    for q = 1, nq do
      t.cd_q[q], t.cy_q[q], t.cl_q[q] = 2.0 * t.cd_q[q], 0.0, 2.0 * t.cl_q[q]
      t.cf_q[1][q], t.cf_q[2][q], t.cf_q[3][q] = 2.0 * t.cf_q[1][q], 0.0, 2.0 * t.cf_q[3][q]
      t.cm_q[1][q], t.cm_q[2][q], t.cm_q[3][q] = 0.0, 2.0 * t.cm_q[2][q], 0.0
    end
  end
  local vinf, cdref = s.vinf, s.cdref
  local vsq = vinf[1] * vinf[1] + vinf[2] * vinf[2] + vinf[3] * vinf[3]
  local vmag = sqrt(vsq)
  t.cdv = t.cdv + cdref * vsq
  t.cd = t.cd + cdref * vsq
  t.cy = t.cy + cdref * vinf[2] * vmag
  for l = 1, 3 do
    t.cf[l] = t.cf[l] + cdref * vinf[l] * vmag
    t.cf_q[l][l] = t.cf_q[l][l] + cdref * vmag
  end
  for iu = 1, 3 do
    t.cd_q[iu] = t.cd_q[iu] + cdref * 2.0 * vinf[iu]
    for l = 1, 3 do
      t.cf_q[l][iu] = t.cf_q[l][iu] + cdref * vinf[l] * vinf[iu] / vmag
    end
  end
  r.cltot, r.cdtot, r.cytot, r.cftot, r.cmtot, r.cdvtot = t.cl, t.cd, t.cy, t.cf, t.cm, t.cdv
  r.cltot_q, r.cdtot_q, r.cytot_q, r.cftot_q, r.cmtot_q = t.cl_q, t.cd_q, t.cy_q, t.cf_q, t.cm_q
  r.cltot_a, r.cdtot_a = t.cl_a, t.cd_a
  return r
end

return M
