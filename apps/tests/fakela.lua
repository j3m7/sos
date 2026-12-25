-- fakela.lua: a Lua stand-in for SOS's sos.la (lu, solve, comb, mv, floats), for testing on a
-- workstation the code that runs on the board. With single = true, floats vectors hold numbers
-- rounded to single precision and every operation whose result goes to one is rounded, as the
-- firmware's are (a double operation on singles, rounded, is the single one); otherwise floats
-- are plain tables of doubles, and only the order of operations differs from AVL's.
local abs = math.abs

return function(single)
  local isf = setmetatable({}, { __mode = "k" })
  local R = single and function(x) return (string.unpack("f", string.pack("f", x))) end
    or function(x) return x end
  local la = {}

  function la.floats(n)
    local v = table.create(n)
    for i = 1, n do v[i] = 0.0 end
    isf[v] = true
    return v
  end

  -- d[l] = c1 * v1[l] + c2 * v2[l] + ..., rounded when d is floats.
  function la.comb(d, i0, i1, ...)
    local t = { ... }
    local r = isf[d] and R or function(x) return x end
    for l = i0, i1 do
      local s = r(r(t[1]) * r(t[2][l]))
      for k = 3, #t, 2 do s = r(s + r(r(t[k]) * r(t[k + 1][l]))) end
      d[l] = s
    end
  end

  -- d[i] = sum of a[i][j] * x[j], for each pair (d, x).
  function la.mv(d, a, x, i0, i1, n, ...)
    local pairs_ = { d, x, ... }
    for i = i0, i1 do
      local row = a[i]
      for p = 1, #pairs_, 2 do
        local dp, xp = pairs_[p], pairs_[p + 1]
        local r = isf[dp] and R or function(y) return y end
        local s = 0.0
        for j = 1, n do s = r(s + r(r(row[j]) * r(xp[j]))) end
        dp[i] = s
      end
    end
  end

  -- Numerical Recipes' ludcmp, rows swapped as tables; rounded when the rows are floats.
  function la.lu(a, n)
    local r = isf[a[1]] and R or function(y) return y end
    local indx, vv = {}, {}
    for i = 1, n do
      local big = 0.0
      for j = 1, n do local t = abs(a[i][j]) if t > big then big = t end end
      if big == 0.0 then return nil, "singular matrix (row " .. i .. ")" end
      vv[i] = r(1.0 / big)
    end
    for j = 1, n do
      local imax, big = j, 0.0
      for i = j, n do
        local dum = r(vv[i] * abs(a[i][j]))
        if dum >= big then imax, big = i, dum end
      end
      if imax ~= j then a[imax], a[j] = a[j], a[imax]; vv[imax] = vv[j] end
      indx[j] = imax
      local rj = a[j]
      if rj[j] == 0.0 then return nil, "singular matrix (column " .. j .. ")" end
      if j ~= n then
        local dum = r(1.0 / rj[j])
        for i = j + 1, n do
          local ri = a[i]
          local f = r(ri[j] * dum)
          ri[j] = f
          if f ~= 0.0 then for k = j + 1, n do ri[k] = r(ri[k] - r(f * rj[k])) end end
        end
      end
    end
    return indx
  end

  function la.solve(a, n, indx, b)
    local r = isf[a[1]] and R or function(y) return y end
    local ii = 0
    for i = 1, n do
      local ll = indx[i]
      local sum = r(b[ll])
      b[ll] = r(b[i])
      if ii ~= 0 then
        local ri = a[i]
        for j = ii, i - 1 do sum = r(sum - r(ri[j] * r(b[j]))) end
      elseif sum ~= 0.0 then
        ii = i
      end
      b[i] = sum
    end
    for i = n, 1, -1 do
      local ri = a[i]
      local sum = r(b[i])
      for j = i + 1, n do sum = r(sum - r(ri[j] * r(b[j]))) end
      b[i] = r(sum / ri[i])
    end
  end

  return la
end
