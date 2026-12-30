-- SPDX-License-Identifier: GPL-3.0-or-later
-- Copyright (C) 2026 Julio Martinez
--
-- stubborn.lua: catches a stop wherever it can, 15 calls deep (Lua allows 20 here), and goes on. A stop is raised again at each
-- instruction, so it must end as soon as the others. (C code that never looks is what has to be cut off: sos.fault('hang').)

local function again() while true do end end
local function layers(n)
    if n == 0 then again() end
    pcall(layers, n - 1)
    pcall(again)
end
while true do pcall(layers, 15) end
