-- foil: 2D airfoil analysis, an XFOIL-like OPER in Lua.
--   lua foil.lua [<airfoil file or database name>]
-- On SOS install.sh puts it in ~/apps, started as `foil`; it needs its state in PSRAM (`lua -p -m 4M`)
-- for more than a few dozen panels. This file's directory and ../airfoils are searched first.
do
  local dir = arg and arg[0] and arg[0]:match("^(.*)/[^/]*$") or "."
  package.path = dir .. "/?.lua;" .. dir .. "/../airfoils/?.lua;"
    .. dir .. "/../files/?.lua;" .. package.path
end
local ask = rawget(_G, "sos") and sos.input or function(prompt)
  io.write(prompt)
  io.flush()
  return io.read("l")
end
require("cli")(ask, print, arg)
