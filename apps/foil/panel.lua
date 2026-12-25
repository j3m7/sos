-- panel.lua: the buffer airfoil and its paneling, from XFOIL's xfoil.f (LOAD, PANGEN, TECALC),
-- xgeom.f (LEFIND) and xpanel.f (NCALC, APCALC). Mark Drela, GPL-2.0-or-later.
--
-- A buffer airfoil is the shape as given: {x=, y=, n=, name=}, ordered from the trailing edge
-- over the top to the leading edge and back along the bottom (counterclockwise). Paneling makes
-- the current airfoil from it: n nodes placed by curvature, with the spline, normals, panel
-- angles and trailing-edge geometry the panel method needs.

local spline = require("spline")

local seval, deval, d2val, curv = spline.seval, spline.deval, spline.d2val, spline.curv
local abs, sqrt, atan, max, min = math.abs, math.sqrt, math.atan, math.max, math.min
local PI = math.pi

local M = {}

-- Paneling parameters, XFOIL's defaults (PPAR).
M.defaults = {
  npan = 160,         -- number of panel nodes
  cvpar = 1.0,        -- panel bunching toward curvature
  cterat = 0.15,      -- TE/LE panel density ratio
  ctrrat = 0.2,       -- refined-area/LE panel density ratio
  xsref1 = 1.0, xsref2 = 1.0,   -- top side refined area x/c limits
  xpref1 = 1.0, xpref2 = 1.0,   -- bottom side refined area x/c limits
}

-- Reads airfoil coordinates from text: an optional name line, then "x y" lines. Points in
-- clockwise order are reversed. Returns a buffer airfoil, or nil and why.
function M.parse(text, fallback_name)
  local x, y, name = {}, {}, nil
  local lineno = 0
  for raw in (text .. "\n"):gmatch("([^\n]*)\n") do
    lineno = lineno + 1
    local line = raw:gsub("\r$", "")
    if not line:match("^%s*$") and not line:match("^%s*#") then
      local a, b = line:match("^%s*(%S+)[%s,]+(%S+)%s*$")
      local xa, yb = tonumber(a), tonumber(b)
      if xa and yb then
        x[#x + 1], y[#y + 1] = xa, yb
      elseif #x == 0 and not name then
        name = line:match("^%s*(.-)%s*$")
      else
        return nil, ("line %d: not an x y pair: %s"):format(lineno, line)
      end
    end
  end
  local n = #x
  if n < 5 then return nil, "fewer than 5 points" end
  local area = 0.0
  for i = 1, n do
    local ip = i == n and 1 or i + 1
    area = area + 0.5 * (y[i] + y[ip]) * (x[i] - x[ip])
  end
  if area < 0.0 then
    for i = 1, n // 2 do
      local j = n - i + 1
      x[i], x[j] = x[j], x[i]
      y[i], y[j] = y[j], y[i]
    end
  end
  return {x = x, y = y, n = n, name = name or fallback_name or "airfoil"}
end

-- Leading edge arc length: where the tangent is normal to the chord line to the TE (LEFIND).
function M.lefind(x, xp, y, yp, s, n)
  local dseps = (s[n] - s[1]) * 1.0e-5
  local xte = 0.5 * (x[1] + x[n])
  local yte = 0.5 * (y[1] + y[n])
  local i = n - 1                              -- where Fortran's DO leaves it when nothing matches
  for k = 3, n - 2 do
    local dotp = (x[k] - xte) * (x[k + 1] - x[k]) + (y[k] - yte) * (y[k + 1] - y[k])
    if dotp < 0.0 then i = k break end
  end
  local sle = s[i]
  if s[i] == s[i - 1] then return sle end      -- sharp leading edge
  for _ = 1, 50 do
    local xle = seval(sle, x, xp, s, n)
    local yle = seval(sle, y, yp, s, n)
    local dxds = deval(sle, x, xp, s, n)
    local dyds = deval(sle, y, yp, s, n)
    local dxdd = d2val(sle, x, xp, s, n)
    local dydd = d2val(sle, y, yp, s, n)
    local xchord, ychord = xle - xte, yle - yte
    local res = xchord * dxds + ychord * dyds
    local ress = dxds * dxds + dyds * dyds + xchord * dxdd + ychord * dydd
    local dsle = -res / ress
    local lim = 0.02 * abs(xchord + ychord)
    dsle = min(max(dsle, -lim), lim)
    sle = sle + dsle
    if abs(dsle) < dseps then return sle end
  end
  return s[i], "leading edge not found"
end

-- Unit normals at the nodes (NCALC), averaged at corners.
local function ncalc(x, y, s, n, xn, yn)
  spline.segspl(x, xn, s, n)
  spline.segspl(y, yn, s, n)
  for i = 1, n do
    local sx, sy = yn[i], -xn[i]
    local smod = sqrt(sx * sx + sy * sy)
    if smod == 0.0 then
      xn[i], yn[i] = -1.0, 0.0
    else
      xn[i], yn[i] = sx / smod, sy / smod
    end
  end
  for i = 1, n - 1 do
    if s[i] == s[i + 1] then
      local sx = 0.5 * (xn[i] + xn[i + 1])
      local sy = 0.5 * (yn[i] + yn[i + 1])
      local smod = sqrt(sx * sx + sy * sy)
      if smod == 0.0 then
        xn[i], yn[i], xn[i + 1], yn[i + 1] = -1.0, 0.0, -1.0, 0.0
      else
        xn[i], yn[i], xn[i + 1], yn[i + 1] = sx / smod, sy / smod, sx / smod, sy / smod
      end
    end
  end
end

-- Trailing-edge geometry (TECALC's geometric part): gap, sharpness, the scs/sds projections.
local function tegeom(f)
  local x, y, xp, yp, n = f.x, f.y, f.xp, f.yp, f.n
  local dxte, dyte = x[1] - x[n], y[1] - y[n]
  local dxs = 0.5 * (-xp[1] + xp[n])
  local dys = 0.5 * (-yp[1] + yp[n])
  f.ante = dxs * dyte - dys * dxte
  f.aste = dxs * dxte + dys * dyte
  f.dste = sqrt(dxte * dxte + dyte * dyte)
  f.sharp = f.dste < 0.0001 * f.chord
  if f.sharp then
    f.scs, f.sds = 1.0, 0.0
  else
    f.scs, f.sds = f.ante / f.dste, f.aste / f.dste
  end
end

-- Panel angles (APCALC).
local function apcalc(f)
  local x, y, n, ap = f.x, f.y, f.n, f.apanel
  for i = 1, n - 1 do
    local sx, sy = x[i + 1] - x[i], y[i + 1] - y[i]
    if sx == 0.0 and sy == 0.0 then
      ap[i] = atan(-f.ny[i], -f.nx[i])
    else
      ap[i] = atan(sx, -sy)
    end
  end
  if f.sharp then
    ap[n] = PI
  else
    local sx, sy = x[1] - x[n], y[1] - y[n]
    ap[n] = atan(-sx, sy) + PI
  end
end

-- The current airfoil from its nodes: spline, LE, chord, TE geometry, normals, panel angles.
local function finish(x, y, s, n, name)
  local f = {x = x, y = y, s = s, n = n, xp = {}, yp = {}, nx = {}, ny = {}, apanel = {},
             name = name}
  spline.scalc(x, y, s, n)
  spline.segspl(x, f.xp, s, n)
  spline.segspl(y, f.yp, s, n)
  ncalc(x, y, s, n, f.nx, f.ny)
  f.sle = M.lefind(x, f.xp, y, f.yp, s, n)
  f.xle = seval(f.sle, x, f.xp, s, n)
  f.yle = seval(f.sle, y, f.yp, s, n)
  f.xte = 0.5 * (x[1] + x[n])
  f.yte = 0.5 * (y[1] + y[n])
  f.chord = sqrt((f.xte - f.xle) ^ 2 + (f.yte - f.yle) ^ 2)
  tegeom(f)
  apcalc(f)
  return f
end

-- Panels the buffer airfoil b (PANGEN). p: paneling parameters (M.defaults if nil).
-- Returns the current airfoil: {x, y, s, xp, yp, n, nx, ny, apanel, sle, xle, yle, xte, yte,
-- chord, sharp, ante, aste, dste, scs, sds, name}, and a warning if the paneling didn't converge.
function M.pangen(b, p)
  p = p or M.defaults
  local nb, xb, yb = b.n, b.x, b.y
  local sb, xbp, ybp = {}, {}, {}
  local ipfac = 5
  local n = p.npan
  spline.scalc(xb, yb, sb, nb)
  spline.segspl(xb, xbp, sb, nb)
  spline.segspl(yb, ybp, sb, nb)
  local sbref = 0.5 * (sb[nb] - sb[1])

  local w1, w2, w3, w4, w5, w6 = {}, {}, {}, {}, {}, {}
  for i = 1, nb do
    w5[i] = abs(curv(sb[i], xb, xbp, yb, ybp, sb, nb)) * sbref
  end

  local sble = M.lefind(xb, xbp, yb, ybp, sb, nb)
  local cvle = abs(curv(sble, xb, xbp, yb, ybp, sb, nb)) * sbref

  local ible = 0
  for i = 1, nb - 1 do
    if sble == sb[i] and sble == sb[i + 1] then ible = i break end
  end

  local xble = seval(sble, xb, xbp, sb, nb)
  local yble = seval(sble, yb, ybp, sb, nb)
  local xbte = 0.5 * (xb[1] + xb[nb])
  local ybte = 0.5 * (yb[1] + yb[nb])
  local chbsq = (xbte - xble) ^ 2 + (ybte - yble) ^ 2

  -- average curvature over 2*nk+1 points around the LE
  local nk = 3
  local cvsum = 0.0
  for k = -nk, nk do
    local frac = k / nk
    local sbk = sble + frac * sbref / max(cvle, 20.0)
    cvsum = cvsum + abs(curv(sbk, xb, xbp, yb, ybp, sb, nb)) * sbref
  end
  local cvavg = cvsum / (2 * nk + 1)
  if ible ~= 0 then cvavg = 10.0 end

  local cc = 6.0 * p.cvpar
  local cvte = cvavg * p.cterat
  w5[1], w5[nb] = cvte, cvte

  -- smoothing length: 1 / averaged LE curvature, at most 5% chord, at least 1/4 average spacing
  local smool = max(1.0 / max(cvavg, 20.0), 0.25 / (p.npan // 2))
  local smoosq = (smool * sbref) ^ 2

  w2[1], w3[1] = 1.0, 0.0
  for i = 2, nb - 1 do
    local dsm = sb[i] - sb[i - 1]
    local dsp = sb[i + 1] - sb[i]
    local dso = 0.5 * (sb[i + 1] - sb[i - 1])
    if dsm == 0.0 or dsp == 0.0 then
      w1[i], w2[i], w3[i] = 0.0, 1.0, 0.0
    else
      w1[i] = smoosq * (-1.0 / dsm) / dso
      w2[i] = smoosq * (1.0 / dsp + 1.0 / dsm) / dso + 1.0
      w3[i] = smoosq * (-1.0 / dsp) / dso
    end
  end
  w1[nb], w2[nb] = 0.0, 1.0

  -- fix the curvature at the LE point
  for i = 2, nb - 1 do
    if sb[i] == sble or i == ible or i == ible + 1 then
      w1[i], w2[i], w3[i], w5[i] = 0.0, 1.0, 0.0, cvle
    elseif sb[i - 1] < sble and sb[i] > sble then
      local dsm = sb[i - 1] - sb[i - 2]
      local dsp = sble - sb[i - 1]
      local dso = 0.5 * (sble - sb[i - 2])
      w1[i - 1] = smoosq * (-1.0 / dsm) / dso
      w2[i - 1] = smoosq * (1.0 / dsp + 1.0 / dsm) / dso + 1.0
      w3[i - 1] = 0.0
      w5[i - 1] = w5[i - 1] + smoosq * cvle / (dsp * dso)
      dsm = sb[i] - sble
      dsp = sb[i + 1] - sb[i]
      dso = 0.5 * (sb[i + 1] - sble)
      w1[i] = 0.0
      w2[i] = smoosq * (1.0 / dsp + 1.0 / dsm) / dso + 1.0
      w3[i] = smoosq * (-1.0 / dsp) / dso
      w5[i] = w5[i] + smoosq * cvle / (dsm * dso)
      break
    end
  end

  -- artificial curvature in the refined areas
  for i = 2, nb - 1 do
    local xoc = ((xb[i] - xble) * (xbte - xble) + (yb[i] - yble) * (ybte - yble)) / chbsq
    local lo, hi
    if sb[i] < sble then lo, hi = p.xsref1, p.xsref2 else lo, hi = p.xpref1, p.xpref2 end
    if xoc > lo and xoc < hi then
      w1[i], w2[i], w3[i], w5[i] = 0.0, 1.0, 0.0, cvle * p.ctrrat
    end
  end

  if ible == 0 then
    spline.trisol(w2, w1, w3, w5, 1, nb)
  else
    spline.trisol(w2, w1, w3, w5, 1, ible)
    spline.trisol(w2, w1, w3, w5, ible + 1, nb - ible)
  end

  local cvmax = 0.0
  for i = 1, nb do cvmax = max(cvmax, abs(w5[i])) end
  for i = 1, nb do w5[i] = w5[i] / cvmax end
  spline.segspl(w5, w6, sb, nb)

  -- initial node positions, uniform in s, ipfac times as many as asked for
  local nn = ipfac * (n - 1) + 1
  local rdste = 0.667
  local rtf = (rdste - 1.0) * 2.0 + 1.0
  local snew = {}
  local nn1
  if ible == 0 then
    local dsavg = (sb[nb] - sb[1]) / ((nn - 3) + 2.0 * rtf)
    snew[1] = sb[1]
    for i = 2, nn - 1 do snew[i] = sb[1] + dsavg * ((i - 2) + rtf) end
    snew[nn] = sb[nb]
  else
    local nfrac1 = (n * ible) // nb
    nn1 = ipfac * (nfrac1 - 1) + 1
    local dsavg1 = (sble - sb[1]) / ((nn1 - 2) + rtf)
    snew[1] = sb[1]
    for i = 2, nn1 do snew[i] = sb[1] + dsavg1 * ((i - 2) + rtf) end
    local nn2 = nn - nn1 + 1
    local dsavg2 = (sb[nb] - sble) / ((nn2 - 2) + rtf)
    for i = 2, nn2 - 1 do snew[i - 1 + nn1] = sble + dsavg2 * ((i - 2) + rtf) end
    snew[nn] = sb[nb]
  end

  -- Newton iteration for the node positions: (1 + cc*curv)*ds equal on both sides of a node
  local warning = "paneling convergence failed"
  for _ = 1, 20 do
    local cv1 = seval(snew[1], w5, w6, sb, nb)
    local cv2 = seval(snew[2], w5, w6, sb, nb)
    local cvs1 = deval(snew[1], w5, w6, sb, nb)
    local cvs2 = deval(snew[2], w5, w6, sb, nb)
    local cavm = sqrt(cv1 * cv1 + cv2 * cv2)
    local cavm_s1, cavm_s2
    if cavm == 0.0 then
      cavm_s1, cavm_s2 = 0.0, 0.0
    else
      cavm_s1, cavm_s2 = cvs1 * cv1 / cavm, cvs2 * cv2 / cavm
    end
    for i = 2, nn - 1 do
      local dsm = snew[i] - snew[i - 1]
      local dsp = snew[i] - snew[i + 1]
      local cv3 = seval(snew[i + 1], w5, w6, sb, nb)
      local cvs3 = deval(snew[i + 1], w5, w6, sb, nb)
      local cavp = sqrt(cv3 * cv3 + cv2 * cv2)
      local cavp_s2, cavp_s3
      if cavp == 0.0 then
        cavp_s2, cavp_s3 = 0.0, 0.0
      else
        cavp_s2, cavp_s3 = cvs2 * cv2 / cavp, cvs3 * cv3 / cavp
      end
      local fm = cc * cavm + 1.0
      local fp = cc * cavp + 1.0
      local rez = dsp * fp + dsm * fm
      w1[i] = -fm + cc * dsm * cavm_s1
      w2[i] = fp + fm + cc * (dsp * cavp_s2 + dsm * cavm_s2)
      w3[i] = -fp + cc * dsp * cavp_s3
      w4[i] = -rez
      cv2, cvs2 = cv3, cvs3
      cavm, cavm_s1, cavm_s2 = cavp, cavp_s2, cavp_s3
    end
    w2[1], w3[1], w4[1] = 1.0, 0.0, 0.0
    w1[nn], w2[nn], w4[nn] = 0.0, 1.0, 0.0
    if rtf ~= 1.0 then
      local i = 2
      local dm, dp = snew[i] - snew[i - 1], snew[i] - snew[i + 1]
      w4[i] = -(dm + rtf * dp)
      w1[i], w2[i], w3[i] = -1.0, 1.0 + rtf, -rtf
      i = nn - 1
      dm, dp = snew[i] - snew[i - 1], snew[i] - snew[i + 1]
      w4[i] = -(dp + rtf * dm)
      w3[i], w2[i], w1[i] = -1.0, 1.0 + rtf, -rtf
    end
    if ible ~= 0 then
      local i = nn1
      w1[i], w2[i], w3[i], w4[i] = 0.0, 1.0, 0.0, sble - snew[i]
    end
    spline.trisol(w2, w1, w3, w4, 1, nn)

    local rlx, dmax = 1.0, 0.0
    for i = 1, nn - 1 do
      local ds = snew[i + 1] - snew[i]
      local dds = w4[i + 1] - w4[i]
      local dsrat = 1.0 + rlx * dds / ds
      if dsrat > 4.0 then rlx = (4.0 - 1.0) * ds / dds end
      if dsrat < 0.2 then rlx = (0.2 - 1.0) * ds / dds end
      dmax = max(abs(w4[i]), dmax)
    end
    for i = 2, nn - 1 do snew[i] = snew[i] + rlx * w4[i] end
    if abs(dmax) < 1.0e-3 then warning = nil break end
  end

  local x, y, s = {}, {}, {}
  for i = 1, n do
    local ind = ipfac * (i - 1) + 1
    s[i] = snew[ind]
    x[i] = seval(snew[ind], xb, xbp, sb, nb)
    y[i] = seval(snew[ind], yb, ybp, sb, nb)
  end

  -- corners (doubled buffer points) get a node of their own
  for ib = 1, nb - 1 do
    if sb[ib] == sb[ib + 1] then
      local sbcorn = sb[ib]
      for i = 1, n do
        if s[i] > sbcorn then
          for j = n, i, -1 do x[j + 1], y[j + 1], s[j + 1] = x[j], y[j], s[j] end
          n = n + 1
          x[i], y[i], s[i] = xb[ib], yb[ib], sbcorn
          local im, ip = i - 1, i + 1
          if im - 1 >= 1 then
            local sm = s[im - 1]
            sm = 0.5 * (s[i] + sm)
            s[im], x[im], y[im] = sm, seval(sm, xb, xbp, sb, nb), seval(sm, yb, ybp, sb, nb)
          end
          if ip + 1 <= n then
            local sp = s[ip + 1]
            sp = 0.5 * (s[i] + sp)
            s[ip], x[ip], y[ip] = sp, seval(sp, xb, xbp, sb, nb), seval(sp, yb, ybp, sb, nb)
          end
          break
        end
      end
    end
  end

  return finish(x, y, s, n, b.name), warning
end

-- Makes the current airfoil from the buffer's own points, without repaneling (ABCOPY), as XFOIL
-- does after LOAD. Successive identical points are dropped.
function M.copy(b)
  local x, y, n = {}, {}, b.n
  for i = 1, n do x[i], y[i] = b.x[i], b.y[i] end
  local i = 1
  repeat
    i = i + 1
    if x[i - 1] == x[i] and y[i - 1] == y[i] then
      for j = i, n - 1 do x[j], y[j] = x[j + 1], y[j + 1] end
      x[n], y[n] = nil, nil
      n = n - 1
    end
  until i >= n
  return finish(x, y, {}, n, b.name)
end

-- The largest corner angle between successive panels, in degrees, and where (CANG). Over about
-- 40 degrees the points are too coarse for the panel method: repanel.
function M.cang(x, y, n)
  local amax, imax = 0.0, 1
  for i = 2, n - 1 do
    local dx1, dy1 = x[i] - x[i - 1], y[i] - y[i - 1]
    local dx2, dy2 = x[i] - x[i + 1], y[i] - y[i + 1]
    if dx1 == 0.0 and dy1 == 0.0 then dx1, dy1 = x[i] - x[i - 2], y[i] - y[i - 2] end
    if dx2 == 0.0 and dy2 == 0.0 then dx2, dy2 = x[i] - x[i + 2], y[i] - y[i + 2] end
    local crossp = (dx2 * dy1 - dy2 * dx1) / sqrt((dx1 * dx1 + dy1 * dy1) * (dx2 * dx2 + dy2 * dy2))
    local angl = math.asin(crossp) * (180.0 / 3.1415926)
    if abs(angl) > abs(amax) then amax, imax = angl, i end
  end
  return amax, imax
end

return M
