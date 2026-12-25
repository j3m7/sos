-- lu.lua: how fast dense linear algebra runs, to size a 2D panel-method / viscous airfoil solver.
--
-- For each size n it builds an n x n matrix of pseudo-random numbers, factors it in place (LU with
-- partial pivoting, rows as tables), solves one right-hand side, and checks the answer against
-- the matrix built again. It prints the times, the time per multiply-add, and the memory used,
-- then estimates, from the largest size that ran, what an XFOIL-sized problem would cost.
--
--   lua foil/bench/lu.lua [<n>...]                 -- a workstation (plain Lua 5.5)
--   lua /apps/bench/lu.lua 50 100             -- SOS, state in SRAM (128 KB: n up to about 100)
--   lua -p -m 4M /apps/bench/lu.lua 100 160 200   -- SOS, state in PSRAM
--
-- Default sizes: 50 100 160 200. A size that doesn't fit stops the run there with
-- "not enough memory"; the sizes before it are still reported.

local now = (sos and sos.uptime) or os.clock
local newrow = table.create or function() return {} end

local sizes = {}
for i = 1, #arg do
  local n = math.tointeger(tonumber(arg[i]))
  if not n or n < 2 then error("a size must be a whole number from 2: " .. tostring(arg[i])) end
  sizes[#sizes + 1] = n
end
if #sizes == 0 then sizes = {50, 100, 160, 200} end

-- A small deterministic generator, so the matrix can be built again for the check.
local function generator(seed)
  local s = seed
  return function()
    s = (s * 1103515245 + 12345) % 2147483648
    return s / 1073741824 - 1                    -- in [-1, 1)
  end
end

local function build(n, seed)
  local rnd = generator(seed)
  local a = newrow(n)
  for i = 1, n do
    local r = newrow(n)
    for j = 1, n do r[j] = rnd() end
    a[i] = r
  end
  return a
end

-- LU with partial pivoting, in place. Row swaps swap the row tables; perm[k] is the original row
-- now at k. L's multipliers go below the diagonal (its unit diagonal not stored), U on and above.
local function factor(a, n)
  local perm = newrow(n)
  for i = 1, n do perm[i] = i end
  for k = 1, n do
    local p, big = k, math.abs(a[k][k])
    for i = k + 1, n do
      local v = math.abs(a[i][k])
      if v > big then p, big = i, v end
    end
    if big == 0 then return nil, "singular at column " .. k end
    if p ~= k then
      a[k], a[p] = a[p], a[k]
      perm[k], perm[p] = perm[p], perm[k]
    end
    local rk = a[k]
    local inv = 1 / rk[k]
    for i = k + 1, n do
      local ri = a[i]
      local f = ri[k] * inv
      ri[k] = f
      if f ~= 0 then
        for j = k + 1, n do ri[j] = ri[j] - f * rk[j] end
      end
    end
  end
  return perm
end

-- Solves A x = b with the factors; x and y are work rows of length n, b is left as it was.
local function solve(a, perm, n, b, x, y)
  for i = 1, n do
    local ri, s = a[i], b[perm[i]]
    for j = 1, i - 1 do s = s - ri[j] * y[j] end
    y[i] = s
  end
  for i = n, 1, -1 do
    local ri, s = a[i], y[i]
    for j = i + 1, n do s = s - ri[j] * x[j] end
    x[i] = s / ri[i]
  end
end

-- The largest |A x - b|, with A built again row by row (the factored matrix is no longer A).
local function residual(n, seed, x, b)
  local rnd, worst = generator(seed), 0
  for i = 1, n do
    local s = -b[i]
    for j = 1, n do s = s + rnd() * x[j] end
    if math.abs(s) > worst then worst = math.abs(s) end
  end
  return worst
end

local function kb() return collectgarbage("count") end

local function run(n)
  collectgarbage("collect")
  local base = kb()
  local seed = 12345 + n
  local t0 = now()
  local a = build(n, seed)
  local t_build = now() - t0
  local mem = kb() - base

  t0 = now()
  local perm, why = factor(a, n)
  local t_factor = now() - t0
  if not perm then return nil, why end

  local b, x, y = newrow(n), newrow(n), newrow(n)
  for i = 1, n do b[i] = 1 end
  local reps = 5
  t0 = now()
  for _ = 1, reps do solve(a, perm, n, b, x, y) end
  local t_solve = (now() - t0) / reps

  return {n = n, build = t_build, factor = t_factor, solve = t_solve, mem = mem,
          res = residual(n, seed, x, b)}
end

print(("%s, %s"):format(_VERSION, sos and "on SOS (time from sos.uptime)" or "on a workstation (os.clock)"))
print(("%5s %9s %10s %10s %11s %11s %9s %9s"):format(
  "n", "build s", "factor s", "solve ms", "us/fma fac", "us/fma sol", "matrix KB", "residual"))

local last
for _, n in ipairs(sizes) do
  local ok, r, why = pcall(run, n)
  if not ok then
    print(("%5d  stopped: %s"):format(n, tostring(r)))
    break
  elseif not r then
    print(("%5d  stopped: %s"):format(n, why))
    break
  end
  local fma_f = n * n * n / 3                    -- multiply-adds in the factorization
  local fma_s = n * n                            -- and in one solve
  print(("%5d %9.3f %10.3f %10.2f %11.3f %11.3f %9.1f %9.1e"):format(
    n, r.build, r.factor, r.solve * 1e3, r.factor / fma_f * 1e6, r.solve / fma_s * 1e6, r.mem, r.res))
  last = r
end

if sos and sos.mem then
  local m = sos.mem()
  local s = m and m.script
  if s then
    print(("script memory: peak %.0f KB of a %.0f KB limit"):format(s.peak / 1024, s.limit / 1024))
  end
end

if not last then return end

-- What an XFOIL-sized problem would take, from the largest size that ran. N panels, NW = N/8 + 2
-- wake points (XFOIL's choice). Inviscid: one factorization of N+1. Mass-defect influence
-- matrix: one solve per source on the body and in the wake, N+NW of them. Memory at 9 bytes a
-- number (Lua 5.5), counting the arrays of the previous answer's table.
local us_f = last.factor / (last.n ^ 3 / 3)
local us_s = last.solve / (last.n ^ 2)
print()
print(("estimates from n = %d (rough: the solver does more than these loops)"):format(last.n))
print(("%5s %4s %12s %14s %12s"):format("N", "NW", "inviscid s", "mass matrix s", "memory MB"))
for _, N in ipairs({100, 120, 160, 200}) do
  local NW = N // 8 + 2
  local M = N + NW
  local factor_s = us_f * (N + 1) ^ 3 / 3
  local dij_s = us_s * M * (N + 1) ^ 2
  local numbers = (N + 1) ^ 2 + N * M + M * M + 3 * M * M
  print(("%5d %4d %12.1f %14.1f %12.2f"):format(N, NW, factor_s, dij_s, numbers * 9 / 1048576))
end
