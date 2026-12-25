-- boardprof.lua: where a viscous iteration's time goes on the board. NACA 4412, Re 1e6, alfa 2
-- from cold, with the time in each la kernel and in the garbage collector counted apart.
-- `lua -p -m 4m boardprof.lua [gc]`: with "stop", the collector is stopped during the iterations.

local dir = (arg and arg[0] or ""):match("^(.*)/[^/]*$") or "."
package.path = dir .. "/?.lua;" .. package.path
local clock = rawget(_G, "sos") and sos.uptime or os.clock
local mode = (...) or "normal"

local la = require("la")
local acc, cnt, elems = {}, {}, {}
local function wrap(name, nfirst)
  local f = la[name]
  acc[name], cnt[name], elems[name] = 0.0, 0, 0
  la[name] = function(...)
    local t0 = clock()
    local a, b = f(...)
    acc[name] = acc[name] + (clock() - t0)
    cnt[name] = cnt[name] + 1
    return a, b
  end
end
for _, k in ipairs({ "sub", "comb", "gather", "gdot", "baksub" }) do wrap(k) end
-- the cost of the wrapper alone
local function nop() end
local t0 = clock()
for _ = 1, 2000 do local s = clock(); nop(); local _ = clock() - s end
local wrap_cost = (clock() - t0) / 2000

local naca, panel, inviscid, viscous = require("naca"), require("panel"), require("inviscid"), require("viscous")
local x, y, n, name = naca.section("4412")
local st = inviscid.new(panel.pangen({ x = x, y = y, n = n, name = name }))
assert(inviscid.ggcalc(st))
local v = viscous.setup(st, { re = 1e6 })
v.warn = function() end
v.clock = clock
v.note = function() end

local function snapshot()
  local s = {}
  for k, a in pairs(acc) do s[k] = { a, cnt[k] } end
  return s
end
local function reset() for k in pairs(acc) do acc[k], cnt[k] = 0.0, 0 end end

print(("mode %s, wrapper %.1f us a call, sos.la %s"):format(mode, wrap_cost * 1e6, la.native and "yes" or "no"))
local first = true
local function progress(iter, rms, rmx, var, ibl, is, rlx, tb, ts, tu)
  local s = snapshot()
  reset()
  local kern, calls = 0.0, 0
  local parts = {}
  for _, k in ipairs({ "sub", "comb", "gather", "gdot" }) do
    local a, c = s[k][1], s[k][2]
    kern, calls = kern + a, calls + c
    parts[#parts + 1] = ("%s %.2f/%d"):format(k, a, c)
  end
  local kb = collectgarbage("count")
  local g0 = clock()
  if mode ~= "stop" then collectgarbage() end
  local gfull = clock() - g0
  print(("%d  build %.2f solve %.2f update %.2f  | kernels %.2f s in %d calls (wrapper %.2f): %s"):format(
    iter, tb, ts, tu, kern, calls, calls * wrap_cost, table.concat(parts, ", ")))
  print(("   %.0f KB before a full collection, which took %.2f s, %.0f KB after"):format(kb, gfull,
    collectgarbage("count")))
end

reset()
local tstart = clock()
viscous.setup(st, { re = 1e6 })
if mode == "stop" then
  -- set up first (with the collector running), then iterate without it
  viscous.alfa(st, 2 * math.pi / 180, 0, nil)
  collectgarbage()
  collectgarbage("stop")
end
local s0 = snapshot()
print(("setup kernels: baksub %.2f s in %d calls"):format(s0.baksub[1], s0.baksub[2]))
reset()
viscous.alfa(st, 2 * math.pi / 180, 6, progress)
collectgarbage("restart")
print(("total %.1f s"):format(clock() - tstart))
