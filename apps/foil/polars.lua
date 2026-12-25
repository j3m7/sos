-- polars: runs a job file of airfoil polars, as vlm's `polars` writes it (geom/DESIGN.md §15).
--   foil-polars <job file>                                 on the board (install.sh)
--   lua foil/polars.lua <job file>                         on a workstation
-- Each line is "name Re Ncrit Mach". Each polar is foil's viscous solution from 0° up in steps of
-- 0.5° until 4 points in a row fail to converge or 20°, then, the boundary layers started afresh,
-- from -0.5° down likewise to -12°; a point with a drag no airfoil has (CD past 1) counts as failed: XFOIL's polar layout, stored in the airfoil database
-- (airfoils/DESIGN.md §6) with the checksum of the airfoil's file. A polar already there is
-- skipped, so a run stopped by Ctrl-C or a reboot goes on with the ones not yet done.
do
  local dir = arg and arg[0] and arg[0]:match("^(.*)/[^/]*$") or "."
  package.path = dir .. "/?.lua;" .. dir .. "/../airfoils/?.lua;"
    .. dir .. "/../files/?.lua;" .. package.path
end
local airfoil = require("airfoil")
local files = require("fs")
local cli = require("cli")

local M = {}
M.UP, M.DOWN, M.STEP = 20, -12, 0.5

-- The job's polars: a list of {name, re, ncrit, mach}, or nil and why.
function M.parse(text)
  local out = {}
  local n = 0
  for raw in (text .. "\n"):gmatch("([^\n]*)\n") do
    n = n + 1
    local line = raw:gsub("#.*$", "")
    if line:find("%S") then
      local name, re, ncrit, mach = line:match("^%s*(%S+)%s+(%S+)%s+(%S+)%s+(%S+)%s*$")
      re, ncrit, mach = tonumber(re), tonumber(ncrit), tonumber(mach)
      if not (name and re and ncrit and mach) then
        return nil, ("line %d: not name Re Ncrit Mach"):format(n)
      end
      out[#out + 1] = {name, re, ncrit, mach}
    end
  end
  return out
end

-- Computes one polar into the database. say(text) gets the points; quiet drops foil's iterations.
-- Returns the number of points, or nil and why.
function M.polar(p, say)
  local name, re, ncrit, mach = p[1], p[2], p[3], p[4]
  local path = airfoil.polar_path(name, re, ncrit, mach)
  local text = airfoil.read(airfoil.path(name))
  if not text then return nil, name .. ": not in the airfoil database" end
  local ok, why = airfoil.mkdir(airfoil.dir() .. "/polars")
  if ok then ok, why = airfoil.mkdir(airfoil.polar_dir(name)) end
  if not ok then return nil, why end
  local part = path .. ".part"
  -- Point by point, as foil's aseq does them (25 iterations, the boundary layers carried on from
  -- the last point, a branch stopped after 4 failures in a row), but a point that "converges" to
  -- a drag no airfoil has (CD not between 0 and 1; past stall the Newton iteration can settle on
  -- one) is a failure too, left out, and the boundary layers start afresh after it.
  local setup = {"load " .. name, ("mach %.2f"):format(mach), ("visc %d"):format(math.floor(re + 0.5)),
    ("ncrit %g"):format(ncrit), "iter 25", "pacc " .. part}
  local branches = {{0, M.UP, M.STEP}, {-M.STEP, M.DOWN, -M.STEP}}
  local queue, ib, k, fails, result, bad = {}, 1, 0, 0, nil, {}
  for _, l in ipairs(setup) do queue[#queue + 1] = l end
  local function next_line()
    if #queue > 0 then return table.remove(queue, 1) end
    if result ~= nil then
      if result == "ok" then fails = 0 else fails = fails + 1 end
      if result == "absurd" then queue[#queue + 1] = "init" end
      result = nil
    end
    local b = branches[ib]
    while b do
      local a = b[1] + k * b[3]
      if fails < 4 and (b[3] > 0 and a <= b[2] + 1e-9 or b[3] < 0 and a >= b[2] - 1e-9) then
        k = k + 1
        queue[#queue + 1] = ("alfa %g"):format(a)
        return table.remove(queue, 1)
      end
      if fails >= 4 then say("  sequence stopped: 4 points in a row did not converge") end
      ib, k, fails = ib + 1, 0, 0
      b = branches[ib]
      if b then queue[#queue + 1] = "init" end
    end
    if #queue > 0 then return table.remove(queue, 1) end
    if not queue.closed then
      queue.closed = true
      return "pacc"
    end
    return nil
  end
  local errors = {}
  cli(next_line, function(t)
    local a, cd = t:match("^a = %s*(%S+).-CD = %s*(%S+)")
    if a then
      cd = tonumber(cd)
      if not cd or cd ~= cd or cd <= 0 or cd >= 1 then
        result = "absurd"
        bad[#bad + 1] = tonumber(a)
        say("  " .. t:sub(1, 60) .. "...  left out: not a drag")
      else
        result = "ok"
        say("  " .. t)
      end
    elseif t:match("^warning: not converged") then
      if result ~= "absurd" then result = "failed" end
    elseif t:match("^%S") and not t:match("^transition") and not t:match("^%(")
      and not t:match("^adding points") and not t:match("^polar .* closed") then
      errors[#errors + 1] = t
      say("  " .. t)
    end
  end, {})
  local pol = airfoil.read(part)
  if not pol then return nil, name .. ": no polar written: " .. table.concat(errors, "; ") end
  local count = 0
  local out = {}
  local body = false
  for line in (pol .. "\n"):gmatch("([^\n]*)\n") do
    out[#out + 1] = line
    if line:match("^ Calculated polar for:") then
      out[#out + 1] = " airfoil checksum " .. airfoil.checksum(text) .. "  (" .. name .. ", FNV-1a of its file)"
    end
    if body and line:find("%S") then
      local a, _, cd = line:match("^%s*(%S+)%s+(%S+)%s+(%S+)")
      cd = tonumber(cd)
      if cd and cd > 0 and cd < 1 then
        count = count + 1
      else
        out[#out] = nil
      end
    end
    if line:match("^%s*%-%-%-%-%-%-") then body = true end
  end
  while out[#out] == "" do out[#out] = nil end
  if count < 2 then return nil, name .. ": fewer than 2 points converged" end
  ok, why = airfoil.write(path, table.concat(out, "\n") .. "\n")
  if not ok then return nil, path .. ": " .. tostring(why) end
  os.remove(part)
  return count
end

-- Runs a job: each polar not in the database yet. Returns how many were made, skipped, failed.
function M.run(list, say)
  local made, skipped, failed = 0, 0, 0
  for k, p in ipairs(list) do
    local path = airfoil.polar_path(p[1], p[2], p[3], p[4])
    if airfoil.exists(path) then
      skipped = skipped + 1
    else
      say(("polar %d of %d: %s, Re %d, Ncrit %g, Mach %.2f"):format(k, #list, p[1], p[2], p[3], p[4]))
      local t0 = files.clock()
      local n, why = M.polar(p, say)
      if n then
        made = made + 1
        say(("  %d points in %.0f s: %s"):format(n, files.clock() - t0, path))
      else
        failed = failed + 1
        say("  failed: " .. why)
      end
    end
  end
  return made, skipped, failed
end

if arg and arg[0] and arg[0]:match("polars%.lua$") and not package.loaded["polars"] then
  local job = arg[1]
  if not job then print("lua polars.lua <job file>  (vlm's 'polars' writes one)") return end
  local text = files.read(job)
  if not text then print("polars: can't read " .. job) return end
  local list, why = M.parse(text)
  if not list then print("polars: " .. job .. ": " .. why) return end
  local t0 = files.clock()
  local made, skipped, failed = M.run(list, print)
  print(("%d polars made, %d already there, %d failed, in %.0f s"):format(made, skipped, failed,
    files.clock() - t0))
  return
end

return M
