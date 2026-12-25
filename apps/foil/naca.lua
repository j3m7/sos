-- naca.lua: NACA 4- and 5-digit sections, from XFOIL's naca.f (Mark Drela, GPL-2.0-or-later).
--
-- As in XFOIL, the thickness is added to the camber line vertically (not normal to it), the
-- points are bunched toward the leading and trailing edges, and the trailing edge is blunt (the
-- 0.1015 coefficient). The result runs from the trailing edge over the top to the leading edge and
-- back along the bottom: 2*nside - 1 points.

local M = {}

local NSIDE = 123                          -- XFOIL: IQX/3 with IQX = 370
local AN = 1.5                             -- trailing-edge bunching

local function stations(nside)
  local xx = {}
  local anp = AN + 1.0
  for i = 1, nside do
    local frac = (i - 1) / (nside - 1)
    if i == nside then
      xx[i] = 1.0
    else
      xx[i] = 1.0 - anp * frac * (1.0 - frac) ^ AN - (1.0 - frac) ^ anp
    end
  end
  return xx
end

local function thickness(x, t)
  return (0.29690 * math.sqrt(x) - 0.12600 * x - 0.35160 * x * x + 0.28430 * x * x * x
          - 0.10150 * x * x * x * x) * t / 0.20
end

local function assemble(xx, yt, yc, nside)
  local xb, yb = {}, {}
  local ib = 0
  for i = nside, 1, -1 do
    ib = ib + 1
    xb[ib], yb[ib] = xx[i], yc[i] + yt[i]
  end
  for i = 2, nside do
    ib = ib + 1
    xb[ib], yb[ib] = xx[i], yc[i] - yt[i]
  end
  return xb, yb, ib
end

-- The 5-digit sections' mean lines: the first three digits, then (m, k1).
local FIVE = {[210] = {0.0580, 361.4}, [220] = {0.1260, 51.64}, [230] = {0.2025, 15.957},
              [240] = {0.2900, 6.643}, [250] = {0.3910, 3.230}}

-- Builds the section named by its digits ("0012", "23012"): x, y, n and its name, or nil and why.
function M.section(digits)
  if type(digits) ~= "string" or not digits:match("^%d+$") then
    return nil, "a NACA designation is 4 or 5 digits"
  end
  local nside = NSIDE
  local xx = stations(nside)
  local yt, yc = {}, {}
  if #digits == 4 then
    local m = tonumber(digits:sub(1, 1)) / 100.0
    local p = tonumber(digits:sub(2, 2)) / 10.0
    local t = tonumber(digits:sub(3, 4)) / 100.0
    for i = 1, nside do
      local x = xx[i]
      yt[i] = thickness(x, t)
      if x < p then
        yc[i] = m / (p * p) * (2.0 * p * x - x * x)
      else
        yc[i] = m / ((1.0 - p) * (1.0 - p)) * ((1.0 - 2.0 * p) + 2.0 * p * x - x * x)
      end
    end
  elseif #digits == 5 then
    local line = FIVE[tonumber(digits:sub(1, 3))]
    if not line then return nil, "a 5-digit section's first three digits are 210, 220, ... 250" end
    local m, c = line[1], line[2]
    local t = tonumber(digits:sub(4, 5)) / 100.0
    for i = 1, nside do
      local x = xx[i]
      yt[i] = thickness(x, t)
      if x < m then
        yc[i] = (c / 6.0) * (x * x * x - 3.0 * m * x * x + m * m * (3.0 - m) * x)
      else
        yc[i] = (c / 6.0) * m * m * m * (1.0 - x)
      end
    end
  else
    return nil, "a NACA designation is 4 or 5 digits"
  end
  local xb, yb, nb = assemble(xx, yt, yc, nside)
  return xb, yb, nb, "NACA " .. digits
end

return M
