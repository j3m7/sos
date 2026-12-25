-- fp.lua: how fast floating-point math runs, and whether its results match the workstation's.
--
-- A viscous airfoil solver calls exp, log, sqrt and x^y for every station on every Newton
-- iteration (the boundary layer closures), and log and atan2 for every pair of panels (the panel
-- method). This times each, and checks the board's results against the workstation's:
--
--   * + - * / and sqrt are exactly rounded by IEEE 754, so a long chain of them must give the
--     same bits on any correct implementation: "exact" must say "same".
--   * exp, log, x^y, atan2, sin and cos may differ in the last bits between C libraries (newlib
--     on the board, glibc here). A difference of a few ulps is normal; a large one is not.
--   * Subnormals, infinities and NaN: some embedded double libraries flush subnormals to zero.
--
--   lua foil/bench/fp.lua [<iterations>]             -- default 200000 (about a few seconds each on SOS)
--   lua foil/bench/fp.lua ref                        -- print the reference table below (workstation)

local exp, log, sqrt, atan, sin, cos, abs = math.exp, math.log, math.sqrt, math.atan, math.sin,
                                            math.cos, math.abs
local now = (sos and sos.uptime) or os.clock

local function bits(x) return (string.unpack("<i8", string.pack("<d", x))) end

-- Lua 5.5 has no math.tanh; the solver needs one (the turbulent closures).
local function tanh(x)
  if x > 20 then return 1 elseif x < -20 then return -1 end
  local e = exp(2 * x)
  return (e - 1) / (e + 1)
end

-- The functions checked, at inputs from the ranges the solver uses.
local cases = {
  {"exp", function(x) return exp(x) end, {-20, -3.5, -0.7, 0.001, 1.3, 9.25}},
  {"log", function(x) return log(x) end, {1e-6, 0.37, 1.5, 2.718, 123.4, 9.9e5}},
  {"sqrt", function(x) return sqrt(x) end, {1e-8, 0.37, 2, 3.3, 1234.5, 7.7e9}},
  {"pow", function(p) return p[1] ^ p[2] end,
   {{0.37, 1.5}, {2.5, 0.4}, {7.1, -0.25}, {1.0001, 3.3}, {12.5, 2.5}, {0.9, 0.62}}},
  {"atan2", function(p) return atan(p[1], p[2]) end,
   {{0.1, 1}, {1, -0.3}, {-0.5, -2}, {-3, 0.01}, {1e-5, 1}, {2, 2}}},
  {"sin", function(x) return sin(x) end, {1e-4, 0.1, 1, 3, -2.2, 100}},
  {"cos", function(x) return cos(x) end, {1e-4, 0.1, 1, 3, -2.2, 100}},
  {"tanh", function(x) return tanh(x) end, {-5, -0.3, 1e-3, 0.5, 2, 9}},
}

-- A chain of exactly rounded operations, hashed. Any correct IEEE double gives the same hash.
local function exact_chain(n)
  local s, h = 12345, 0
  local function rnd()
    s = (s * 1103515245 + 12345) % 2147483648
    return s / 1073741824 - 1
  end
  local acc = 1.0
  for _ = 1, n do
    local a, b, c = rnd(), rnd(), rnd()
    acc = acc * (1 + a * 1e-3) + b / (c + 3) - sqrt(abs(a) + 0.5) * 1e-3
    h = h * 31 + bits(acc)                       -- integer arithmetic wraps
  end
  return h, acc
end

-- Reference results from a workstation (Lua 5.5.1, glibc, x86-64), as bit patterns; made with
-- "lua foil/bench/fp.lua ref".
local REF = {
  exact = 0xed01b83eeed287ad,
  cases = {
    exp = {0x3e21b48655f37267, 0x3f9eec1018e4ff66, 0x3fdfc80db9dd5542, 0x3ff0041919b7ee34, 0x400d5ab83615f8b4, 0x40c452486966778e},
    log = {0xc02ba18a998fffa0, 0xbfefd0ea24bf89b7, 0x3fd9f323ecbf984c, 0x3fefff268eee4bb0, 0x401343005f8fa3f4, 0x402b9c65484063ab},
    sqrt = {0x3f1a36e2eb1c432d, 0x3fe376ffc2b649c7, 0x3ff6a09e667f3bcd, 0x3ffd10c0e60be308, 0x404191567f40e762, 0x40f56c5a4d4ebda6},
    pow = {0x3fccced6af88aaa2, 0x3ff7154c7f1d0529, 0x3fe39a8439678ea0, 0x3ff0015a11e3570c, 0x4081436ad992f250, 0x3fedf9f93c51dc17},
    atan2 = {0x3fb983e282e2cc4d, 0x3ffdcbc9edcbd8da, 0xc0072c43f4b1650a, 0xbff9145416ba1b13, 0x3ee4f8b588e06854, 0x3fe921fb54442d18},
    sin = {0x3f1a36e2ea609cc8, 0x3fb98eaecb8bcb2c, 0x3feaed548f090cee, 0x3fc210386db6d55b, 0xbfe9df33d9aad708, 0xbfe03425b78c4db8},
    cos = {0x3feffffffd50ce24, 0x3fefd712f9a817c1, 0x3fe14a280fb5068c, 0xbfefae04be85e5d2, 0xbfe2d5004b88ad70, 0x3feb981dbf665fdf},
    tanh = {0xbfefff419668df11, 0xbfd2a4dda7d914fa, 0x3f50624d77516d35, 0x3fdd9353d7568af3, 0x3feed9505e1bc3d4, 0x3fefffffefa59d78},
  },
}

if arg[1] == "ref" then
  print("local REF = {")
  print(("  exact = 0x%016x,"):format((exact_chain(10000))))
  print("  cases = {")
  for _, c in ipairs(cases) do
    local t = {}
    for i, x in ipairs(c[3]) do t[i] = ("0x%016x"):format(bits(c[2](x))) end
    print(("    %s = {%s},"):format(c[1], table.concat(t, ", ")))
  end
  print("  },")
  print("}")
  return
end

print(("%s, %s"):format(_VERSION, sos and "on SOS" or "on a workstation"))

-- Results ----------------------------------------------------------------------------------
print()
local h = exact_chain(10000)
if REF.exact == 0 then
  print(("exact chain: 0x%016x (no reference in this copy)"):format(h))
else
  print(("exact chain: %s"):format(h == REF.exact and "same as the workstation"
    or ("DIFFERS: 0x%016x, workstation 0x%016x"):format(h, REF.exact)))
end

print(("%-6s %s"):format("", "largest difference from the workstation, in ulps"))
for _, c in ipairs(cases) do
  local ref = REF.cases[c[1]]
  if ref then
    local worst = 0
    for i, x in ipairs(c[3]) do
      local d = abs(bits(c[2](x)) - ref[i])
      if d > worst then worst = d end
    end
    print(("%-6s %d%s"):format(c[1], worst, worst > 4 and "  <- more than a few" or ""))
  end
end

local tiny = 2.2250738585072014e-308             -- the smallest normal double
local checks = {
  {"subnormal kept (tiny / 4 > 0)", tiny / 4 > 0},
  {"subnormal times 4 is tiny again", (tiny / 4) * 4 == tiny},
  {"1 / 0 is inf", 1 / 0 == math.huge},
  {"0 / 0 is NaN", (0 / 0) ~= (0 / 0)},
  {"sqrt(-1) is NaN", sqrt(-1) ~= sqrt(-1)},
  {"exp(800) is inf", exp(800) == math.huge},
  {"log(0) is -inf", log(0) == -math.huge},
}
for _, c in ipairs(checks) do print(("%-34s %s"):format(c[1], c[2] and "yes" or "NO")) end

-- Speed ------------------------------------------------------------------------------------
local k = math.tointeger(tonumber(arg[1])) or 200000

local loops = {
  {"empty loop", function(n) local s, x = 0, 0.5 for _ = 1, n do s = s + x; x = x + 1e-9 end return s end},
  {"mul-add", function(n) local s, x = 0, 0.5 for _ = 1, n do s = s * 0.999 + x; x = x + 1e-9 end return s end},
  {"divide", function(n) local s, x = 0, 0.5 for _ = 1, n do s = s + 1 / x; x = x + 1e-9 end return s end},
  {"sqrt", function(n) local s, x = 0, 0.5 for _ = 1, n do s = s + sqrt(x); x = x + 1e-9 end return s end},
  {"exp", function(n) local s, x = 0, 0.5 for _ = 1, n do s = s + exp(x); x = x + 1e-9 end return s end},
  {"log", function(n) local s, x = 0, 0.5 for _ = 1, n do s = s + log(x); x = x + 1e-9 end return s end},
  {"x^1.5", function(n) local s, x = 0, 0.5 for _ = 1, n do s = s + x ^ 1.5; x = x + 1e-9 end return s end},
  {"x^2", function(n) local s, x = 0, 0.5 for _ = 1, n do s = s + x ^ 2; x = x + 1e-9 end return s end},
  {"x*x", function(n) local s, x = 0, 0.5 for _ = 1, n do s = s + x * x; x = x + 1e-9 end return s end},
  {"atan2", function(n) local s, x = 0, 0.5 for _ = 1, n do s = s + atan(x, 1.3); x = x + 1e-9 end return s end},
  {"sin", function(n) local s, x = 0, 0.5 for _ = 1, n do s = s + sin(x); x = x + 1e-9 end return s end},
  {"tanh (Lua)", function(n) local s, x = 0, 0.5 for _ = 1, n do s = s + tanh(x); x = x + 1e-9 end return s end},
  {"call, 3 results", function(n)
    local function f(x) return x, x * 2, x * 3 end
    local s, x = 0, 0.5
    for _ = 1, n do local a, b, c = f(x); s = s + a + b + c; x = x + 1e-9 end
    return s
  end},
}

print()
print(("speed, %d iterations each (the empty loop's time taken off the others)"):format(k))
print(("%-16s %10s %12s"):format("", "total s", "us each"))
local base
for _, l in ipairs(loops) do
  local t0 = now()
  l[2](k)
  local t = now() - t0
  if not base then
    base = t
    print(("%-16s %10.3f %12.3f"):format(l[1], t, t / k * 1e6))
  else
    print(("%-16s %10.3f %12.3f"):format(l[1], t, (t - base) / k * 1e6))
  end
end
