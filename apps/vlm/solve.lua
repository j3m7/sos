-- solve.lua: horseshoe vortex influences, the normalwash system and its unit solutions.
-- From AVL 3.52 (Mark Drela and Harold Youngren, GPL-2.0-or-later): aic.f (VVOR, VORVELC),
-- asetup.f (SETUP, GUCALC, GAMSUM, VELSUM) and the LAPACK LU AVL links (DGETRF, DGETRS), whose
-- operations this LU repeats in the same order.
--
-- Not stored, as AVL does: the control-point velocity matrix (WC_GAM), used only to build the
-- normalwash matrix, which is formed row by row instead. Bodies (body.lua) add
-- their velocity to the right-hand sides.

local M = {}

local sqrt = math.sqrt
local newrow = table.create or function() return {} end

-- On SOS, where the firmware's sos.la has mv: the normalwash matrix and the bound-vortex velocity
-- matrices in single precision (sos.la floats, 4 bytes a number against a table's 9), factored,
-- solved and multiplied in C. Its LU pivots on scaled rows (Numerical Recipes'), not as LAPACK
-- does, and single precision leaves about six digits, so the results agree with AVL's to about
-- 1e-4 (1e-3 for the largest lattices at high Mach), not to the last bit. Elsewhere, M.la is nil: doubles, in AVL's order. A test may set
-- M.la to a stand-in before setup.
local sosla = rawget(_G, "sos") and sos.la
M.la = sosla and sosla.mv and sosla.floats and sosla or nil
local PI4INV = 0.079577472

-- Velocity at (x, y, z) of a horseshoe vortex of unit strength with bound leg (x1,y1,z1) to
-- (x2,y2,z2) and legs trailing to +x, Prandtl-Glauert stretched by beta, with a core radius
-- (VORVELC). lbound: include the bound leg.
local function vorvelc(x, y, z, lbound, x1, y1, z1, x2, y2, z2, beta, rcore)
  local ax, ay, az = (x1 - x) / beta, y1 - y, z1 - z
  local bx, by, bz = (x2 - x) / beta, y2 - y, z2 - z
  local asq = ax * ax + ay * ay + az * az
  local bsq = bx * bx + by * by + bz * bz
  local amag, bmag = sqrt(asq), sqrt(bsq)
  local rcore2 = rcore * rcore
  local rcore4 = rcore2 * rcore2
  local u, v, w = 0.0, 0.0, 0.0
  if lbound and amag * bmag ~= 0.0 then
    local axbx = ay * bz - az * by
    local axby = az * bx - ax * bz
    local axbz = ax * by - ay * bx
    local axbsq = axbx * axbx + axby * axby + axbz * axbz
    if axbsq ~= 0.0 then
      local adb = ax * bx + ay * by + az * bz
      local alsq = asq + bsq - 2.0 * adb
      local tb = (bsq - adb) / sqrt(sqrt(bsq * bsq + rcore4))
      local ta = (asq - adb) / sqrt(sqrt(asq * asq + rcore4))
      local t = (tb + ta) / sqrt(axbsq * axbsq + alsq * alsq * rcore4)
      u, v, w = axbx * t, axby * t, axbz * t
    end
  end
  if amag ~= 0.0 then
    local rsq = az * az + ay * ay
    local t = -(1.0 - ax / amag) / sqrt(rsq * rsq + rcore4)
    v = v + az * t
    w = w - ay * t
  end
  if bmag ~= 0.0 then
    local rsq = bz * bz + by * by
    local t = (1.0 - bx / bmag) / sqrt(rsq * rsq + rcore4)
    v = v + bz * t
    w = w - by * t
  end
  return u * PI4INV / beta, v * PI4INV, w * PI4INV
end
M.vorvelc = vorvelc

-- Velocity at (x, y, z) induced by vortex j with its images (VVOR's inner loop). same: the point
-- is vortex j's own midpoint (no bound leg); ci: the point's component index.
local function vvor1(g, betm, x, y, z, ci, j, same)
  local v = g.vor
  local x1, y1, z1 = v.rv1x[j], v.rv1y[j], v.rv1z[j]
  local x2, y2, z2 = v.rv2x[j], v.rv2y[j], v.rv2z[j]
  local dy, dz = y2 - y1, z2 - z1
  local dsyz = sqrt(dy * dy + dz * dz)
  local rcore = 0.0001 * dsyz
  if ci ~= v.lvcomp[j] then
    rcore = math.max(g.vrcorec * v.chordv[j], g.vrcorew * dsyz)
  end
  local iysym, izsym = g.iysym, g.izsym
  local yoff, zoff = 2.0 * g.ysym, 2.0 * g.zsym
  local ui, vi, wi = 0.0, 0.0, 0.0
  local u, vv, w = vorvelc(x, y, z, not same, x1, y1, z1, x2, y2, z2, betm, rcore)
  if iysym ~= 0 then
    local lbound = true
    if iysym == 1 then
      local xave = 0.5 * (x1 + x2)
      local yave = yoff - 0.5 * (y1 + y2)
      local zave = 0.5 * (z1 + z2)
      if x == xave and y == yave and z == zave then lbound = false end
    end
    ui, vi, wi = vorvelc(x, y, z, lbound, x2, yoff - y2, z2, x1, yoff - y1, z1, betm, rcore)
    ui, vi, wi = ui * iysym, vi * iysym, wi * iysym
  end
  if izsym ~= 0 then
    local uii, vii, wii = vorvelc(x, y, z, true, x2, y2, zoff - z2, x1, y1, zoff - z1, betm, rcore)
    u = u + uii * izsym
    vv = vv + vii * izsym
    w = w + wii * izsym
    if iysym ~= 0 then
      uii, vii, wii = vorvelc(x, y, z, true, x1, yoff - y1, zoff - z1, x2, yoff - y2, zoff - z2,
        betm, rcore)
      local f = iysym * izsym
      ui = ui + uii * f
      vi = vi + vii * f
      wi = wi + wii * f
    end
  end
  return u + ui, vv + vi, w + wi
end

-- LU factorization in place with partial pivoting, a[i][j] rows; piv[k] the row swapped with
-- k. The operations of LAPACK's DGETRF (right-looking, multipliers by the pivot's reciprocal).
local function ludcmp(a, n)
  local piv = {}
  for k = 1, n do
    local p, big = k, math.abs(a[k][k])
    for i = k + 1, n do
      local t = math.abs(a[i][k])
      if t > big then p, big = i, t end
    end
    piv[k] = p
    if a[p][k] ~= 0.0 then
      if p ~= k then a[k], a[p] = a[p], a[k] end
      -- row by row: each element still gets its updates in k's order, as in DGETRF
      local rk = a[k]
      local r = 1.0 / rk[k]
      for i = k + 1, n do
        local ri = a[i]
        local m = ri[k] * r
        ri[k] = m
        if m ~= 0.0 then
          for j = k + 1, n do ri[j] = ri[j] - rk[j] * m end
        end
      end
    end
  end
  return piv
end
M.ludcmp = ludcmp

-- Solves with the factors of ludcmp, b replaced (DGETRS: column-oriented substitutions).
local function baksub(a, piv, n, b)
  for k = 1, n do
    local p = piv[k]
    if p ~= k then b[k], b[p] = b[p], b[k] end
  end
  for k = 1, n do
    local bk = b[k]
    if bk ~= 0.0 then
      for i = k + 1, n do b[i] = b[i] - bk * a[i][k] end
    end
  end
  for k = n, 1, -1 do
    if b[k] ~= 0.0 then
      b[k] = b[k] / a[k][k]
      local bk = b[k]
      for i = 1, k - 1 do b[i] = b[i] - bk * a[i][k] end
    end
  end
end
M.baksub = baksub

-- The normalwash matrix factored, and the bound-vortex velocity matrices (SETUP), for Mach
-- number mach. Sets g.aicn, g.piv, g.wvx/wvy/wvz, g.amach.
-- The rows of strips on a surface without a wake: Kutta's condition replaced by zero total
-- circulation over the strip. kut[iv] is the strip's first vortex, for its last vortex iv.
local function kutta_rows(g)
  local kut, st = {}, g.strip
  for _, s in ipairs(g.surf) do
    if not s.lfwake then
      for j = s.jfrst, s.jfrst + s.nj - 1 do
        local i1 = st.ijfrst[j]
        kut[i1 + st.nvstrp[j] - 1] = i1
      end
    end
  end
  return kut
end

-- A finished row: itself (doubles), or sos.la floats holding it, the table kept for the next.
local function keep(la, row, n)
  if not la then return row, {} end
  local f = la.floats(n)
  la.comb(f, 1, n, 1.0, row)
  return f, row
end

local unit_solutions                    -- below: GUCALC's solves

function M.setup(g, mach)
  g.amach = mach
  local la = M.la
  local betm = sqrt(1.0 - mach * mach)
  local n = g.nvor
  local v = g.vor
  local kut = kutta_rows(g)
  g.aicn, g.wvx, g.wvy, g.wvz = nil, nil, nil, nil      -- the old ones, collectable meanwhile
  local aicn = {}
  local row = newrow(n)
  for i = 1, n do
    local i1 = kut[i]
    if i1 then
      for jv = 1, n do row[jv] = 0.0 end
      for jv = i1, i do row[jv] = 1.0 end
    else
      local x, y, z, ci = v.rcx[i], v.rcy[i], v.rcz[i], v.lvcomp[i]
      local ex, ey, ez = v.encx[i], v.ency[i], v.encz[i]
      for j = 1, n do
        local us, vs, ws = vvor1(g, betm, x, y, z, ci, j, false)
        row[j] = us * ex + vs * ey + ws * ez
      end
    end
    v.lvnc[i] = not i1
    aicn[i], row = keep(la, row, n)
  end
  g.unit0 = nil
  if la then
    local piv, err = la.lu(aicn, n)
    if not piv then error("the normalwash matrix: " .. err, 0) end
    -- the unit solutions about the origin, then the matrix is let go before the velocity
    -- matrices are made: gucalc moves them to any reference point (moved, below)
    g.aicn, g.piv = aicn, piv
    aicn = nil
    local g0, gd, gg = unit_solutions(g, { 0.0, 0.0, 0.0 })
    g.unit0 = { g0 = g0, gd = gd, gg = gg }
    g.aicn, g.piv = nil, nil
  else
    g.piv = ludcmp(aicn, n)
    g.aicn = aicn
  end
  local wvx, wvy, wvz = {}, {}, {}
  local rx, ry, rz = newrow(n), newrow(n), newrow(n)
  for i = 1, n do
    local x, y, z, ci = v.rvx[i], v.rvy[i], v.rvz[i], v.lvcomp[i]
    for j = 1, n do
      rx[j], ry[j], rz[j] = vvor1(g, betm, x, y, z, ci, j, i == j)
    end
    wvx[i], rx = keep(la, rx, n)
    wvy[i], ry = keep(la, ry, n)
    wvz[i], rz = keep(la, rz, n)
  end
  g.wvx, g.wvy, g.wvz = wvx, wvy, wvz
end

-- Solves the factored normalwash system for right-hand side b, replaced by the solution.
local function aicsolve(g, b)
  local la = M.la
  if la then la.solve(g.aicn, g.nvor, g.piv, b) else baksub(g.aicn, g.piv, g.nvor, b) end
end

-- Right-hand side of a unit freestream (iu 1..3) or unit rotation (iu 4..6) for the normals
-- (nx, ny, nz)[i] (GUCALC's loop body): returns -n.v. (bx, by, bz): the bodies' velocity there.
local function unit_rhs(g, iu, i, nx, ny, nz, xyzref, bx, by, bz)
  local v = g.vor
  local ux, uy, uz = 0.0, 0.0, 0.0
  if iu <= 3 then
    if v.lvalbe[i] then
      if iu == 1 then ux = ux + 1.0 elseif iu == 2 then uy = uy + 1.0 else uz = uz + 1.0 end
    end
  else
    local wx, wy, wz = 0.0, 0.0, 0.0
    if v.lvalbe[i] then
      if iu == 4 then wx = wx + 1.0 elseif iu == 5 then wy = wy + 1.0 else wz = wz + 1.0 end
    end
    local rx = v.rcx[i] - xyzref[1]
    local ry = v.rcy[i] - xyzref[2]
    local rz = v.rcz[i] - xyzref[3]
    ux = ry * wz - rz * wy
    uy = rz * wx - rx * wz
    uz = rx * wy - ry * wx
  end
  if bx then ux, uy, uz = ux + bx, uy + by, uz + bz end
  return -(nx * ux + ny * uy + nz * uz)
end

-- unit_solutions' right-hand sides with bodies: b0[iu][i], bd[n][iu][i], bg[n][iu][i]. All at
-- once, because the bodies' velocity at a control point comes for the six unit flows together.
local function body_rhs(g, xyzref)
  local v, n = g.vor, g.nvor
  local velocity = require("body").velocities(g, xyzref)
  local sets = { v }                  -- the normals: encx.., then enc_d[k], enc_g[k]
  for k = 1, g.ncontrol do sets[#sets + 1] = v.enc_d[k] end
  for k = 1, g.ndesign do sets[#sets + 1] = v.enc_g[k] end
  local b = {}
  for c = 1, #sets do b[c] = { {}, {}, {}, {}, {}, {} } end
  for i = 1, n do
    local on = v.lvnc[i]
    local bx, by, bz
    if on then bx, by, bz = velocity(v.rcx[i], v.rcy[i], v.rcz[i]) end
    for c = 1, #sets do
      local nx, ny, nz
      if c == 1 then
        nx, ny, nz = v.encx[i], v.ency[i], v.encz[i]
      else
        local en = sets[c][i]
        nx, ny, nz = en[1], en[2], en[3]
      end
      local bc = b[c]
      for iu = 1, 6 do
        bc[iu][i] = on and unit_rhs(g, iu, i, nx, ny, nz, xyzref, bx[iu], by[iu], bz[iu]) or 0.0
      end
    end
  end
  return b
end

-- Circulations for unit freestream components and rotation rates about xyzref (GUCALC's
-- solves): g0[iu], and their control and design derivatives gd[n][iu], gg[n][iu].
function unit_solutions(g, xyzref)
  local v = g.vor
  local n = g.nvor
  local g0, gd, gg = {}, {}, {}
  for k = 1, g.ncontrol do gd[k] = {} end
  for k = 1, g.ndesign do gg[k] = {} end
  if g.nbody > 0 then
    local b = body_rhs(g, xyzref)
    for c = 1, #b do
      for iu = 1, 6 do aicsolve(g, b[c][iu]) end
    end
    for k = 1, g.ncontrol do gd[k] = b[1 + k] end
    for k = 1, g.ndesign do gg[k] = b[1 + g.ncontrol + k] end
    return b[1], gd, gg
  end
  for iu = 1, 6 do
    local b = {}
    for i = 1, n do
      if v.lvnc[i] then
        b[i] = unit_rhs(g, iu, i, v.encx[i], v.ency[i], v.encz[i], xyzref)
      else
        b[i] = 0.0
      end
    end
    aicsolve(g, b)
    g0[iu] = b
    for k = 1, g.ncontrol do
      local e = v.enc_d[k]
      local bd = {}
      for i = 1, n do
        local en = e[i]
        bd[i] = v.lvnc[i] and unit_rhs(g, iu, i, en[1], en[2], en[3], xyzref) or 0.0
      end
      aicsolve(g, bd)
      gd[k][iu] = bd
    end
    for k = 1, g.ndesign do
      local e = v.enc_g[k]
      local bg = {}
      for i = 1, n do
        local en = e[i]
        bg[i] = v.lvnc[i] and unit_rhs(g, iu, i, en[1], en[2], en[3], xyzref) or 0.0
      end
      aicsolve(g, bg)
      gg[k][iu] = bg
    end
  end
  return g0, gd, gg
end

-- A set of six unit solutions about the origin, moved to xyzref = X. Where a vortex sees the
-- freestream, rotation w about X gives it (r - X) x w (unit_rhs): w about the origin plus the
-- uniform velocity -(X x w); elsewhere both are zero. So the rotations' solutions add a
-- combination of the freestream ones: -(X x w) is (0, -Xz, Xy) for w = x, (Xz, 0, -Xx) for y,
-- (-Xy, Xx, 0) for z. A body's strengths, and so its velocities, are linear in the flow it sees:
-- they move alike.
local function moved(la, n, u, X)
  local function rot(base, c1, v1, c2, v2)
    local d = newrow(n)
    la.comb(d, 1, n, 1.0, base, c1, v1, c2, v2)
    return d
  end
  return { u[1], u[2], u[3],
    rot(u[4], -X[3], u[2], X[2], u[3]),
    rot(u[5], X[3], u[1], -X[1], u[3]),
    rot(u[6], -X[2], u[1], X[1], u[2]) }
end

-- GUCALC: g.gam_u_0[iu], g.gam_u_d[n][iu], g.gam_u_g[n][iu] for reference point xyzref. With
-- sos.la, from the solutions about the origin that setup kept (g.unit0), the matrix gone.
function M.gucalc(g, xyzref)
  local u0 = g.unit0
  if not u0 then
    g.gam_u_0, g.gam_u_d, g.gam_u_g = unit_solutions(g, xyzref)
    return
  end
  local la, n = M.la, g.nvor
  local gd, gg = {}, {}
  for k = 1, g.ncontrol do gd[k] = moved(la, n, u0.gd[k], xyzref) end
  for k = 1, g.ndesign do gg[k] = moved(la, n, u0.gg[k], xyzref) end
  g.gam_u_0, g.gam_u_d, g.gam_u_g = moved(la, n, u0.g0, xyzref), gd, gg
end

-- Circulations at the current state (GAMSUM): g.gam, g.gam_u[iu], g.gam_d[n], g.gam_g[n].
-- st: the state (vinf, wrot, delcon, deldes).
function M.gamsum(g, st)
  local n = g.nvor
  g.gam, g.gam_u, g.gam_d, g.gam_g = nil, nil, nil, nil   -- the old ones, collectable meanwhile
  local vinf, wrot = st.vinf, st.wrot
  local f = { vinf[1], vinf[2], vinf[3], wrot[1], wrot[2], wrot[3] }
  local gam, gam_u, gam_d, gam_g = {}, {}, {}, {}
  for iu = 1, 6 do gam_u[iu] = {} end
  for k = 1, g.ncontrol do gam_d[k] = {} end
  for k = 1, g.ndesign do gam_g[k] = {} end
  local g0, gd, gg = g.gam_u_0, g.gam_u_d, g.gam_u_g
  for i = 1, n do
    for iu = 1, 6 do
      local t = g0[iu][i]
      for k = 1, g.ncontrol do t = t + gd[k][iu][i] * st.delcon[k] end
      for k = 1, g.ndesign do t = t + gg[k][iu][i] * st.deldes[k] end
      gam_u[iu][i] = t
    end
    for k = 1, g.ncontrol do
      local d = gd[k]
      gam_d[k][i] = d[1][i] * f[1] + d[2][i] * f[2] + d[3][i] * f[3]
        + d[4][i] * f[4] + d[5][i] * f[5] + d[6][i] * f[6]
    end
    for k = 1, g.ndesign do
      local d = gg[k]
      gam_g[k][i] = d[1][i] * f[1] + d[2][i] * f[2] + d[3][i] * f[3]
        + d[4][i] * f[4] + d[5][i] * f[5] + d[6][i] * f[6]
    end
    gam[i] = gam_u[1][i] * f[1] + gam_u[2][i] * f[2] + gam_u[3][i] * f[3]
      + gam_u[4][i] * f[4] + gam_u[5][i] * f[5] + gam_u[6][i] * f[6]
  end
  g.gam, g.gam_u, g.gam_d, g.gam_g = gam, gam_u, gam_d, gam_g
end

-- velsum's products through sos.la: each column into floats, mv with up to 8 columns a call
-- (each matrix row read once for them), the results back into tables of doubles.
local function velsum_la(la, n, wv, cols, out)
  local nc = #cols
  local fx, fd = {}, {}
  for c = 1, nc do
    fx[c] = la.floats(n)
    la.comb(fx[c], 1, n, 1.0, cols[c])
    fd[c] = la.floats(n)
  end
  for k = 1, 3 do
    for c0 = 1, nc, 8 do
      local args = {}
      for c = c0 + 1, math.min(nc, c0 + 7) do
        args[#args + 1] = fd[c]
        args[#args + 1] = fx[c]
      end
      la.mv(fd[c0], wv[k], fx[c0], 1, n, n, table.unpack(args))
    end
    for c = 1, nc do
      local t = newrow(n)
      la.comb(t, 1, n, 1.0, fd[c])
      out[c][k] = t
    end
  end
end

-- Induced velocities at the bound vortices (VELSUM): g.vv[k][i] (k = 1..3), and for each
-- column of circulations, its velocities: g.vv_u[iu][k][i], g.vv_d[n][k][i], g.vv_g[n][k][i].
function M.velsum(g)
  local n = g.nvor
  g.vv, g.vv_u, g.vv_d, g.vv_g = nil, nil, nil, nil       -- the old ones, collectable meanwhile
  local cols = { g.gam }
  for iu = 1, 6 do cols[#cols + 1] = g.gam_u[iu] end
  for k = 1, g.ncontrol do cols[#cols + 1] = g.gam_d[k] end
  for k = 1, g.ndesign do cols[#cols + 1] = g.gam_g[k] end
  local out = {}
  for c = 1, #cols do out[c] = { {}, {}, {} } end
  local wv = { g.wvx, g.wvy, g.wvz }
  if M.la then
    velsum_la(M.la, n, wv, cols, out)
    n = 0                                       -- done: skip the Lua loops
  end
  for i = 1, n do
    for k = 1, 3 do
      local row = wv[k][i]
      for c = 1, #cols do
        local col = cols[c]
        local s = 0.0
        for j = 1, n do s = s + row[j] * col[j] end
        out[c][k][i] = s
      end
    end
  end
  g.vv = out[1]
  local vv_u, vv_d, vv_g = {}, {}, {}
  for iu = 1, 6 do vv_u[iu] = out[1 + iu] end
  for k = 1, g.ncontrol do vv_d[k] = out[7 + k] end
  for k = 1, g.ndesign do vv_g[k] = out[7 + g.ncontrol + k] end
  g.vv_u, g.vv_d, g.vv_g = vv_u, vv_d, vv_g
end

return M
