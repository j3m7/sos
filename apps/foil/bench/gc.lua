-- gc.lua: what allocating in an inner loop costs while a large set of matrices stays alive.
--
-- A viscous airfoil solver keeps 1.5 MB or so of matrices alive for its whole run, and evaluates
-- closure relations (a handful of values and their derivatives) at every station on every Newton
-- iteration. If each evaluation returns a new table, the collector runs often, and each of its
-- cycles has the whole live set to go over: in PSRAM, slowly. This times three ways of returning
-- the values, under both of the collector's modes, first with no live set and then with one:
--
--   multiple results   return h, a, b, c           (allocates nothing)
--   new table          return {h, a, b, c}         (one table per call)
--   reused table       fills a table made once     (allocates nothing)
--
--   lua foil/bench/gc.lua [<live MB> [<calls>]]      -- defaults 1.5 and 100000
--   lua -p -m 4M /apps/bench/gc.lua             -- SOS, state in PSRAM
--   lua /apps/bench/gc.lua 0.05                 -- SOS, state in SRAM (128 KB in all)

local now = (sos and sos.uptime) or os.clock
local newrow = table.create or function() return {} end
local exp, sqrt = math.exp, math.sqrt

local live_mb = tonumber(arg[1]) or 1.5
local calls = math.tointeger(tonumber(arg[2])) or 100000

-- A stand-in for a closure relation: some arithmetic and four results.
local function closure_multi(x)
  local h = 1 + x * 0.5
  return h, exp(-h), sqrt(h), h * h
end

local function closure_table(x)
  local h = 1 + x * 0.5
  return {h, exp(-h), sqrt(h), h * h}
end

local out = {0, 0, 0, 0}
local function closure_into(x, t)
  local h = 1 + x * 0.5
  t[1], t[2], t[3], t[4] = h, exp(-h), sqrt(h), h * h
  return t
end

local workloads = {
  {"multiple results", function(n)
    local s, x = 0, 0.1
    for _ = 1, n do local a, b, c, d = closure_multi(x); s = s + a + b + c + d; x = x + 1e-7 end
    return s
  end},
  {"new table", function(n)
    local s, x = 0, 0.1
    for _ = 1, n do local t = closure_table(x); s = s + t[1] + t[2] + t[3] + t[4]; x = x + 1e-7 end
    return s
  end},
  {"reused table", function(n)
    local s, x = 0, 0.1
    for _ = 1, n do local t = closure_into(x, out); s = s + t[1] + t[2] + t[3] + t[4]; x = x + 1e-7 end
    return s
  end},
}

local live = {}
local function build_live(mb)
  local width = 200                              -- a row of 200 numbers: 1800 bytes in Lua 5.5
  local rows = math.floor(mb * 1048576 / (width * 9))
  live = newrow(rows)
  for i = 1, rows do
    local r = newrow(width)
    for j = 1, width do r[j] = i + j * 1e-3 end
    live[i] = r
  end
  return rows
end

local function pass(label)
  print()
  print(("%s (Lua's memory %.0f KB)"):format(label, collectgarbage("count")))
  print(("%-18s %14s %14s"):format("", "incremental s", "generational s"))
  for _, w in ipairs(workloads) do
    local t = {}
    for m, mode in ipairs({"incremental", "generational"}) do
      collectgarbage(mode)
      collectgarbage("collect")
      local t0 = now()
      w[2](calls)
      t[m] = now() - t0
    end
    print(("%-18s %14.3f %14.3f"):format(w[1], t[1], t[2]))
  end
  collectgarbage("incremental")
end

print(("%s, %s, %d calls a test"):format(_VERSION, sos and "on SOS" or "on a workstation", calls))
pass("no live set")

local t0 = now()
local ok, rows = pcall(build_live, live_mb)
if not ok then
  live = {}
  collectgarbage("collect")
  print()
  print(("a live set of %.2f MB didn't fit: %s"):format(live_mb, tostring(rows)))
  return
end
print()
print(("live set: %d rows of 200 numbers, built in %.2f s"):format(rows, now() - t0))
pass(("with a %.2f MB live set"):format(live_mb))

if sos and sos.mem then
  local s = sos.mem().script
  if s then print(("\nscript memory: peak %.0f KB of a %.0f KB limit"):format(s.peak / 1024, s.limit / 1024)) end
end
