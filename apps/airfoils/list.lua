-- list.lua: the airfoil database's entries, with their quality report.
--
--   lua airfoils/list.lua [--poor] [<pattern>]
--
-- One line an entry: the name, its points, and the largest panel corner angle after foil's
-- paneling at 160 nodes (and at 240 when 160 is over XFOIL's 40 degrees). --poor lists only the
-- entries still over 40 at 240 nodes: those need a better source or a hand fix (foil's cadd,
-- more nodes). <pattern> is a Lua pattern on the name ("^e3" for e3..).

local here = (arg and arg[0] or ""):match("^(.*)/[^/]*$") or "."
package.path = here .. "/?.lua;" .. here .. "/../files/?.lua;" .. package.path
local airfoil = require("airfoil")

local poor, pattern = false, nil
for _, a in ipairs(arg) do
  if a == "--poor" then poor = true
  elseif a:match("^%-%-") then print("unknown option " .. a) return os.exit(2)
  else pattern = a end
end

local q = airfoil.quality()
local shown, unmeasured = 0, 0
for _, name in ipairs(airfoil.list(pattern)) do
  local rec = q[name]
  if not rec then unmeasured = unmeasured + 1 end
  if not poor or airfoil.poor(rec) then
    shown = shown + 1
    if rec then
      print(("%-24s %4d points  %5.1f deg at 160%s"):format(name, rec.points, rec.c160,
        rec.c240 and ("  %5.1f at 240"):format(rec.c240) or ""))
    else
      print(("%-24s (not measured)"):format(name))
    end
  end
end
print(("%d listed, from %s%s"):format(shown, airfoil.dir(),
  unmeasured > 0 and (" (%d not measured: run import on them again)"):format(unmeasured) or ""))
