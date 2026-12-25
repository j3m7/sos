-- la.lua: the dense linear algebra, in one place so a native version can replace it: SOS's
-- sos.la, where the firmware has it (see the end of this file).
--
-- Matrices are tables of rows (a[i][j]). The LU factorization pivots as XFOIL's LUDCMP does
-- (xsolve.f: partial pivoting on implicitly scaled rows, a later row winning a tie), but swaps
-- row tables instead of copying, and eliminates row by row, which suits rows as Lua tables.

local abs = math.abs
local newrow = table.create or function() return {} end

local M = {}

-- A new n by m matrix of zeros (m defaults to n).
function M.matrix(n, m)
  m = m or n
  local a = newrow(n)
  for i = 1, n do
    local r = newrow(m)
    for j = 1, m do r[j] = 0.0 end
    a[i] = r
  end
  return a
end

function M.vector(n)
  local v = newrow(n)
  for i = 1, n do v[i] = 0.0 end
  return v
end

-- Factors a (n by n) in place. indx[j] is the row swapped with row j at step j.
-- Returns indx, or nil and why for a singular matrix.
function M.ludcmp(a, n, indx)
  indx = indx or newrow(n)
  local vv = newrow(n)
  for i = 1, n do
    local r, big = a[i], 0.0
    for j = 1, n do
      local v = abs(r[j])
      if v > big then big = v end
    end
    if big == 0.0 then return nil, "singular matrix (row " .. i .. ")" end
    vv[i] = 1.0 / big
  end
  for j = 1, n do
    local imax, big = j, 0.0
    for i = j, n do
      local dum = vv[i] * abs(a[i][j])
      if dum >= big then imax, big = i, dum end
    end
    if imax ~= j then
      a[imax], a[j] = a[j], a[imax]
      vv[imax] = vv[j]
    end
    indx[j] = imax
    local rj = a[j]
    if rj[j] == 0.0 then return nil, "singular matrix (column " .. j .. ")" end
    if j ~= n then
      local dum = 1.0 / rj[j]
      for i = j + 1, n do
        local ri = a[i]
        local f = ri[j] * dum
        ri[j] = f
        if f ~= 0.0 then
          for k = j + 1, n do ri[k] = ri[k] - f * rj[k] end
        end
      end
    end
  end
  return indx
end

-- Solves with the factors from ludcmp: b (length n) is replaced by the solution (BAKSUB).
function M.baksub(a, n, indx, b)
  local ii = 0
  for i = 1, n do
    local ll = indx[i]
    local sum = b[ll]
    b[ll] = b[i]
    if ii ~= 0 then
      local ri = a[i]
      for j = ii, i - 1 do sum = sum - ri[j] * b[j] end
    elseif sum ~= 0.0 then
      ii = i
    end
    b[i] = sum
  end
  for i = n, 1, -1 do
    local ri = a[i]
    local sum = b[i]
    for j = i + 1, n do sum = sum - ri[j] * b[j] end
    b[i] = sum / ri[i]
  end
end

-- The vector operations of the viscous solver. Each is the Lua expression it documents; sos.la
-- (SOS's native version, below) gives the same bits.

-- r[l] = r[l] - t1 * m1[l], or r[l] - (t1 * m1[l] + t2 * m2[l] [+ t3 * m3[l]]), for l = i0, i1.
function M.sub(r, i0, i1, t1, m1, t2, m2, t3, m3)
  if not m2 then
    for l = i0, i1 do r[l] = r[l] - t1 * m1[l] end
  elseif not m3 then
    for l = i0, i1 do r[l] = r[l] - (t1 * m1[l] + t2 * m2[l]) end
  else
    for l = i0, i1 do r[l] = r[l] - (t1 * m1[l] + t2 * m2[l] + t3 * m3[l]) end
  end
end

-- d[l] = c1 * v1[l] + c2 * v2[l] + ... (up to 8 pairs, added from the left), for l = i0, i1.
function M.comb(d, i0, i1, c1, v1, c2, v2, ...)
  if not v2 then
    for l = i0, i1 do d[l] = c1 * v1[l] end
  elseif select("#", ...) == 0 then
    for l = i0, i1 do d[l] = c1 * v1[l] + c2 * v2[l] end
  else
    local rest = { ... }
    local nr = #rest
    for l = i0, i1 do
      local s = c1 * v1[l] + c2 * v2[l]
      for k = 1, nr, 2 do s = s + rest[k] * rest[k + 1][l] end
      d[l] = s
    end
  end
end

-- d[j] = c * w[j] * src[idx[j]] for j = 1, n.
function M.gather(d, c, w, src, idx, n)
  for j = 1, n do d[j] = c * w[j] * src[idx[j]] end
end

-- The sums over j = 1, n of c * w[j] * src[idx[j]] * x1[j] (and * x2[j]), added in order.
function M.gdot(c, w, src, idx, n, x1, x2)
  local s1, s2 = 0.0, 0.0
  if x2 then
    for j = 1, n do
      local e = c * w[j] * src[idx[j]]
      s1 = s1 + e * x1[j]
      s2 = s2 + e * x2[j]
    end
    return s1, s2
  end
  for j = 1, n do s1 = s1 + c * w[j] * src[idx[j]] * x1[j] end
  return s1
end

-- SOS's native versions, where the firmware has them: the same arithmetic in C, 20 or more
-- times faster on the board. M.native says which is in use.
-- d[k] = a[k][j], for k = i0, i1 (a column of a matrix into a vector).
function M.getcol(d, a, j, i0, i1)
  for k = i0, i1 do d[k] = a[k][j] end
end

-- a[k][j] = s[k], for k = i0, i1.
function M.setcol(a, j, s, i0, i1)
  for k = i0, i1 do a[k][j] = s[k] end
end

-- Single precision for the big matrices: a vector of n numbers that sos.la keeps in single
-- precision (4 bytes each) and computes on with the hardware's single-precision unit; without
-- sos.la, an ordinary vector. M.fmatrix is a matrix of such rows.
M.floats = M.vector
function M.fmatrix(n, m)
  m = m or n
  local a = newrow(n)
  for i = 1, n do a[i] = M.floats(m) end
  return a
end

local native = rawget(_G, "sos") and sos.la
if native then
  M.ludcmp, M.baksub = native.lu, native.solve
  M.sub, M.comb, M.gather, M.gdot = native.sub, native.comb, native.gather, native.gdot
  if native.getcol then M.getcol, M.setcol = native.getcol, native.setcol end
  -- FOIL_SINGLE: which matrices are single precision, for comparing (tests): "" for none
  local which = rawget(_G, "FOIL_SINGLE") or "dij vm"
  if native.floats and which ~= "" then
    M.floats = native.floats
    M.single = {}
    for w in which:gmatch("%a+") do M.single[w] = true end
  end
end
M.native = native and true or false
M.single = M.single or {}

-- A matrix (n by m) for one of the solver's big matrices: single precision if `name` is.
function M.big(name, n, m)
  if M.single[name] then return M.fmatrix(n, m) end
  return M.matrix(n, m)
end
function M.bigrow(name, n)
  if M.single[name] then return M.floats(n) end
  return M.vector(n)
end

return M
