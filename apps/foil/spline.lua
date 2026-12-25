-- spline.lua: cubic splines of x(s), from XFOIL's spline.f (Mark Drela, GPL-2.0-or-later).
--
-- Arrays are 1-based Lua tables. A segment joint is two successive equal s values; segspl
-- splines each segment on its own, so the derivative may jump there (a corner).

local M = {}

-- Solves a tridiagonal system in place over d[i0 .. i0+kk-1]: a diagonal, b below, c above.
-- d is replaced by the solution; a and c are destroyed.
function M.trisol(a, b, c, d, i0, kk)
  local last = i0 + kk - 1
  for k = i0 + 1, last do
    local km = k - 1
    c[km] = c[km] / a[km]
    d[km] = d[km] / a[km]
    a[k] = a[k] - b[k] * c[km]
    d[k] = d[k] - b[k] * d[km]
  end
  d[last] = d[last] / a[last]
  for k = last - 1, i0, -1 do
    d[k] = d[k] - c[k] * d[k + 1]
  end
end

-- Spline coefficients (dx/ds) for x(s) over [i0, i0+n-1]. xs1, xs2: end derivatives, or 999 for
-- zero second derivative, or -999 for zero third derivative (XFOIL's SPLIND).
function M.splind(x, xs, s, i0, n, xs1, xs2)
  local a, b, c = {}, {}, {}
  local last = i0 + n - 1
  for i = i0 + 1, last - 1 do
    local dsm = s[i] - s[i - 1]
    local dsp = s[i + 1] - s[i]
    b[i] = dsp
    a[i] = 2.0 * (dsm + dsp)
    c[i] = dsm
    xs[i] = 3.0 * ((x[i + 1] - x[i]) * dsm / dsp + (x[i] - x[i - 1]) * dsp / dsm)
  end
  if xs1 == 999 then
    a[i0], c[i0] = 2.0, 1.0
    xs[i0] = 3.0 * (x[i0 + 1] - x[i0]) / (s[i0 + 1] - s[i0])
  elseif xs1 == -999 then
    a[i0], c[i0] = 1.0, 1.0
    xs[i0] = 2.0 * (x[i0 + 1] - x[i0]) / (s[i0 + 1] - s[i0])
  else
    a[i0], c[i0] = 1.0, 0.0
    xs[i0] = xs1
  end
  if xs2 == 999 then
    b[last], a[last] = 1.0, 2.0
    xs[last] = 3.0 * (x[last] - x[last - 1]) / (s[last] - s[last - 1])
  elseif xs2 == -999 then
    b[last], a[last] = 1.0, 1.0
    xs[last] = 2.0 * (x[last] - x[last - 1]) / (s[last] - s[last - 1])
  else
    a[last], b[last] = 1.0, 0.0
    xs[last] = xs2
  end
  if n == 2 and xs1 == -999 and xs2 == -999 then
    b[last], a[last] = 1.0, 2.0
    xs[last] = 3.0 * (x[last] - x[last - 1]) / (s[last] - s[last - 1])
  end
  M.trisol(a, b, c, xs, i0, n)
end

-- Splines x(s) over 1..n with zero third derivative ends, segment by segment.
function M.segspl(x, xs, s, n)
  if s[1] == s[2] then error("segspl: first input point duplicated") end
  if s[n] == s[n - 1] then error("segspl: last input point duplicated") end
  local iseg0 = 1
  for iseg = 2, n - 2 do
    if s[iseg] == s[iseg + 1] then
      M.splind(x, xs, s, iseg0, iseg - iseg0 + 1, -999, -999)
      iseg0 = iseg + 1
    end
  end
  M.splind(x, xs, s, iseg0, n - iseg0 + 1, -999, -999)
end

-- The interval holding ss: the index i with s[i-1] <= ss < s[i] (binary search, as XFOIL).
local function interval(ss, s, n)
  local ilow, i = 1, n
  while i - ilow > 1 do
    local imid = (i + ilow) // 2
    if ss < s[imid] then i = imid else ilow = imid end
  end
  return i
end

function M.seval(ss, x, xs, s, n)
  local i = interval(ss, s, n)
  local ds = s[i] - s[i - 1]
  local t = (ss - s[i - 1]) / ds
  local cx1 = ds * xs[i - 1] - x[i] + x[i - 1]
  local cx2 = ds * xs[i] - x[i] + x[i - 1]
  return t * x[i] + (1.0 - t) * x[i - 1] + (t - t * t) * ((1.0 - t) * cx1 - t * cx2)
end

function M.deval(ss, x, xs, s, n)
  local i = interval(ss, s, n)
  local ds = s[i] - s[i - 1]
  local t = (ss - s[i - 1]) / ds
  local cx1 = ds * xs[i - 1] - x[i] + x[i - 1]
  local cx2 = ds * xs[i] - x[i] + x[i - 1]
  return (x[i] - x[i - 1] + (1.0 - 4.0 * t + 3.0 * t * t) * cx1 + t * (3.0 * t - 2.0) * cx2) / ds
end

function M.d2val(ss, x, xs, s, n)
  local i = interval(ss, s, n)
  local ds = s[i] - s[i - 1]
  local t = (ss - s[i - 1]) / ds
  local cx1 = ds * xs[i - 1] - x[i] + x[i - 1]
  local cx2 = ds * xs[i] - x[i] + x[i - 1]
  return ((6.0 * t - 4.0) * cx1 + (6.0 * t - 2.0) * cx2) / (ds * ds)
end

-- Curvature of the splined curve (x(s), y(s)) at ss.
function M.curv(ss, x, xs, y, ys, s, n)
  local i = interval(ss, s, n)
  local ds = s[i] - s[i - 1]
  local t = (ss - s[i - 1]) / ds
  local cx1 = ds * xs[i - 1] - x[i] + x[i - 1]
  local cx2 = ds * xs[i] - x[i] + x[i - 1]
  local xd = x[i] - x[i - 1] + (1.0 - 4.0 * t + 3.0 * t * t) * cx1 + t * (3.0 * t - 2.0) * cx2
  local xdd = (6.0 * t - 4.0) * cx1 + (6.0 * t - 2.0) * cx2
  local cy1 = ds * ys[i - 1] - y[i] + y[i - 1]
  local cy2 = ds * ys[i] - y[i] + y[i - 1]
  local yd = y[i] - y[i - 1] + (1.0 - 4.0 * t + 3.0 * t * t) * cy1 + t * (3.0 * t - 2.0) * cy2
  local ydd = (6.0 * t - 4.0) * cy1 + (6.0 * t - 2.0) * cy2
  local sd = math.sqrt(xd * xd + yd * yd)
  if sd < 0.001 * ds then sd = 0.001 * ds end
  return (xd * ydd - yd * xdd) / (sd * sd * sd)
end

-- Arc length array s for the points (x, y).
function M.scalc(x, y, s, n)
  s[1] = 0.0
  for i = 2, n do
    local dx, dy = x[i] - x[i - 1], y[i] - y[i - 1]
    s[i] = s[i - 1] + math.sqrt(dx * dx + dy * dy)
  end
end

-- s such that x(s) = xi, by Newton from the guess si (XFOIL's SINVRT); the guess back on failure.
function M.sinvrt(si, xi, x, xs, s, n)
  local sisav = si
  for _ = 1, 10 do
    local res = M.seval(si, x, xs, s, n) - xi
    local resp = M.deval(si, x, xs, s, n)
    local ds = -res / resp
    si = si + ds
    if math.abs(ds / (s[n] - s[1])) < 1.0e-5 then return si end
  end
  return sisav, "spline inversion failed"
end

return M
