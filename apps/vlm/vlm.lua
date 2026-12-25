-- vlm: vortex-lattice analysis of a whole aircraft, an AVL-like OPER in Lua.
--   lua vlm.lua [<file.avl>]
-- On SOS install.sh puts it in ~/apps, started as `vlm`; it needs its state in PSRAM (`lua -p -m 6M`)
-- for more than a few dozen vortices. This file's directory, then ../geom, ../airfoils and ../foil
-- (for geom configurations, the airfoil database and NACA sections) are searched first.
do
  local dir = arg and arg[0] and arg[0]:match("^(.*)/[^/]*$") or "."
  package.path = dir .. "/?.lua;" .. dir .. "/../geom/?.lua;" .. dir .. "/../airfoils/?.lua;"
    .. dir .. "/../foil/?.lua;" .. dir .. "/../files/?.lua;" .. package.path
end
local ask = rawget(_G, "sos") and sos.input or function(prompt)
  io.write(prompt)
  io.flush()
  return io.read("l")
end
require("cli")(ask, print, arg)
