-- import.lua: imports airfoil coordinate files into the airfoil database (airfoils/DESIGN.md).
--
--   lua airfoils/import.lua [--replace] [--quick] [--as <name>] <file or directory> ...
--
-- A directory stands for the .dat files in it (not in its subdirectories). --quick leaves the
-- quality report's measuring out: importing the files again without it measures them.
-- A file named "-" reads the files' paths from standard input, one a line.
-- Each file goes in under its own name (the file name without .dat, in lower case), or the
-- name given with --as (one file only). A name already in the database with the same
-- coordinates is left as it is; with other coordinates it is refused unless --replace.
-- Prints one line for each file not imported and a count at the end. Exits 1 if any file was
-- refused, 0 otherwise (built-in names, NACA and flat, are skipped, not refused).
--
-- Each entry imported, or found unchanged without a record, is measured for the quality report
-- (quality.txt): paneled by foil at 160 nodes and, over XFOIL's 40 degrees, at 240. This needs
-- foil's modules: ../foil from this directory, in the repository and in ~/apps on the board.

local here = (arg and arg[0] or ""):match("^(.*)/[^/]*$") or "."
package.path = here .. "/?.lua;" .. here .. "/../foil/?.lua;" .. here .. "/../files/?.lua;" .. package.path
local airfoil = require("airfoil")
local names = require("fs").names
local exit = os.exit
local has_panel, panel = pcall(require, "panel")
if not has_panel then print("foil's panel.lua not found: no quality report") panel = nil end

-- The largest panel corner angle after paneling at n nodes.
local function corner(a, n)
  local p = {}
  for k, v in pairs(panel.defaults) do p[k] = v end
  p.npan = n
  local f = panel.pangen(a, p)
  return math.abs((panel.cang(f.x, f.y, f.n)))
end

local function measure(name)
  local a = assert(airfoil.load(name))
  local rec = { points = a.n, c160 = corner(a, 160) }
  if rec.c160 > airfoil.CORNER_LIMIT then rec.c240 = corner(a, 240) end
  return rec
end

-- The .dat files of a directory, sorted; nil for a file.
local function dat_files(path)
  return (names(path, function(name)
    return name:match("%.[dD][aA][tT]$") and path:gsub("/$", "") .. "/" .. name
  end))
end

-- Without a home (root's scripts have none) there is no database to add to.
if rawget(_G, "sos") and not airfoil.dir():match("^/home/") then
  print("run it as a user: the airfoils are kept in a home")
  return exit(1)
end
if arg[1] == "--check" then return end          -- airfoil-seed asks before its download

local replace, quick, as, files = false, false, nil, {}
local i = 1
while arg[i] do
  local a = arg[i]
  if a == "--replace" then
    replace = true
  elseif a == "--quick" then
    quick = true
  elseif a == "--as" then
    i = i + 1
    as = arg[i]
    if not as then print("--as needs a name") return exit(2) end
  elseif a:match("^%-%-") then
    print("unknown option " .. a) return exit(2)
  elseif a == "-" then
    for line in io.lines() do
      if line ~= "" then files[#files + 1] = line end
    end
  else
    local list = dat_files(a)
    if list and #list == 0 then print("no .dat files in " .. a) return exit(1) end
    for _, f in ipairs(list or { a }) do files[#files + 1] = f end
  end
  i = i + 1
end
if #files == 0 then
  print("usage: import [--replace] [--quick] [--as <name>] <file or directory>|- ...")
  return exit(2)
end
if as and #files > 1 then print("--as names one file only") return exit(2) end

if quick then panel = nil end

local count = { imported = 0, unchanged = 0, replaced = 0, skipped = 0, refused = 0, poor = 0 }
local q = airfoil.quality()
for n, path in ipairs(files) do
  if n % 100 == 0 then print(("%d of %d"):format(n, #files)) end
  local given = as or path:match("([^/]+)$"):gsub("%.[dD][aA][tT]$", "")
  local text, err = airfoil.read(path)
  local outcome, what
  if not text then
    outcome, what = nil, tostring(err)
  elseif airfoil.builtin(given:lower()) then
    outcome, what = "skipped", "a built-in name"
  else
    outcome, what = airfoil.import(text, given, { replace = replace })
  end
  if outcome then
    count[outcome] = count[outcome] + 1
    if panel and outcome ~= "skipped" and (outcome ~= "unchanged" or not q[what]) then
      local rec = measure(what)
      airfoil.set_quality(q, what, rec)
      if airfoil.poor(rec) then
        count.poor = count.poor + 1
        print(("poor     %s: corner %.0f deg at 160 nodes, %.0f at 240 (XFOIL warns above %.0f)"):format(
          what, rec.c160, rec.c240, airfoil.CORNER_LIMIT))
      end
    end
    if outcome == "skipped" then print(("skipped  %s: %s"):format(path, what)) end
    if outcome == "replaced" then print(("replaced %s"):format(what)) end
  else
    count.refused = count.refused + 1
    print(("refused  %s: %s"):format(path, what))
  end
end
print(("%d imported, %d unchanged, %d replaced, %d skipped, %d refused, into %s"):format(
  count.imported, count.unchanged, count.replaced, count.skipped, count.refused, airfoil.dir()))
if count.poor > 0 then
  print(("%d measured now still over %.0f degrees at 240 nodes: '%s --poor' lists all"):format(
    count.poor, airfoil.CORNER_LIMIT, rawget(_G, "sos") and "airfoil-list" or "lua airfoils/list.lua"))
end
return exit(count.refused > 0 and 1 or 0)
