-- airfoil.lua: the shared airfoil database (airfoils/DESIGN.md). The only code that knows where
-- the database is and what its files look like. On the board it is the user's
-- ~/airfoils (/var/airfoils for a script with no user, as root's are); on a workstation it is
-- $SOS_AIRFOILS, else ~/.local/share/airfoils.
--
-- An entry is <name>.dat in Selig format: an optional name line, "#" comment lines, then x y from
-- the trailing edge over the upper surface to the leading edge and back along the lower surface.
-- Entries never change once imported; import refuses a name taken by a different file unless
-- asked to replace it.

local M = {}

local files = require("fs")
local read, write, append, exists, mkdir = files.read, files.write, files.append, files.exists, files.mkdir

-- The database's directory: M.dir() unless set with M.setdir (tests).
local dbdir
function M.dir()
  if dbdir then return dbdir end
  if rawget(_G, "sos") then
    -- SOS puts a user's /home/<name>/lib on their scripts' package.path: it tells whose this is.
    local home = package.path:match("(/home/[^/;]+)/lib/%?%.lua")
    return (home or "/var") .. "/airfoils"
  end
  local env = os.getenv("SOS_AIRFOILS")
  if env and env ~= "" then return env end
  return (os.getenv("HOME") or ".") .. "/.local/share/airfoils"
end
function M.setdir(path) dbdir = path end

-- Names ----------------------------------------------------------------------------------------

-- Built in, generated and never stored: NACA 4- and 5-digit sections, and `flat`, a flat plate
-- (no camber, no thickness) for the geometry.
function M.builtin(name)
  return name == "flat" or name:match("^naca%d%d%d%d%d?$") ~= nil
end

-- A database name from a given one (lower case), or nil and why.
function M.name(given)
  if type(given) ~= "string" or given == "" then return nil, "no name" end
  local name = given:lower()
  if not name:match("^[a-z0-9._-]+$") then
    return nil, "a name is letters, digits, '.', '_' and '-': " .. given
  end
  if name:match("^%.") then return nil, "a name can't start with '.': " .. given end
  if M.builtin(name) then return nil, name .. " is a built-in name" end
  return name
end

function M.path(name) return M.dir() .. "/" .. name .. ".dat" end

-- Reading coordinates ----------------------------------------------------------------------------

-- Parses airfoil text: {name=, x=, y=, n=, lednicer=}, or nil and why. Accepts Selig and
-- Lednicer layouts; Lednicer is returned converted to Selig order.
function M.parse(text)
  local name, nums, lineno = nil, {}, 0
  for raw in (text .. "\n"):gmatch("([^\n]*)\n") do
    lineno = lineno + 1
    local line = raw:gsub("\r$", "")
    if not line:match("^%s*$") and not line:match("^%s*#") then
      local a, b = line:match("^%s*(%S+)[%s,]+(%S+)%s*$")
      local xa, yb = tonumber(a), tonumber(b)
      if xa and yb then
        nums[#nums + 1] = {xa, yb}
      elseif #nums == 0 and not name then
        name = line:match("^%s*(.-)%s*$")
      else
        return nil, ("line %d: not an x y pair: %s"):format(lineno, line)
      end
    end
  end
  local x, y = {}, {}
  local first = nums[1]
  local lednicer = first and first[1] >= 2 and first[2] >= 2
    and math.tointeger(first[1]) and math.tointeger(first[2])
  if lednicer then
    -- Upper surface from the leading edge to the trailing edge, then the lower surface the same way.
    local nu, nl = math.tointeger(first[1]), math.tointeger(first[2])
    if #nums ~= 1 + nu + nl then
      return nil, ("Lednicer counts %d and %d, but %d points"):format(nu, nl, #nums - 1)
    end
    for i = 1 + nu, 2, -1 do x[#x + 1], y[#y + 1] = nums[i][1], nums[i][2] end
    local start = 2 + nu
    if nums[start][1] == nums[2][1] and nums[start][2] == nums[2][2] then start = start + 1 end
    for i = start, #nums do x[#x + 1], y[#y + 1] = nums[i][1], nums[i][2] end
  else
    for i = 1, #nums do x[i], y[i] = nums[i][1], nums[i][2] end
  end
  return {name = name, x = x, y = y, n = #x, lednicer = lednicer and true or false}
end

-- Whether the points are one airfoil in Selig order: nil if so, else why.
function M.check(a)
  local x, y, n = a.x, a.y, a.n
  if n < 5 then return "fewer than 5 points" end
  local ile, xmin, xmax = 1, x[1], x[1]
  for i = 2, n do
    if x[i] < xmin then xmin, ile = x[i], i end
    if x[i] > xmax then xmax = x[i] end
  end
  if xmax - xmin <= 0.0 then return "no chord" end
  if ile == 1 or ile == n then return "the leading edge is at an end: not an airfoil in Selig order" end
  local half = xmin + 0.5 * (xmax - xmin)
  if x[1] < half or x[n] < half then
    return "the first and last points are not at the trailing edge: not one airfoil in Selig order"
  end
  local area = 0.0
  for i = 1, n do
    local ip = i == n and 1 or i + 1
    area = area + 0.5 * (y[i] + y[ip]) * (x[i] - x[ip])
  end
  if area <= 0.0 then return "the points go clockwise (lower surface first): not in Selig order" end
  return nil
end

-- Selig text for an airfoil converted from Lednicer, keeping the name and comment lines.
local function selig_text(text, a, name)
  local out = { a.name or name }
  for raw in (text .. "\n"):gmatch("([^\n]*)\n") do
    local line = raw:gsub("\r$", "")
    if line:match("^%s*#") then out[#out + 1] = line end
  end
  for i = 1, a.n do out[#out + 1] = ("%.6f %.6f"):format(a.x[i], a.y[i]) end
  return table.concat(out, "\n") .. "\n"
end

-- The database -----------------------------------------------------------------------------------

-- An entry's coordinates: {name=, x=, y=, n=}, or nil and why.
function M.load(name)
  local key, why = M.name(name)
  if not key then
    local key = tostring(name):lower()
    if key == "flat" then return nil, "flat: a flat plate, which has no coordinates" end
    if M.builtin(key) then
      return nil, name .. ": NACA sections are generated by foil's naca.lua (not yet through this module)"
    end
    return nil, why
  end
  local text, err = read(M.path(key))
  if not text then return nil, key .. ": not in the database (" .. M.dir() .. ")" end
  local a, perr = M.parse(text)
  if not a then return nil, key .. ": " .. perr end
  a.name = a.name or key
  return a
end

-- The names in the database, sorted, matching the Lua pattern if given.
function M.list(pattern)
  return files.names(M.dir(), function(file)
    local stem = file:match("^(.+)%.dat$")
    return stem and (not pattern or stem:match(pattern)) and stem
  end) or {}
end

local made   -- the directory made already, so a seed of 1,600 files makes it once

-- Imports airfoil text under a name. opts.replace overwrites a different entry of that name.
-- Returns the outcome ("imported", "unchanged", "replaced") and the name, or nil and why.
function M.import(text, given, opts)
  opts = opts or {}
  local name, why = M.name(given)
  if not name then return nil, why end
  local a, perr = M.parse(text)
  if not a then return nil, perr end
  local bad = M.check(a)
  if bad then return nil, bad end
  local stored = a.lednicer and selig_text(text, a, name) or text
  local path = M.path(name)
  local outcome = "imported"
  if exists(path) then
    if read(path) == stored then return "unchanged", name end
    if not opts.replace then
      return nil, name .. " is in the database with other coordinates (replace it on purpose with --replace)"
    end
    outcome = "replaced"
    M.forget(name)
  end
  if made ~= M.dir() then
    local ok, merr = mkdir(M.dir())
    if not ok then return nil, merr end
    made = M.dir()
  end
  local ok, merr = write(path, stored)
  if not ok then return nil, path .. ": " .. tostring(merr) end
  return outcome, name
end

-- Quality report ------------------------------------------------------------------------------
--
-- quality.txt in the database: one line an entry, "<name> <points> <corner160> <corner240>",
-- the largest panel corner angle (degrees) after foil's paneling at 160 nodes and, when that is
-- over XFOIL's 40, at 240 ("-" if not needed). Measured by import.lua, which has foil's paneling.

M.CORNER_LIMIT = 40.0   -- XFOIL's ANGTOL: above it, LOAD warns of a poor distribution

local function quality_path() return M.dir() .. "/quality.txt" end

-- Every entry's record: name -> {points=, c160=, c240=} (c240 nil if not measured).
function M.quality()
  local q = {}
  local text = read(quality_path())
  if not text then return q end
  for line in text:gmatch("[^\n]+") do
    local name, pts, c160, c240 = line:match("^(%S+)%s+(%d+)%s+(%S+)%s+(%S+)")
    if name then
      q[name] = { points = tonumber(pts), c160 = tonumber(c160), c240 = tonumber(c240) }
    end
  end
  return q
end

-- Whether an entry still needs attention: over the limit at 240 nodes too.
function M.poor(rec)
  return rec ~= nil and rec.c160 > M.CORNER_LIMIT and (rec.c240 == nil or rec.c240 > M.CORNER_LIMIT)
end

local function quality_line(name, rec)
  return ("%s %d %.1f %s\n"):format(name, rec.points, rec.c160,
    rec.c240 and ("%.1f"):format(rec.c240) or "-")
end

-- Records an entry's quality in q (from M.quality()) and in the file: appended for a new entry,
-- the file rewritten for one already recorded.
function M.set_quality(q, name, rec)
  local path = quality_path()
  if not q[name] then
    q[name] = rec
    return append(path, quality_line(name, rec))
  end
  q[name] = rec
  local names = {}
  for k in pairs(q) do names[#names + 1] = k end
  table.sort(names)
  local out = {}
  for i, k in ipairs(names) do out[i] = quality_line(k, q[k]) end
  return write(path, table.concat(out))
end

-- Derived data: polars (§6) ------------------------------------------------------------------------

-- FNV-1a, 32 bits, of a string as 8 hex digits: what a polar records of its airfoil's file, so a
-- polar copied from the other database is used only where the airfoil is the same (§2).
function M.checksum(text)
  local h = 0x811c9dc5
  for i = 1, #text do h = ((h ~ text:byte(i)) * 0x01000193) & 0xffffffff end
  return ("%08x"):format(h)
end

function M.polar_dir(name) return M.dir() .. "/polars/" .. name end

-- A polar's file: polars/<name>/re<Re>_n<Ncrit>_m<Mach>.pol, Re a whole number, Mach to 0.01.
function M.polar_path(name, re, ncrit, mach)
  return ("%s/re%d_n%g_m%.2f.pol"):format(M.polar_dir(name), math.floor(re + 0.5), ncrit, mach)
end

-- Removes everything derived from an airfoil (its polars), as replacing it does (§4).
function M.forget(name) return files.remove_dir(M.polar_dir(name)) end

M.read = read
M.write = write
M.exists = exists
M.mkdir = mkdir

return M
