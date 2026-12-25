-- labench.lua: how fast la's kernels run, in Lua and in sos.la, on rows that stream through
-- memory and on rows that stay in the cache. Run it as `lua -p -m 4m labench.lua [n]` (state in
-- PSRAM) and `lua labench.lua 60` (state in SRAM) to compare the two memories.

local dir = (arg and arg[0] or ""):match("^(.*)/[^/]*$") or "."
package.path = dir .. "/?.lua;" .. package.path

local n = tonumber((...)) or 161
local clock = rawget(_G, "sos") and sos.uptime or os.clock

-- la.lua twice: as the firmware gives it, and with sos hidden, so pure Lua
local saved = rawget(_G, "sos")
rawset(_G, "sos", nil)
package.loaded.la = nil
local lua_la = require("la")
rawset(_G, "sos", saved)
package.loaded.la = nil
local nat_la = require("la")
print(("n = %d, sos.la %s"):format(n, nat_la.native and "present" or "absent"))

local seed = 12345
local function rnd()
  seed = (seed * 1103515245 + 12345) % 2147483648
  return seed / 2147483648 - 0.5
end

local function test_matrix()
  local a = lua_la.matrix(n, n)
  for i = 1, n do
    local r = a[i]
    for j = 1, n do r[j] = rnd() end
    r[i] = r[i] + n
  end
  return a
end
local base = test_matrix()
local function copy()
  local a = lua_la.matrix(n, n)
  for i = 1, n do
    local r, s = a[i], base[i]
    for j = 1, n do r[j] = s[j] end
  end
  return a
end

local function report(what, t, count)
  print(("%-34s %7.2f s  %7.3f us per element"):format(what, t, t / count * 1e6))
end

local function run(name, la)
  collectgarbage()
  local a = copy()
  local t0 = clock()
  local indx = la.ludcmp(a, n)
  report(name .. " ludcmp", clock() - t0, n * n * n / 3)

  local reps = 10
  local b = la.vector(n)
  t0 = clock()
  for _ = 1, reps do
    for i = 1, n do b[i] = 1.0 end
    la.baksub(a, n, indx, b)
  end
  report(name .. " baksub x" .. reps, clock() - t0, reps * n * n)

  -- sub over all rows of a (streams through memory) and over the same two rows (cached)
  local passes = 4
  t0 = clock()
  for _ = 1, passes do
    for i = 1, n - 1 do la.sub(a[i], 1, n, 1e-9, a[i + 1]) end
  end
  report(name .. " sub, streaming rows", clock() - t0, passes * (n - 1) * n)
  local r1, r2 = a[1], a[2]
  t0 = clock()
  for _ = 1, passes do
    for _ = 1, n - 1 do la.sub(r1, 1, n, 1e-9, r2) end
  end
  report(name .. " sub, the same 2 rows", clock() - t0, passes * (n - 1) * n)

  -- the row assembly's shape: 5 terms
  t0 = clock()
  for _ = 1, passes do
    for i = 1, n - 5 do
      la.comb(a[i], 1, n, 1e-9, a[i + 1], 1e-9, a[i + 2], 1e-9, a[i + 3], 1e-9, a[i + 4], 1.0, a[i])
    end
  end
  report(name .. " comb 5 terms, streaming", clock() - t0, passes * (n - 5) * n)
  local r3, r4, r5 = a[3], a[4], a[5]
  t0 = clock()
  for _ = 1, passes do
    for _ = 1, n - 5 do
      la.comb(r1, 1, n, 1e-9, r2, 1e-9, r3, 1e-9, r4, 1e-9, r5, 1.0, r1)
    end
  end
  report(name .. " comb 5 terms, the same rows", clock() - t0, passes * (n - 5) * n)
end

-- the same on floats rows (single precision), where sos.la has them
local function run_floats()
  local la = sos.la
  local a = {}
  for i = 1, n do
    local r = la.floats(n)
    for j = 1, n do r[j] = base[i][j] end
    a[i] = r
  end
  collectgarbage()
  local t0 = clock()
  local indx = la.lu(a, n)
  report("C f ludcmp", clock() - t0, n * n * n / 3)
  local passes = 4
  t0 = clock()
  for _ = 1, passes do
    for i = 1, n - 1 do la.sub(a[i], 1, n, 1e-9, a[i + 1]) end
  end
  report("C f sub, streaming rows", clock() - t0, passes * (n - 1) * n)
  local r1, r2 = a[1], a[2]
  t0 = clock()
  for _ = 1, passes do
    for _ = 1, n - 1 do la.sub(r1, 1, n, 1e-9, r2) end
  end
  report("C f sub, the same 2 rows", clock() - t0, passes * (n - 1) * n)
  t0 = clock()
  for _ = 1, 2000 do la.sub(r1, 1, 1, 1e-9, r2) end
  report("C f sub of 1 element (per call)", clock() - t0, 2000)
  t0 = clock()
  for _ = 1, 2000 do la.sub(r1, 1, 1, 1e-9, r2, 1e-9, r1, 1e-9, r2) end
  report("C f sub, 3 pairs, 1 element", clock() - t0, 2000)
  t0 = clock()
  local x = 0.0
  for _ = 1, 2000 do x = r1[5] end
  report("floats r[i] read", clock() - t0, 2000)
end

if nat_la.native then
  if sos.la.floats then run_floats() end
  run("C  ", nat_la)
end
run("Lua", lua_la)
