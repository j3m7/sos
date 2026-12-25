-- body.lua: bodies as lines of sources and doublets: their nodes, the velocities they induce at
-- the control points, and their forces. Loaded only for a configuration with a BODY.
-- From AVL 3.52 (Mark Drela and Harold Youngren, GPL-2.0-or-later): amake.f (MAKEBODY, BDUPL),
-- aic.f (SRDSET, VSRD, SRDVELC), asetup.f (the source strengths of GAMSUM), aero.f (BDFORC).
--
-- A body's strengths follow from the freestream alone (slender-body theory); the lifting surfaces
-- see the body's flow, the body doesn't see theirs. The strips' forces leave the body's velocity
-- out, as AVL does unless its near-field option is switched on (LNFLD_WV, not ported).
--
-- Not stored, as AVL does: the influence of the bodies on every control point (WCSRD_U, 18 numbers
-- a vortex), used only for the right-hand sides, which are formed as it is computed.
--
-- g.body[ib]: title, lfrst (its first node), nl (its nodes), and length, area, volume. The nodes
-- of all bodies lie one after another in g.node: x, y, z, rad.

local lattice = require("lattice")

local M = {}
local sqrt, abs = math.sqrt, math.abs
local PI = 4.0 * math.atan(1.0)
local PISP = 3.14159265               -- aic.f's PI
local PI4INV = 0.079577472
local KLMAX = 101

-- MAKEBODY: the nodes of body b, from b.nvb, b.bspace, b.xyzscal, b.xyztran and its shape
-- b.xbod, b.ybod (axis height), b.tbod (thickness, twice the radius), dropped once used.
-- akima(x, y, n, xx): avlfile's interpolation.
function M.makebody(g, b, akima)
  local nvb = math.min(b.nvb, KLMAX)
  local node = g.node or { x = {}, y = {}, z = {}, rad = {}, n = 0 }
  g.node = node
  b.lfrst, b.nl = node.n + 1, nvb
  local xpt = lattice.spacer(nvb, b.bspace)
  xpt[1], xpt[nvb] = 0.0, 1.0
  local scal, tran = b.xyzscal, b.xyztran
  local xb, nb = b.xbod, #b.xbod
  for i = 1, nvb do
    local n = node.n + 1
    node.n = n
    local xvb = xb[1] + (xb[nb] - xb[1]) * xpt[i]
    local yvb = akima(xb, b.ybod, nb, xvb)
    node.x[n] = tran[1] + scal[1] * xvb
    node.y[n] = tran[2]
    node.z[n] = tran[3] + scal[3] * yvb
    local tvb = akima(xb, b.tbod, nb, xvb)
    node.rad[n] = sqrt(scal[2] * scal[3]) * 0.5 * tvb
  end
  b.xbod, b.ybod, b.tbod = nil, nil, nil
  local vol, srf = 0.0, 0.0
  local xmn = node.x[b.lfrst]
  local xmx = xmn
  for n0 = b.lfrst, b.lfrst + nvb - 2 do
    local x0, x1, r0, r1 = node.x[n0], node.x[n0 + 1], node.rad[n0], node.rad[n0 + 1]
    local dx = abs(x1 - x0)
    vol = vol + PI * dx * (r0 * r0 + r0 * r1 + r1 * r1) / 3.0
    srf = srf + PI * sqrt((r0 - r1) * (r0 - r1) + dx * dx) * (r0 + r1)
    xmn, xmx = math.min(xmn, x0, x1), math.max(xmx, x0, x1)
  end
  b.volume, b.area, b.length = vol, srf, xmx - xmn
end

-- BDUPL: body b's image about y = ydupl, a new body of g. One node more than the body has is
-- copied, as in AVL: SRDSET looks at the node after a body's last.
function M.bdupl(g, b, ydupl, msg)
  local node = g.node
  local im = { title = b.title .. " (" .. msg .. ")", lfrst = node.n + 1, nl = b.nl,
    length = b.length, area = b.area, volume = b.volume }
  local yoff = 2.0 * ydupl
  for i = 0, b.nl do
    local li, l = im.lfrst + i, b.lfrst + i
    node.x[li] = node.x[l]
    node.y[li] = -node.y[l] + yoff
    node.z[li] = node.z[l]
    node.rad[li] = node.rad[l]
  end
  node.n = node.n + b.nl + 1
  g.nbody = g.nbody + 1
  g.body[g.nbody] = im
end

-- Source line segment l of the nodes: its stretched length and inverse, its direction.
local function segment(node, l, betm)
  local dx = (node.x[l + 1] - node.x[l]) / betm
  local dy, dz = node.y[l + 1] - node.y[l], node.z[l + 1] - node.z[l]
  local mag = sqrt(dx * dx + dy * dy + dz * dz)
  local inv = mag == 0.0 and 0.0 or 1.0 / mag
  return mag, inv, dx * inv, dy * inv, dz * inv
end

-- SRDSET: the strengths of every segment for the six unit flows (three freestream components,
-- three rotations about xyzref): a list of {l =, rcore =, src = [iu], dx =, dy =, dz = [iu]}.
-- Without doublets (nodbl) only src is set.
local function strengths(g, betm, xyzref, nodbl)
  local node, segs = g.node, {}
  for ib = 1, g.nbody do
    local b = g.body[ib]
    local l1 = b.lfrst
    -- the node after the body's last, as in AVL: the next body's first, or zero
    local blen = abs((node.x[l1 + b.nl] or 0.0) - node.x[l1])
    -- on the plane of a Y symmetry the image adds the other half
    local sdfac = (g.iysym == 1 and node.y[l1] <= 0.001 * blen) and 0.5 or 1.0
    for l = l1, l1 + b.nl - 2 do
      local mag, _, ex, ey, ez = segment(node, l, betm)
      local r1, r2 = node.rad[l], node.rad[l + 1]
      local adel = PISP * (r2 * r2 - r1 * r1) * sdfac
      local aavg = PISP * 0.5 * (r2 * r2 + r1 * r1) * sdfac
      local rx = 0.5 * (node.x[l + 1] + node.x[l]) - xyzref[1]
      local ry = 0.5 * (node.y[l + 1] + node.y[l]) - xyzref[2]
      local rz = 0.5 * (node.z[l + 1] + node.z[l]) - xyzref[3]
      local seg = { l = l, src = {}, dx = {}, dy = {}, dz = {} }
      for iu = 1, 6 do
        local ux, uy, uz = M.unit_flow(iu, rx, ry, rz)
        ux = ux / betm
        local us = ux * ex + uy * ey + uz * ez
        seg.src[iu] = adel * us
        if not nodbl then
          seg.dx[iu] = aavg * (ux - us * ex) * mag * 2.0
          seg.dy[iu] = aavg * (uy - us * ey) * mag * 2.0
          seg.dz[iu] = aavg * (uz - us * ez) * mag * 2.0
        end
      end
      segs[#segs + 1] = seg
    end
  end
  return segs
end

-- The velocity of unit flow iu at (rx, ry, rz) from the reference point: a freestream component,
-- or r x w.
function M.unit_flow(iu, rx, ry, rz)
  if iu == 1 then return 1.0, 0.0, 0.0 end
  if iu == 2 then return 0.0, 1.0, 0.0 end
  if iu == 3 then return 0.0, 0.0, 1.0 end
  if iu == 4 then return 0.0, rz, -ry end
  if iu == 5 then return -rz, 0.0, rx end
  return ry, -rx, 0.0
end

-- SRDVELC: velocity at (x, y, z) of a source line of unit strength from (x1,y1,z1) to (x2,y2,z2)
-- with core radius rcore, stretched by beta: 3 numbers; and of unit doublets along x, y and z:
-- 3 each, u, v, w of the first, then the second's, the third's.
local function srdvelc(x, y, z, x1, y1, z1, x2, y2, z2, beta, rcore)
  local ax, ay, az = (x1 - x) / beta, y1 - y, z1 - z
  local bx, by, bz = (x2 - x) / beta, y2 - y, z2 - z
  local rcsq = rcore * rcore
  local asq = ax * ax + ay * ay + az * az
  local bsq = bx * bx + by * by + bz * bz
  local aeps, beps = sqrt(asq + rcsq), sqrt(bsq + rcsq)
  local rdr = ax * bx + ay * by + az * bz
  local cx, cy, cz = ay * bz - az * by, az * bx - ax * bz, ax * by - ay * bx
  local xdx = cx * cx + cy * cy + cz * cz
  local all = asq + bsq - 2.0 * rdr
  local den = rcsq * all + xdx
  local rr = rdr + rcsq
  local ai1 = (rr / aeps - beps) / den
  local ai2 = (rr / beps - aeps) / den
  local aeps3, beps3 = aeps * aeps * aeps, beps * beps * beps
  local ta, tb = bsq - rdr, asq - rdr

  local rrt = 2.0 * ax * ta + 2.0 * bx * tb
  local aj1 = ((ax + bx) / aeps - ax * rr / aeps3 - bx / beps - ai1 * rrt) / den
  local aj2 = ((ax + bx) / beps - bx * rr / beps3 - ax / aeps - ai2 * rrt) / den
  local uu, uv, uw = -aj1 * ax - aj2 * bx - ai1 - ai2, -aj1 * ay - aj2 * by, -aj1 * az - aj2 * bz

  rrt = 2.0 * ay * ta + 2.0 * by * tb
  aj1 = ((ay + by) / aeps - ay * rr / aeps3 - by / beps - ai1 * rrt) / den
  aj2 = ((ay + by) / beps - by * rr / beps3 - ay / aeps - ai2 * rrt) / den
  local vu, vv, vw = -aj1 * ax - aj2 * bx, -aj1 * ay - aj2 * by - ai1 - ai2, -aj1 * az - aj2 * bz

  rrt = 2.0 * az * ta + 2.0 * bz * tb
  aj1 = ((az + bz) / aeps - az * rr / aeps3 - bz / beps - ai1 * rrt) / den
  aj2 = ((az + bz) / beps - bz * rr / beps3 - az / aeps - ai2 * rrt) / den
  local wu, wv, ww = -aj1 * ax - aj2 * bx, -aj1 * ay - aj2 * by, -aj1 * az - aj2 * bz - ai1 - ai2

  return (ax * ai1 + bx * ai2) * PI4INV / beta, (ay * ai1 + by * ai2) * PI4INV,
    (az * ai1 + bz * ai2) * PI4INV,
    uu * PI4INV / beta, vu * PI4INV, wu * PI4INV,
    uv * PI4INV / beta, vv * PI4INV, wv * PI4INV,
    uw * PI4INV / beta, vw * PI4INV, ww * PI4INV
end

-- VSRD's inner loop: adds segment seg's velocity at (x, y, z), its nodes mirrored in y (sy = -1)
-- and z (sz = -1), times f, to u, v, w[iu].
local function add_velocity(g, seg, betm, x, y, z, sy, sz, f, u, v, w)
  local node, l = g.node, seg.l
  local y1, y2, z1, z2 = node.y[l], node.y[l + 1], node.z[l], node.z[l + 1]
  if sy < 0 then y1, y2 = 2.0 * g.ysym - y1, 2.0 * g.ysym - y2 end
  if sz < 0 then z1, z2 = 2.0 * g.zsym - z1, 2.0 * g.zsym - z2 end
  local su, sv, sw, xu, xv, xw, yu, yv, yw, zu, zv, zw =
    srdvelc(x, y, z, node.x[l], y1, z1, node.x[l + 1], y2, z2, betm, seg.rcore)
  local src, dx, dy, dz = seg.src, seg.dx, seg.dy, seg.dz
  if sy > 0 and sz > 0 then           -- the segment itself (f is 1)
    for iu = 1, 6 do
      local s, a, b, c = src[iu], dx[iu], dy[iu], dz[iu]
      u[iu] = u[iu] + su * s + xu * a + yu * b + zu * c
      v[iu] = v[iu] + sv * s + xv * a + yv * b + zv * c
      w[iu] = w[iu] + sw * s + xw * a + yw * b + zw * c
    end
    return
  end
  for iu = 1, 6 do
    local s, a, b, c = src[iu], dx[iu], sy * dy[iu], sz * dz[iu]
    u[iu] = u[iu] + (su * s + xu * a + yu * b + zu * c) * f
    v[iu] = v[iu] + (sv * s + xv * a + yv * b + zv * c) * f
    w[iu] = w[iu] + (sw * s + xw * a + yw * b + zw * c) * f
  end
end

-- The bodies' velocities at a point for the six unit flows (SRDSET, VSRD), about xyzref, at the
-- configuration's Mach number: returns a function of (x, y, z) giving u, v, w[iu], tables that
-- the next call reuses.
function M.velocities(g, xyzref)
  local betm = sqrt(1.0 - g.amach * g.amach)
  local node, iysym, izsym = g.node, g.iysym, g.izsym
  local segs = strengths(g, betm, xyzref)
  for _, seg in ipairs(segs) do
    local l = seg.l
    local r1, r2 = node.rad[l], node.rad[l + 1]
    if g.srcore > 0 then
      seg.rcore = g.srcore * sqrt(0.5 * (r2 * r2 + r1 * r1))
    else
      local dx, dy, dz = node.x[l + 1] - node.x[l], node.y[l + 1] - node.y[l], node.z[l + 1] - node.z[l]
      seg.rcore = g.srcore * sqrt(dx * dx + dy * dy + dz * dz)
    end
  end
  local u, v, w = {}, {}, {}
  return function(x, y, z)
    for iu = 1, 6 do u[iu], v[iu], w[iu] = 0.0, 0.0, 0.0 end
    for k = 1, #segs do
      local seg = segs[k]
      add_velocity(g, seg, betm, x, y, z, 1, 1, 1, u, v, w)
      if iysym ~= 0 then add_velocity(g, seg, betm, x, y, z, -1, 1, iysym, u, v, w) end
      if izsym ~= 0 then
        add_velocity(g, seg, betm, x, y, z, 1, -1, izsym, u, v, w)
        if iysym ~= 0 then add_velocity(g, seg, betm, x, y, z, -1, -1, iysym * izsym, u, v, w) end
      end
    end
    return u, v, w
  end
end

-- BDFORC: the bodies' forces and moments, in r.body[ib] = {cl, cd, cy, cf, cm}, and they and
-- their freestream and rotation derivatives added to the totals t (aero.lua's).
function M.forces(g, s, r, t)
  local betm = sqrt(1.0 - g.amach * g.amach)
  local sina, cosa = math.sin(s.alfa), math.cos(s.alfa)
  local node, X, vinf, wrot = g.node, s.xyzref, s.vinf, s.wrot
  local sref, cref, bref = g.sref, g.cref, g.bref
  local segs = strengths(g, betm, X, true)
  local k = 0
  r.body = {}
  for ib = 1, g.nbody do
    local b = g.body[ib]
    local cd, cy, cl, fx, fy, fz, mx, my, mz = 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0
    local d = {}                     -- d[iu]: cd, cy, cl, cf(3), cm(3) per unit flow
    for iu = 1, 6 do d[iu] = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 } end
    for l = b.lfrst, b.lfrst + b.nl - 2 do
      k = k + 1
      local src_u = segs[k].src
      local src = src_u[1] * vinf[1] + src_u[2] * vinf[2] + src_u[3] * vinf[3]
        + src_u[4] * wrot[1] + src_u[5] * wrot[2] + src_u[6] * wrot[3]
      local _, _, ex, ey, ez = segment(node, l, betm)
      local rx = 0.5 * (node.x[l + 1] + node.x[l]) - X[1]
      local ry = 0.5 * (node.y[l + 1] + node.y[l]) - X[2]
      local rz = 0.5 * (node.z[l + 1] + node.z[l]) - X[3]
      local vx = (vinf[1] + (ry * wrot[3] - rz * wrot[2])) / betm
      local vy = vinf[2] + (rz * wrot[1] - rx * wrot[3])
      local vz = vinf[3] + (rx * wrot[2] - ry * wrot[1])
      local us = vx * ex + vy * ey + vz * ez
      -- the velocity across the segment, and its force
      local ux, uy, uz = vx - us * ex, vy - us * ey, vz - us * ez
      local bx, by, bz = ux * src, uy * src, uz * src
      cd = cd + (bx * cosa + bz * sina) * 2.0 / sref
      cy = cy + by * 2.0 / sref
      cl = cl + (-bx * sina + bz * cosa) * 2.0 / sref
      fx, fy, fz = fx + bx * 2.0 / sref, fy + by * 2.0 / sref, fz + bz * 2.0 / sref
      mx = mx + (ry * bz - rz * by) * 2.0 / sref / bref
      my = my + (rz * bx - rx * bz) * 2.0 / sref / cref
      mz = mz + (rx * by - ry * bx) * 2.0 / sref / bref
      for iu = 1, 6 do
        -- AVL leaves the Prandtl-Glauert factor out of these velocities, and so do we
        local wx, wy, wz = M.unit_flow(iu, rx, ry, rz)
        local ws = wx * ex + wy * ey + wz * ez
        local qx = ux * src_u[iu] + (wx - ws * ex) * src
        local qy = uy * src_u[iu] + (wy - ws * ey) * src
        local qz = uz * src_u[iu] + (wz - ws * ez) * src
        local e = d[iu]
        e[1] = e[1] + (qx * cosa + qz * sina) * 2.0 / sref
        e[2] = e[2] + qy * 2.0 / sref
        e[3] = e[3] + (-qx * sina + qz * cosa) * 2.0 / sref
        e[4], e[5], e[6] = e[4] + qx * 2.0 / sref, e[5] + qy * 2.0 / sref, e[6] + qz * 2.0 / sref
        e[7] = e[7] + (ry * qz - rz * qy) * 2.0 / sref / bref
        e[8] = e[8] + (rz * qx - rx * qz) * 2.0 / sref / cref
        e[9] = e[9] + (rx * qy - ry * qx) * 2.0 / sref / bref
      end
    end
    local cf, cm = { fx, fy, fz }, { mx, my, mz }
    r.body[ib] = { cl = cl, cd = cd, cy = cy, cf = cf, cm = cm }
    t.cd, t.cy, t.cl = t.cd + cd, t.cy + cy, t.cl + cl
    for i = 1, 3 do t.cf[i], t.cm[i] = t.cf[i] + cf[i], t.cm[i] + cm[i] end
    for iu = 1, 6 do
      local e = d[iu]
      t.cd_q[iu], t.cy_q[iu], t.cl_q[iu] = t.cd_q[iu] + e[1], t.cy_q[iu] + e[2], t.cl_q[iu] + e[3]
      for i = 1, 3 do
        t.cf_q[i][iu] = t.cf_q[i][iu] + e[3 + i]
        t.cm_q[i][iu] = t.cm_q[i][iu] + e[6 + i]
      end
    end
  end
end

return M
