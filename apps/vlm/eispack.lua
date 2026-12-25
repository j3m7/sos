-- eispack.lua: eigenvalues and eigenvectors of a real matrix.
-- From EISPACK as AVL 3.52 carries it (eispack/eispack.f, public domain, Argonne National
-- Laboratory): RG and what it calls with vectors wanted: BALANC, ELMHES, ELTRAN, HQR2, BALBAK,
-- CDIV. The same operations in the same order, on tables of rows (a[i][j]).

local M = {}
local abs, sqrt, max, min = math.abs, math.sqrt, math.max, math.min

-- (ar + i ai) / (br + i bi)
local function cdiv(ar, ai, br, bi)
  local s = abs(br) + abs(bi)
  local ars, ais, brs, bis = ar / s, ai / s, br / s, bi / s
  s = brs * brs + bis * bis
  return (ars * brs + ais * bis) / s, (ais * brs - ars * bis) / s
end

-- Is row j (or, byrow false, column j) of a zero in lo..hi but for its diagonal?
local function isolated(a, j, lo, hi, byrow)
  for i = lo, hi do
    if i ~= j and (byrow and a[j][i] or not byrow and a[i][j]) ~= 0.0 then return false end
  end
  return true
end

-- BALANC's exchange: columns j and m (rows 1..l), then rows j and m (columns k..n).
local function exchange(a, n, scale, j, m, k, l)
  scale[m] = j
  if j == m then return end
  for i = 1, l do a[i][j], a[i][m] = a[i][m], a[i][j] end
  local rj, rm = a[j], a[m]
  for i = k, n do rj[i], rm[i] = rm[i], rj[i] end
end

-- BALANC: rows and columns that isolate an eigenvalue pushed to the ends, the rest scaled by
-- powers of 16. Returns low, igh.
local function balanc(a, n, scale)
  local radix, b2 = 16.0, 256.0
  local k, l = 1, n
  local found = true
  while found do
    found = false
    for j = l, 1, -1 do
      if isolated(a, j, 1, l, true) then
        exchange(a, n, scale, j, l, k, l)
        if l == 1 then return k, l end
        l, found = l - 1, true
        break
      end
    end
  end
  found = true
  while found do
    found = false
    for j = k, l do
      if isolated(a, j, k, l, false) then
        exchange(a, n, scale, j, k, k, l)
        k, found = k + 1, true
        break
      end
    end
  end
  for i = k, l do scale[i] = 1.0 end
  local noconv = true
  while noconv do
    noconv = false
    for i = k, l do
      local c, r = 0.0, 0.0
      for j = k, l do
        if j ~= i then c, r = c + abs(a[j][i]), r + abs(a[i][j]) end
      end
      if c ~= 0.0 and r ~= 0.0 then
        local g, f, s = r / radix, 1.0, c + r
        while c < g do f, c = f * radix, c * b2 end
        g = r * radix
        while c >= g do f, c = f / radix, c / b2 end
        if (c + r) / f < 0.95 * s then
          g = 1.0 / f
          scale[i] = scale[i] * f
          noconv = true
          for j = k, n do a[i][j] = a[i][j] * g end
          for j = 1, l do a[j][i] = a[j][i] * f end
        end
      end
    end
  end
  return k, l
end

-- ELMHES: to upper Hessenberg form by elimination. int[m]: the row exchanged with m.
local function elmhes(a, n, low, igh, int)
  for m = low + 1, igh - 1 do
    local x, i = 0.0, m
    for j = m, igh do
      if abs(a[j][m - 1]) > abs(x) then x, i = a[j][m - 1], j end
    end
    int[m] = i
    if i ~= m then
      for j = m - 1, n do a[i][j], a[m][j] = a[m][j], a[i][j] end
      for j = 1, igh do a[j][i], a[j][m] = a[j][m], a[j][i] end
    end
    if x ~= 0.0 then
      for ii = m + 1, igh do
        local y = a[ii][m - 1]
        if y ~= 0.0 then
          y = y / x
          a[ii][m - 1] = y
          for j = m, n do a[ii][j] = a[ii][j] - y * a[m][j] end
          for j = 1, igh do a[j][m] = a[j][m] + y * a[j][ii] end
        end
      end
    end
  end
end

-- ELTRAN: ELMHES's transformations accumulated, z.
local function eltran(a, n, low, igh, int)
  local z = {}
  for i = 1, n do
    z[i] = {}
    for j = 1, n do z[i][j] = 0.0 end
    z[i][i] = 1.0
  end
  for mp = igh - 1, low + 1, -1 do
    for i = mp + 1, igh do z[i][mp] = a[i][mp - 1] end
    local i = int[mp]
    if i ~= mp then
      for j = mp, igh do z[mp][j], z[i][j] = z[i][j], 0.0 end
      z[i][mp] = 1.0
    end
  end
  return z
end

-- One rotation or reflection of HQR2's column kind on rows i1..i2 of t: columns k, k+1 (and k+2).
local function columns(t, i1, i2, k, x, y, zz, q, r, three)
  for i = i1, i2 do
    local ti = t[i]
    if three then
      local p = x * ti[k] + y * ti[k + 1] + zz * ti[k + 2]
      ti[k] = ti[k] - p
      ti[k + 1] = ti[k + 1] - p * q
      ti[k + 2] = ti[k + 2] - p * r
    else
      local p = x * ti[k] + y * ti[k + 1]
      ti[k] = ti[k] - p
      ti[k + 1] = ti[k + 1] - p * q
    end
  end
end

-- HQR2's double QR step on rows l to en and columns m to en, from the vector (p, q, r).
local function qrstep(h, z, n, low, igh, l, m, en, p, q, r)
  local na = en - 1
  for i = m + 2, en do
    h[i][i - 2] = 0.0
    if i ~= m + 2 then h[i][i - 3] = 0.0 end
  end
  for k = m, na do
    local three = k ~= na
    local x
    if k ~= m then
      p, q, r = h[k][k - 1], h[k + 1][k - 1], three and h[k + 2][k - 1] or 0.0
      x = abs(p) + abs(q) + abs(r)
      if x ~= 0.0 then p, q, r = p / x, q / x, r / x end
    end
    if x ~= 0.0 then
      local s = sqrt(p * p + q * q + r * r)
      if p < 0.0 or 1.0 / p < 0.0 then s = -s end
      if k ~= m then
        h[k][k - 1] = -s * x
      elseif l ~= m then
        h[k][k - 1] = -h[k][k - 1]
      end
      p = p + s
      x = p / s
      local y, zz = q / s, r / s
      q, r = q / p, r / p
      local h0, h1, h2 = h[k], h[k + 1], h[k + 2]
      for j = k, n do
        if three then
          p = h0[j] + q * h1[j] + r * h2[j]
          h0[j], h1[j], h2[j] = h0[j] - p * x, h1[j] - p * y, h2[j] - p * zz
        else
          p = h0[j] + q * h1[j]
          h0[j], h1[j] = h0[j] - p * x, h1[j] - p * y
        end
      end
      columns(h, 1, min(en, k + 3), k, x, y, zz, q, r, three)
      columns(z, low, igh, k, x, y, zz, q, r, three)
    end
  end
end

-- HQR2's real pair: rows and columns na, en turned so that h is triangular there.
local function realpair(h, z, n, low, igh, na, en, p, w, wr, wi)
  local x = h[en][en]
  local zz = sqrt(abs(p * p + w))
  zz = p + ((p < 0.0 or 1.0 / p < 0.0) and -zz or zz)
  wr[na] = x + zz
  wr[en] = wr[na]
  if zz ~= 0.0 then wr[en] = x - w / zz end
  wi[na], wi[en] = 0.0, 0.0
  x = h[en][na]
  local s = abs(x) + abs(zz)
  p = x / s
  local q = zz / s
  local r = sqrt(p * p + q * q)
  p, q = p / r, q / r
  for j = na, n do
    zz = h[na][j]
    h[na][j] = q * zz + p * h[en][j]
    h[en][j] = q * h[en][j] - p * zz
  end
  for i = 1, en do
    zz = h[i][na]
    h[i][na] = q * zz + p * h[i][en]
    h[i][en] = q * h[i][en] - p * zz
  end
  for i = low, igh do
    zz = z[i][na]
    z[i][na] = q * zz + p * z[i][en]
    z[i][en] = q * z[i][en] - p * zz
  end
end

-- HQR2's first part: the eigenvalues wr + i wi, h left quasi-triangular, z accumulated. Returns
-- the norm, or nil and the index of the eigenvalue that didn't converge.
local function schur(h, z, n, low, igh, wr, wi)
  local norm, k0 = 0.0, 1
  for i = 1, n do
    for j = k0, n do norm = norm + abs(h[i][j]) end
    k0 = i
    if i < low or i > igh then wr[i], wi[i] = h[i][i], 0.0 end
  end
  local en, t, itn, its = igh, 0.0, 30 * n, 0
  while en >= low do
    local na, enm2 = en - 1, en - 2
    -- a single small sub-diagonal element
    local l = en
    while l > low do
      local s = abs(h[l - 1][l - 1]) + abs(h[l][l])
      if s == 0.0 then s = norm end
      if s + abs(h[l][l - 1]) == s then break end
      l = l - 1
    end
    local x = h[en][en]
    if l == en then
      h[en][en] = x + t
      wr[en], wi[en] = h[en][en], 0.0
      en, its = na, 0
    else
      local y, w = h[na][na], h[en][na] * h[na][en]
      if l == na then
        local p = (y - x) / 2.0
        local q = p * p + w
        h[en][en] = x + t
        h[na][na] = y + t
        if q < 0.0 then
          wr[na], wr[en] = h[en][en] + p, h[en][en] + p
          wi[na] = sqrt(abs(q))
          wi[en] = -wi[na]
        else
          realpair(h, z, n, low, igh, na, en, p, w, wr, wi)
        end
        en, its = enm2, 0
      else
        if itn == 0 then return nil, en end
        if its == 10 or its == 20 then
          t = t + x
          for i = low, en do h[i][i] = h[i][i] - x end
          local s = abs(h[en][na]) + abs(h[na][enm2])
          x = 0.75 * s
          y, w = x, -0.4375 * s * s
        end
        its, itn = its + 1, itn - 1
        -- two consecutive small sub-diagonal elements
        local m, p, q, r = enm2, nil, nil, nil
        while true do
          local zz = h[m][m]
          r = x - zz
          local s = y - zz
          p = (r * s - w) / h[m + 1][m] + h[m][m + 1]
          q = h[m + 1][m + 1] - zz - r - s
          r = h[m + 2][m + 1]
          s = abs(p) + abs(q) + abs(r)
          p, q, r = p / s, q / s, r / s
          if m == l then break end
          local tst = abs(p) * (abs(h[m - 1][m - 1]) + abs(zz) + abs(h[m + 1][m + 1]))
          if tst + abs(h[m][m - 1]) * (abs(q) + abs(r)) == tst then break end
          m = m - 1
        end
        qrstep(h, z, n, low, igh, l, m, en, p, q, r)
      end
    end
  end
  return norm
end

-- A number that norm + it just tells from norm (HQR2's stand-in for a zero divisor).
local function tiny(norm, t)
  repeat t = 0.01 * t until norm + t <= norm
  return t
end

-- HQR2's overflow control: rows i..en of the columns c1 and c2 divided by t if it is huge.
local function control(h, i, en, c1, c2, t)
  if t == 0.0 or t + 1.0 / t > t then return end
  for j = i, en do
    h[j][c1] = h[j][c1] / t
    if c2 ~= c1 then h[j][c2] = h[j][c2] / t end
  end
end

-- HQR2's back substitution for the real eigenvalue en: column en of h.
local function realvector(h, en, wr, wi, norm)
  local p, m = wr[en], en
  local zz, s = 0.0, 0.0
  h[en][en] = 1.0
  for i = en - 1, 1, -1 do
    local hi = h[i]
    local w, r = hi[i] - p, 0.0
    for j = m, en do r = r + hi[j] * h[j][en] end
    if wi[i] < 0.0 then
      zz, s = w, r
    else
      m = i
      if wi[i] == 0.0 then
        local t = w
        if t == 0.0 then t = tiny(norm, norm) end
        hi[en] = -r / t
      else
        local x, y = hi[i + 1], h[i + 1][i]
        local q = (wr[i] - p) * (wr[i] - p) + wi[i] * wi[i]
        local t = (x * s - zz * r) / q
        hi[en] = t
        if abs(x) > abs(zz) then
          h[i + 1][en] = (-r - w * t) / x
        else
          h[i + 1][en] = (-s - y * t) / zz
        end
      end
      control(h, i, en, en, en, abs(hi[en]))
    end
  end
end

-- HQR2's back substitution for the complex pair na, en: real parts in column na, imaginary in en.
local function complexvector(h, en, wr, wi, norm)
  local p, q = wr[en], wi[en]
  local na = en - 1
  local m = na
  local zz, r, s = 0.0, 0.0, 0.0
  if abs(h[en][na]) > abs(h[na][en]) then
    h[na][na] = q / h[en][na]
    h[na][en] = -(h[en][en] - p) / h[en][na]
  else
    h[na][na], h[na][en] = cdiv(0.0, -h[na][en], h[na][na] - p, q)
  end
  h[en][na], h[en][en] = 0.0, 1.0
  for i = na - 1, 1, -1 do
    local hi = h[i]
    local w, ra, sa = hi[i] - p, 0.0, 0.0
    for j = m, en do
      ra = ra + hi[j] * h[j][na]
      sa = sa + hi[j] * h[j][en]
    end
    if wi[i] < 0.0 then
      zz, r, s = w, ra, sa
    else
      m = i
      if wi[i] == 0.0 then
        hi[na], hi[en] = cdiv(-ra, -sa, w, q)
      else
        local x, y = hi[i + 1], h[i + 1][i]
        local vr = (wr[i] - p) * (wr[i] - p) + wi[i] * wi[i] - q * q
        local vi = (wr[i] - p) * 2.0 * q
        if vr == 0.0 and vi == 0.0 then
          local tst = norm * (abs(w) + abs(q) + abs(x) + abs(y) + abs(zz))
          vr = tiny(tst, tst)
        end
        hi[na], hi[en] = cdiv(x * r - zz * ra + q * sa, x * s - zz * sa - q * ra, vr, vi)
        if abs(x) > abs(zz) + abs(q) then
          h[i + 1][na] = (-ra - w * hi[na] + q * hi[en]) / x
          h[i + 1][en] = (-sa - w * hi[en] - q * hi[na]) / x
        else
          h[i + 1][na], h[i + 1][en] = cdiv(-r - y * hi[na], -s - y * hi[en], zz, q)
        end
      end
      control(h, i, en, na, en, max(abs(hi[na]), abs(hi[en])))
    end
  end
end

-- The eigenvalues wr[i] + i wi[i] of a (n by n, destroyed) and its eigenvectors z: a real
-- eigenvalue's in its column; a pair's (the positive imaginary part first) real parts in the
-- first's column and imaginary parts in the second's. Returns wr, wi, z, or nil and the index of
-- the eigenvalue that didn't converge.
function M.rg(a, n)
  local scale, int, wr, wi = {}, {}, {}, {}
  local low, igh = balanc(a, n, scale)
  elmhes(a, n, low, igh, int)
  local z = eltran(a, n, low, igh, int)
  local norm, bad = schur(a, z, n, low, igh, wr, wi)
  if not norm then return nil, bad end
  if norm ~= 0.0 then
    for en = n, 1, -1 do
      if wi[en] == 0.0 then
        realvector(a, en, wr, wi, norm)
      elseif wi[en] < 0.0 then
        complexvector(a, en, wr, wi, norm)
      end
    end
    for i = 1, n do
      if i < low or i > igh then
        for j = i, n do z[i][j] = a[i][j] end
      end
    end
    for j = n, low, -1 do
      for i = low, igh do
        local zz, zi = 0.0, z[i]
        for k = low, min(j, igh) do zz = zz + zi[k] * a[k][j] end
        zi[j] = zz
      end
    end
  end
  -- BALBAK
  if igh ~= low then
    for i = low, igh do
      for j = 1, n do z[i][j] = z[i][j] * scale[i] end
    end
  end
  for ii = 1, n do
    if ii < low or ii > igh then
      local i = ii < low and low - ii or ii
      local k = scale[i]
      if k ~= i then z[i], z[k] = z[k], z[i] end
    end
  end
  return wr, wi, z
end

return M
