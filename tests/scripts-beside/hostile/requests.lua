-- SPDX-License-Identifier: GPL-3.0-or-later
-- Copyright (C) 2026 Julio Martinez
--
-- requests.lua: asks core 0 for something in every step and does nothing else. Ends only by a stop.

local lfs = require "lfs"
local i = 0
while true do
    i = i + 1
    sos.time()
    lfs.attributes(arg[0], "size")
    sos.hash("sha256", ("%d"):format(i):rep(100))
end
