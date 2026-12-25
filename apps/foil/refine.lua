-- refine.lua: adding points to coarse airfoil coordinates, from XFOIL 6.99's GDES CADD command
-- (xgdes.f) and AREFINE (xgeom.f), Mark Drela, GPL-2.0-or-later. XFOIL's comment on AREFINE: "for
-- doubling the number of points of Eppler and Selig airfoils so that they are suitable for clean
-- interpolation using Xfoil's arc-length spline routines."
--
-- Points are added on a spline through the given points with a uniform parameter (one per
-- point, CADD's default), a third of a segment before and after each corner sharper than the
-- threshold. The given points are all kept.

local spline = require("spline")

local seval, segspl = spline.seval, spline.segspl
local abs, atan = math.abs, math.atan

local M = {}

local DTR = 3.14159 / 180.0   -- AREFINE's

-- One CADD pass: new arrays x, y, n with points added at the corners above atol degrees whose
-- new points fall within x1 .. x2 (default: the whole airfoil).
function M.cadd(x, y, n, atol, x1, x2)
  local s, xs, ys = { 0.0 }, {}, {}
  for i = 2, n do
    if x[i] == x[i - 1] and y[i] == y[i - 1] then s[i] = s[i - 1] else s[i] = s[i - 1] + 1.0 end
  end
  segspl(x, xs, s, n)
  segspl(y, ys, s, n)
  x1, x2 = x1 or -math.huge, x2 or math.huge
  local atolr = atol * DTR
  local xn, yn, k = { x[1] }, { y[1] }, 1
  for i = 2, n - 1 do
    local dxm, dym = x[i] - x[i - 1], y[i] - y[i - 1]
    local dxp, dyp = x[i + 1] - x[i], y[i + 1] - y[i]
    local crsp = dxm * dyp - dym * dxp
    local dotp = dxm * dxp + dym * dyp
    local aseg = (crsp == 0.0 and dotp == 0.0) and 0.0 or atan(crsp, dotp)
    local lref = abs(aseg) > atolr
    if lref then
      local smid = s[i] - 0.3333 * (s[i] - s[i - 1])
      local xk = seval(smid, x, xs, s, n)
      if xk >= x1 and xk <= x2 then
        k = k + 1
        xn[k], yn[k] = xk, seval(smid, y, ys, s, n)
      end
    end
    k = k + 1
    xn[k], yn[k] = x[i], y[i]
    if lref then
      local smid = s[i] + 0.3333 * (s[i + 1] - s[i])
      local xk = seval(smid, x, xs, s, n)
      if xk >= x1 and xk <= x2 then
        k = k + 1
        xn[k], yn[k] = xk, seval(smid, y, ys, s, n)
      end
    end
  end
  k = k + 1
  xn[k], yn[k] = x[n], y[n]
  return xn, yn, k
end

-- The largest turning angle between successive segments, in degrees (AREFINE's measure), and
-- where.
function M.maxturn(x, y, n)
  local amax, imax = 0.0, 1
  for i = 2, n - 1 do
    local dxm, dym = x[i] - x[i - 1], y[i] - y[i - 1]
    local dxp, dyp = x[i + 1] - x[i], y[i + 1] - y[i]
    local crsp = dxm * dyp - dym * dxp
    local dotp = dxm * dxp + dym * dyp
    local a = (crsp == 0.0 and dotp == 0.0) and 0.0 or abs(atan(crsp, dotp)) / DTR
    if a > amax then amax, imax = a, i end
  end
  return amax, imax
end

return M
